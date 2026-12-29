#include "guest_process.h"
#include "cpu.h"
#if defined(_WIN32)
#include "d3d12_metal.h"
#include "d3d12_surface.h"
#include "file_picker.h"
#include "microphone.h"
#include "camera.h"
#include "render_window.h"
#endif

#include <cstdio>
#include <chrono>
#include <sstream>
#include <thread>

#include "layout.h"

namespace ipa {

namespace {
constexpr uint64_t kThreadBlock = 0x10000;  // per-thread TSD block spacing
constexpr uint64_t kStackGuard = 0x10000;   // unmapped gap below each stack
}  // namespace

Process::Process(Options options, std::shared_ptr<IpcDomain> domain, Process* host,
                 std::optional<LaunchdMemoryLimits> limits)
    : opts(options), unique_id(1ull + domain->next_task.fetch_add(1)), pid(uint32_t(4241 + unique_id)),
      pid_version(uint32_t(2 * unique_id - 1)), audit_token{options.uid, options.uid, options.gid, options.uid, options.gid, pid, 100000, pid_version},
      hle(mem), heap(mem), kernel(*this, std::move(domain), limits), files(host ? &host->files : nullptr),
      next_thread_block_(layout::kThreadBase), next_stack_(layout::kStackBase) {
    hle.trace = opts.trace_hle;
    if (opts.frame_summary) frame_summary = std::make_unique<FrameSummary>();
#ifdef _WIN32
    file_picker = std::make_unique<FilePicker>(*this);
    if (opts.drag_drop && opts.show_window) drops = std::make_unique<DropInbox>();
#endif
    mem.executable_removed = [this](uint64_t start, uint64_t size) { translations.invalidate(start, size); };
    start_time_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    start_abstime = Cpu::counter_ticks();
    for (int i = int(kMaxCpus) - 1; i >= 0; --i) free_cpu_ids_.push_back(i);
}

Process::~Process() {
    files.stop_aio();
    files.stop_network();
    kernel.retire_calendar_ports();
#ifdef _WIN32
    gpu_calls.close();
    if (metal_ahead.valid()) metal_ahead.wait();
    file_picker->dismiss(); // WM_CLOSE can still call dismiss until the window thread joins
    software_surface.reset();
    metal.reset(); // release swap chains while their HWND still exists
    render_window.reset();
    file_picker.reset();
#endif
    kernel.stop_timer_service();
    std::map<uint64_t, std::shared_ptr<GuestThread>> threads;
    {
        std::lock_guard lock(threads_mutex_);
        threads.swap(threads_);
    }
    for (auto& [_, t] : threads)
        if (t->host.joinable()) t->host.detach();
}

std::shared_ptr<void> Process::host_thread() {
    {
        std::lock_guard lock(host_threads_->mutex);
        ++host_threads_->count;
    }
    return std::shared_ptr<void>(this, [threads = host_threads_](void*) {
        std::lock_guard lock(threads->mutex);
        --threads->count;
        threads->changed.notify_all();
    });
}

bool Process::release_files() {
    if (files_released_) return *files_released_;
    files_released_ = false;
    {
        // They were told to stop when the process ended.
        std::unique_lock lock(host_threads_->mutex);
        if (!host_threads_->changed.wait_for(lock, std::chrono::seconds(20), [&] { return !host_threads_->count; })) return false;
    }
    files.stop_aio();
    files.close_descriptors(); // xnu-10002.81.5 bsd/kern/kern_exit.c proc_exit: fdt_invalidate
    kernel.peer_files_closed();
    files.stop_network();
    files_released_ = true;
    return true;
}

bool Process::release_resources() {
    if (!release_files()) return false;
    kernel.retire_calendar_ports();
    kernel.stop_timer_service();
#ifdef _WIN32
    {
        gpu_calls.close();
        if (metal_ahead.valid()) metal_ahead.wait();
        // Don't tear down mapped pages or wait for a busy queue in a
        // launchd worker. Keep this task like one with a live host thread.
        if (software_surface || (metal && metal->unfinished())) return false;
        opened_metal.reset();
        metal.reset();
    }
#endif
    for (const auto& thread : threads()) thread->release_cpus();
    translations.release();
    kernel.wait_for_vm_samples();
    mem.release();
    return true;
}

bool Process::open(const std::string& path, std::string& error) {
    bundle = Bundle::open(path, error);
    if (!bundle) return false;
    register_libsystem(*this); // a process that dyld starts has the system's
    files.bundle_root = "/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000000/" + bundle->app_name;
    files.mount_bundle(bundle);
    loader =std::make_unique<Loader>(mem, *bundle, hle);
    if (!loader->load_main(error)) return false;
    files.executable_path = files.bundle_root + "/" + loader->executable;
    executable_uuid = loader->images().front().mach->uuid.value_or(std::array<uint8_t, 16>{});
    executable_has_code_signature = loader->images().front().mach->code_signature.present();
    return true;
}

bool Process::request_exit(int code, unsigned signal) {
    {
        std::lock_guard lock(threads_mutex_);
        if (exiting.load()) return false;
        exit_code = code;
        // xnu-10002.81.5 kern_exit.c exit, kern_sig.c postsig_locked,
        // sys/wait.h W_EXITCODE. A normal exit(137) is distinct from SIGKILL.
        wait_status = uint16_t(signal ? signal : (uint32_t(code) & 255u) << 8);
        exiting = true;
        for (auto& [_, t] : threads_) t->request_exit();
    }
#ifdef _WIN32
    if (foreground_application && kernel.domain().camera) kernel.domain().camera->end();
    if (camera_hal && kernel.domain().camera) kernel.domain().camera->disconnect(unique_id);
    if (foreground_application && kernel.domain().microphone) kernel.domain().microphone->end();
#endif
    if (opts.show_window) stop_gamepad_motors();
    files.stop_lock_waits();
    kernel.interrupt_waits();
    return true;
}

void Process::record_fault(const Fault& f) {
    std::lock_guard lock(fault_mutex_);
    if (!fault_) fault_ = f;
}

std::optional<Fault> Process::first_fault() {
    std::lock_guard lock(fault_mutex_);
    return fault_;
}

std::shared_ptr<GuestThread> Process::create_thread(uint64_t stack_size, std::string& error) {
    std::lock_guard lock(threads_mutex_);
    if (free_cpu_ids_.empty()) {
        error = "too many guest threads (limit " + std::to_string(kMaxCpus) + ")";
        return nullptr;
    }
    stack_size = GuestMemory::page_ceil(stack_size);
    const auto hint = next_stack_ == layout::kStackBase ? next_stack_ - stack_size - kStackGuard : next_stack_;
    auto at = mem.map_anywhere(stack_size + kStackGuard, hint, GuestMemory::kPage, GuestMemory::kAddressLimit,
                               kProtRead | kProtWrite, "stack");
    if (!at || !mem.unmap(*at, kStackGuard)) {
        if (at) mem.unmap(*at, stack_size + kStackGuard);
        error = "cannot map thread stack";
        return nullptr;
    }
    const uint64_t block = next_thread_block_;
    if (!mem.map(block, GuestThread::kBlockSize, kProtRead | kProtWrite, "thread-block")) {
        mem.unmap(*at + kStackGuard, stack_size);
        error = "cannot map thread TSD";
        return nullptr;
    }
    next_stack_ = *at + kStackGuard + stack_size;
    next_thread_block_ += kThreadBlock;
    const int cpu_id = free_cpu_ids_.back();
    free_cpu_ids_.pop_back();
    auto t = std::make_shared<GuestThread>(*this, cpu_id, *at + kStackGuard, stack_size, block);
    // Darwin TSD slots: 0 pthread_self, 1 errno pointer, 3 mach thread port.
    mem.store<uint64_t>(t->tsd + 0 * 8, t->pthread_self());
    mem.store<uint64_t>(t->tsd + 1 * 8, t->errno_address());
    mem.store<uint64_t>(t->tsd + 3 * 8, 0x1003 + uint64_t(cpu_id) * 4);
    threads_[t->pthread_self()] = t;
    return t;
}

std::shared_ptr<GuestThread> Process::find_thread(uint64_t pthread) {
    std::lock_guard lock(threads_mutex_);
    auto it = threads_.find(pthread);
    return it == threads_.end() ? nullptr : it->second;
}

// libpthread-519 src/pthread.c _pthread_allocate owns the entire allocation
// for PTHREAD_START_CUSTOM. Allocate only a JIT slot and a host-side identity.
std::shared_ptr<GuestThread> Process::attach_pthread(uint64_t stack) {
    std::lock_guard lock(threads_mutex_);
    if (free_cpu_ids_.empty() || exiting) return {};
    auto thread = std::make_shared<GuestThread>(*this, free_cpu_ids_.back(), stack, 0, next_thread_block_);
    next_thread_block_ += kThreadBlock;
    free_cpu_ids_.pop_back();
    threads_.emplace(thread->pthread_self(), thread);
    return thread;
}

void Process::forget_thread(uint64_t pthread) {
    std::shared_ptr<GuestThread> t;
    {
        std::lock_guard lock(threads_mutex_);
        auto it = threads_.find(pthread);
        if (it == threads_.end()) return;
        t = it->second;
        t->finished = true;
        threads_.erase(it);
        monitor.ClearProcessor(size_t(t->processor_id));
        free_cpu_ids_.push_back(t->processor_id);
        threads_changed_.notify_all();
    }
    // ipc_thread_terminate drops exception-action rights even when another
    // observer still retains the GuestThread. Never nest the IPC lock below
    // threads_mutex_, since Mach task/thread queries take the reverse order.
    kernel.release_thread_exception_ports(*t);
    // Only create_thread owns a stack and TSD mapping. attach_pthread
    // uses a host identity and libpthread owns the guest allocation.
    if (t->stack_size) {
        mem.unmap(t->stack_low, t->stack_size);
        mem.unmap(t->block, GuestThread::kBlockSize);
    }
}

void Process::wait_after_main_thread_exit(GuestThread& main_thread) {
    // xnu-10002.81.5 osfmk/kern/thread.c thread_terminate_self: only the
    // last active thread does proc_exit. Keep the main stack's VM reservation.
    std::unique_lock lock(threads_mutex_);
    threads_.erase(main_thread.pthread_self());
    monitor.ClearProcessor(size_t(main_thread.processor_id));
    free_cpu_ids_.push_back(main_thread.processor_id);
    threads_changed_.wait(lock, [&] { return threads_.empty(); });
}

size_t Process::thread_count() {
    std::lock_guard lock(threads_mutex_);
    return threads_.size();
}

std::vector<std::shared_ptr<GuestThread>> Process::threads() {
    std::lock_guard lock(threads_mutex_);
    std::vector<std::shared_ptr<GuestThread>> out;
    for (const auto& [_, t] : threads_) out.push_back(t);
    return out;
}

std::string Process::describe(uint64_t addr) {
    std::ostringstream s;
    s << "0x" << std::hex << addr;
    for (const auto& m : exec_mappings) {
        if (addr >= m.start && addr - m.start < m.size) {
            s << " [" << m.path << "+0x" << (addr - m.header) << "]";
            return s.str();
        }
    }
    if (loader) {
        if (auto name = loader->traps().name_at(addr)) return s.str() + " [missing symbol " + *name + "]";
        if (auto i = loader->image_at(addr)) {
            auto& img = loader->images()[size_t(*i)];
            s << " [" << img.path << "+0x" << std::hex << (addr - img.base) << "]";
            return s.str();
        }
    }
    if (cache) {
        if (auto hit = cache->image_containing(addr)) {
            const std::string& path = cache->images()[size_t(hit->first)].path;
            s << " [" << path.substr(path.rfind('/') + 1) << "+0x" << std::hex << hit->second << "]";
            return s.str();
        }
    }
    if (auto name = hle.name_at(addr)) return s.str() + " [hle " + *name + "]";
    return s.str();
}

std::string Process::crash_messages() {
    // CrashReporterClient.h: a library's __DATA,__crash_info section is what a crash report is read from. 8-byte fields:
    // version, message, signature, backtrace, message2, thread, dialog mode, abort cause.
    std::string out;
    if (!cache) return out;
    const auto text = [&](uint64_t at) {
        std::string s;
        for (; at && s.size() < 400 && mem.permits(at, 1, kProtRead); ++at) {
            const auto c = mem.load<uint8_t>(at);
            if (!c || !*c) break;
            s += *c < ' ' ? ' ' : char(*c);
        }
        return s;
    };
    for (const auto& image : cache->images()) {
        if (!image.path.starts_with("/usr/lib/")) continue;
        const auto segments = cache->segments(image);
        if (!segments) continue;
        for (const auto& segment : *segments)
            for (const auto& section : segment.sections) {
                if (section.sectname != "__crash_info" || section.size < 64 || !mem.permits(section.addr, 64, kProtRead)) continue;
                const auto info = mem.load<std::array<uint64_t, 8>>(section.addr);
                if (!info) continue;
                for (const uint64_t message : {(*info)[1], (*info)[4]}) {
                    const auto said = text(message & 0x0000007fffffffff);
                    if (said.empty()) continue;
                    out += "  " + image.path.substr(image.path.rfind('/') + 1) + ": " + said;
                    if ((*info)[7]) { char cause[32]; std::snprintf(cause, sizeof cause, " (%#llx)", (unsigned long long)(*info)[7]); out += cause; }
                    out += "\n";
                }
            }
    }
    return out;
}

void Process::note_syscall(int64_t number, const std::string& what) {
    std::lock_guard lock(syscall_mutex_);
    auto& e = syscalls_[number];
    if (e.first++ == 0) {
        e.second = what;
        if (opts.syscall_enosys) std::fprintf(stderr, "[syscall] first %s\n", what.c_str());
    }
}

std::map<int64_t, std::pair<uint64_t, std::string>> Process::syscalls_seen() {
    std::lock_guard lock(syscall_mutex_);
    return syscalls_;
}

std::string Process::stdout_snapshot() {
    std::lock_guard lock(io_mutex_);
    return captured_stdout;
}

// Games print thousands of lines while they load. One thread hands them to the host
// file every 20 ms, so that the guest thread does not wait for it after each line.
// Exits flush both streams (main.cpp). Errors are written at once.
static void flush_output(std::FILE* out) {
    if (out == stderr) { std::fflush(out); return; }
    static std::atomic<bool>& pending = *[] {
        auto* flag = new std::atomic<bool>(false); // the thread outlives every static object
        std::thread([flag] {
            for (;;) {
                flag->wait(false);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                flag->store(false);
                std::fflush(stdout);
            }
        }).detach();
        return flag;
    }();
    if (!pending.load() && !pending.exchange(true)) pending.notify_one();
}

void Process::guest_write(int fd, const char* data, size_t n) {
    std::lock_guard lock(io_mutex_);
    std::FILE* out = fd == 2 ? stderr : stdout;
    std::fwrite(data, 1, n, out);
    flush_output(out);
    if (fd == 1 && capture_stdout) captured_stdout.append(data, n);
}

bool Process::guest_write_vectors(int fd, std::span<const GuestIoVec> vectors) {
    std::lock_guard lock(io_mutex_);
    std::FILE* out = fd == 2 ? stderr : stdout;
    std::array<char, 16384> bytes;
    for (auto [address, remaining] : vectors) {
        while (remaining) {
            size_t n = size_t(std::min<uint64_t>(remaining, bytes.size()));
            if (!mem.read(address, bytes.data(), n)) { flush_output(out); return false; }
            std::fwrite(bytes.data(), 1, n, out);
            if (fd == 1 && capture_stdout) captured_stdout.append(bytes.data(), n);
            address += n;
            remaining -= n;
        }
    }
    flush_output(out);
    return true;
}

}  // namespace ipa
