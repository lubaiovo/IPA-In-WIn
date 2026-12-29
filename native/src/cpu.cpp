#include "cpu.h"
#include "shared_cache.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "bridge.h"
#include "layout.h"
#include "main_svc_trace.h"
#include "guest_process.h"
#include "profiler.h"
#include "quiescence.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <intrin.h>
#include <windows.h>
#endif
#include "host_schedule.h"

namespace ipa {

using Dynarmic::HaltReason;
using Dynarmic::A64::Exception;
using Dynarmic::A64::VAddr;
using Dynarmic::A64::Vector;

namespace {

constexpr HaltReason kHaltReturned = HaltReason::UserDefined1;
constexpr HaltReason kHaltExit = HaltReason::UserDefined2;
constexpr HaltReason kHaltFault = HaltReason::UserDefined3;
constexpr HaltReason kHaltThreadExit = HaltReason::UserDefined4;
constexpr HaltReason kHaltResetPcs = HaltReason::UserDefined5;
constexpr HaltReason kHaltSuspend = HaltReason::UserDefined6;

// Diagnostic only. Buffer slow foreground calls in memory; no file I/O,
// symbol lookup or guest memory reads during a call. The outer SVC includes
// re-entrant callbacks and waits to rejoin the JIT quiescence generation.
struct MainCalls {
    struct Call {
        uint64_t start, end, mutex_ns, cv_ns;
        int64_t number;
        bool bridge;
    };
    static constexpr uint64_t threshold = 100000; // ns
    std::vector<Call> slow;
    uint64_t count = 0, total_ns = 0, lost = 0;
    static uint64_t now() {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void report(uint32_t pid) const {
        std::fprintf(stderr, "[main-svc] version=1 pid=%u count=%llu total_ns=%llu threshold_ns=%llu kept=%zu lost=%llu\n",
                     pid,count,total_ns,threshold,slow.size(),lost);
        for (const auto& r : slow)
            std::fprintf(stderr, "[main-call] pid=%u start_ns=%llu end_ns=%llu kind=%s number=%lld mutex_ns=%llu cv_ns=%llu\n",
                         pid,r.start,r.end,r.bridge ? "bridge" : "svc",r.number,r.mutex_ns,r.cv_ns);
    }
};
thread_local MainCalls* main_calls = nullptr;

struct MainCall {
    MainCalls* trace;
    MainSvcTiming timing;
    uint64_t start;
    int64_t number;
    bool bridge;
    MainCall(Cpu& cpu, uint32_t swi) : trace(main_calls) {
        if (!trace) return;
        main_calls = nullptr;
        bridge = swi == kBridgeSvc;
        number = bridge ? int64_t(cpu.x(16)) : arm64_svc_number(cpu.x(16));
        main_svc_timing = &timing;
        start = MainCalls::now();
    }
    ~MainCall() {
        if (!trace) return;
        const uint64_t end = MainCalls::now(), elapsed = end-start;
        main_svc_timing = nullptr;
        main_calls = trace;
        ++trace->count;
        trace->total_ns += elapsed;
        if (elapsed < MainCalls::threshold) return;
        if (trace->slow.size() == trace->slow.capacity()) { ++trace->lost; return; }
        trace->slow.push_back({start,end,timing.mutex_ns,timing.cv_ns,number,bridge});
    }
};

// IPA_TRACE_STALLS: what the main thread of the App waited for, 20 ms or longer, outside of its run loop. With the
// return addresses, which a profile has too, but a profile makes everything slower.
struct MainWait {
    static inline const bool on = std::getenv("IPA_TRACE_STALLS") != nullptr;
    Cpu& cpu;
    const uint64_t start = MainCalls::now();
    const int64_t number;
    MainWait(Cpu& c, uint32_t swi) : cpu(c), number(swi == kBridgeSvc ? 100000 + int64_t(c.x(16)) : arm64_svc_number(c.x(16))) {}
    ~MainWait() {
        const uint64_t end = MainCalls::now();
        if (end - start < 20'000'000) return;
        std::string line = "[main-wait] pid=" + std::to_string(cpu.proc.pid) + " ms=" + std::to_string((end - start) / 1'000'000) +
                           " number=" + std::to_string(number) + " end_us=" +
                           std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) +
                           " stack=";
        char text[24];
        const auto add = [&](uint64_t address) {
            std::snprintf(text, sizeof text, "%llx,", (unsigned long long)(address & 0x7FFFFFFFFFull));
            line += text;
        };
        add(cpu.pc());
        add(cpu.x(30));
        uint64_t fp = cpu.x(29);
        for (int i = 0; i < 40 && fp && !(fp & 7); ++i) {
            const auto next = cpu.proc.mem.load<uint64_t>(fp), ret = cpu.proc.mem.load<uint64_t>(fp + 8);
            if (!next || !ret || !*ret) break;
            add(*ret);
            if (*next <= fp) break;
            fp = *next;
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
};

std::string hex(uint64_t v) {
    std::ostringstream s;
    s << "0x" << std::hex << v;
    return s.str();
}

// Developer diagnostics: IPA_PROBE=addr[,addr...] (hex guest addresses of
// function entries whose first instruction is a hint such as pacibsp). The
// hint is fetched as an SVC that prints the arguments, and the function's
// return prints x0; "addr!" prints only the entry (functions that do not
// return, such as __cxa_throw, whose unwinding needs the real return
// address). An address below 4 GiB is an offset into an image that dyld mapped
// at an address the runner does not know: it matches every such function entry
// with the same offset in its 16 KiB page, so check the caller that is printed.
// IPA_PROBE_BACKTRACE adds the guest call stack. Probed blocks are
// never stored in the translation cache (translations.cpp).
constexpr uint32_t kProbeSvc = 0x1339;  // apart from the HLE (0x1337) and IPAShim bridge (0x1338) calls
static_assert(kProbeSvc != Hle::kSvcImm && kProbeSvc != kBridgeSvc);
struct ProbeSite {
    uint64_t at;
    bool entry_only;
    bool matches(uint64_t pc) const { return at >> 32 ? pc == at : pc >= 0x280000000ull && ((pc ^ at) & 0x3FFF) == 0; }
};
const std::vector<ProbeSite>& probe_sites() {
    static const std::vector<ProbeSite> value = [] {
        std::vector<ProbeSite> out;
        const char* v = std::getenv("IPA_PROBE");
        for (const char* p = v; p && *p;) {
            char* end = nullptr;
            const uint64_t a = std::strtoull(p, &end, 16);
            if (end == p) break;
            const bool entry_only = *end == '!';
            if (entry_only) ++end;
            out.push_back({a, entry_only});
            p = *end ? end + 1 : end;
        }
        return out;
    }();
    return value;
}
struct ProbeFrame { uint64_t pc, lr; };
thread_local std::vector<ProbeFrame> probe_frames;

#ifdef _WIN32
// Translated code reads and writes guest memory directly (fastmem). The first
// access to a sparse page faults; dynarmic then calls the checked accessor,
// which installs the page, and with recompile_on_fastmem_failure recompiles
// the block so that this access always takes the checked call. A loop that
// walks fresh pages (dyld binding a large framework's data, a memset of a new
// allocation) would then pay the call for every later access. This handler
// runs before dynarmic's: it installs the page and lets the instruction run
// again. Faults it does not resolve go on to dynarmic as before.
LONG CALLBACK resolve_sparse_fault(EXCEPTION_POINTERS* info) {
    const auto* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const ULONG_PTR kind = record->ExceptionInformation[0];
    if (kind != 0 && kind != 1) return EXCEPTION_CONTINUE_SEARCH;
    GuestThread* thread = GuestThread::current;
    if (!thread) return EXCEPTION_CONTINUE_SEARCH;
    // Only translated code: it is in no loaded image. A host function that
    // faults (holding locks, perhaps) keeps its old outcome.
    void* image = nullptr;
    if (RtlPcToFileHeader(record->ExceptionAddress, &image) || image) return EXCEPTION_CONTINUE_SEARCH;
    const auto& mem = thread->proc.mem;
    const auto address = uintptr_t(record->ExceptionInformation[1]), base = reinterpret_cast<uintptr_t>(mem.base());
    if (address < base || address - base >= GuestMemory::kAddressLimit) return EXCEPTION_CONTINUE_SEARCH;
    return mem.resolve_fastmem_fault(address - base, kind == 1) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#endif

}  // namespace

thread_local GuestThread* GuestThread::current = nullptr;

// --- Cpu -------------------------------------------------------------------

Cpu::Cpu(Process& p, GuestThread& t, int d) : proc(p), thread(t), depth(d) {
    Dynarmic::A64::UserConfig cfg;
    cfg.callbacks = this;
    cfg.processor_id = size_t(t.processor_id);
    cfg.global_monitor = &p.monitor;
    cfg.fastmem_pointer = reinterpret_cast<uintptr_t>(p.mem.base());
#ifdef _WIN32
    // IPA_FASTMEM_RECOMPILE=1 (diagnostic): leave every fault to dynarmic.
    static const PVOID sparse_handler =
        std::getenv("IPA_FASTMEM_RECOMPILE") ? nullptr : AddVectoredExceptionHandler(1, resolve_sparse_fault);
    (void)sparse_handler;
#endif
    cfg.fastmem_address_space_bits = GuestMemory::kAddressBits;
    // Precise: an address outside the guest map reports a fault. Otherwise its
    // unused high bits are dropped with the pointer tag in one instruction.
    cfg.silently_mirror_fastmem = !p.opts.precise_faults;
    cfg.fastmem_guard = GuestMemory::kGuard;
    cfg.fastmem_exclusive_access = true;
    cfg.recompile_on_fastmem_failure = true;
    cfg.recompile_on_exclusive_fastmem_failure = true;
    cfg.tpidrro_el0 = &t.tpidrro_el0;
    cfg.tpidr_el0 = &t.tpidr_el0;
    cfg.enable_cycle_counting = false;
    cfg.wall_clock_cntpct = true;
    cfg.cntfrq_el0 = layout::kTimebaseHz;
    cfg.check_halt_on_memory_access = p.opts.precise_faults;
    cfg.define_unpredictable_behaviour = true;
    cfg.code_cache_size = p.opts.code_cache_mb * 1024 * 1024;
    // One translation of each guest block for all threads of the process.
    cfg.shared_code = p.translations.get(cfg);
    jit_ = std::make_unique<Dynarmic::A64::Jit>(cfg);
    quiescence_ = p.kernel.quiescence();
    if (quiescence_) quiescence_->attach(*this);
}

Cpu::~Cpu() {
    if (quiescence_) quiescence_->detach(*this);
}

double Cpu::d(int i) const {
    const Vector v = jit_->GetVector(size_t(i));
    double out;
    std::memcpy(&out, &v[0], 8);
    return out;
}

void Cpu::set_d(int i, double value) {
    Vector v{};
    std::memcpy(&v[0], &value, 8);
    jit_->SetVector(size_t(i), v);
}

void Cpu::stop(Stop reason) {
    pending_ = reason;
    switch (reason) {
    case Stop::Returned: jit_->HaltExecution(kHaltReturned); break;
    case Stop::Exit: jit_->HaltExecution(kHaltExit); break;
    case Stop::ThreadExit: jit_->HaltExecution(kHaltThreadExit); break;
    case Stop::Fault: jit_->HaltExecution(kHaltFault | HaltReason::MemoryAbort); break;
    }
}

void Cpu::request_exit() { jit_->HaltExecution(kHaltExit); }
void Cpu::request_reset_pcs() { jit_->HaltExecution(kHaltResetPcs); }
void Cpu::request_suspend() { jit_->HaltExecution(kHaltSuspend); }
void Cpu::apply_restartable_recovery() {
    if (const auto recovery = proc.kernel.restartable_recovery(jit_->GetPC())) jit_->SetPC(*recovery);
}
ArmThreadState64 Cpu::register_state() const {
    // arm64/status.c::machine_thread_state_convert_to_user, JOP disabled.
    return {jit_->GetRegisters(), sp(), pc(), pstate(), 1};
}

VectorState Cpu::vector_state() const { return {jit_->GetVectors(), jit_->GetFpsr(), jit_->GetFpcr(), 0}; }
void Cpu::set_state(const ArmThreadState64& registers, const VectorState& vectors) {
    jit_->SetRegisters(registers.x);
    jit_->SetSP(registers.sp);
    jit_->SetPC(registers.pc);
    jit_->SetPstate(registers.cpsr);
    jit_->SetVectors(vectors.v);
    jit_->SetFpsr(vectors.fpsr);
    jit_->SetFpcr(vectors.fpcr);
}

void Cpu::fault(const std::string& what, uint64_t pc, uint64_t addr, bool guest_trap) {
    if (!thread.fault) {
        Fault f;
        f.what = what;
        f.pc = pc;
        f.addr = addr;
        f.guest_trap = guest_trap;
        f.lr = jit_->GetRegister(30);
        f.backtrace = backtrace(pc) + "registers:";
        for (int i = 0; i < 29; ++i) f.backtrace += (i % 6 ? " x" : "\n  x") + std::to_string(i) + "=" + hex(x(i));
        f.backtrace += " sp=" + hex(jit_->GetSP()) + "\n";
        // The instruction words around the PC: generated code has no image to look them up in.
        std::string code;
        for (uint64_t at = (pc & ~uint64_t(3)) - 32; at <= (pc & ~uint64_t(3)) + 16; at += 4) {
            const auto word = proc.mem.permits(at, 4, kProtRead) ? proc.mem.load<uint32_t>(at) : std::nullopt;
            if (!word) continue;
            char b[24];
            std::snprintf(b, sizeof b, at == (pc & ~uint64_t(3)) ? " [%08x]" : " %08x", *word);
            code += b;
        }
        if (!code.empty()) f.backtrace += "code at " + hex((pc & ~uint64_t(3)) - 32) + ":" + code + "\n";
        thread.fault = f;
    }
    stop(Stop::Fault);
}

std::string Cpu::backtrace(uint64_t pc) const {
    uint64_t fp = x(29);
    std::string frames = "  #0 " + proc.describe(pc) + "\n  #1 " + proc.describe(x(30)) + "\n";
    for (int i = 2; i < 64 && fp && (fp & 7) == 0; ++i) {
        auto next = proc.mem.load<uint64_t>(fp);
        auto ret = proc.mem.load<uint64_t>(fp + 8);
        if (!next || !ret || !*ret) break;
        frames += "  #" + std::to_string(i) + " " + proc.describe(*ret & 0x0000007FFFFFFFFFull) + "\n";
        if (*next <= fp) break;
        fp = *next;
    }
    return frames;
}

RunResult Cpu::run(uint64_t pc, uint64_t sp, std::initializer_list<uint64_t> args, bool exec) {
    size_t i = 0;
    for (uint64_t a : args) {
        if (i >= 8) break;
        jit_->SetRegister(i++, a);
    }
    jit_->SetRegister(30, exec ? 0 : proc.hle.return_trap());
    // xnu kern_exec.c passes the pointer-sized KernelArgs stack to dyld;
    // dyldStartup.s itself saves this pointer before aligning SP to 16 bytes.
    jit_->SetSP(exec ? sp : sp & ~uint64_t(15));
    jit_->SetPC(pc);
    pending_ = Stop::Returned;
    for (;;) {
        thread.suspension_point(*this);
        if (proc.exiting) return {Stop::Exit, 0};
        if (thread.deliverable_signals()) {
            proc.kernel.deliver_pending_signal(*this);
            if (thread.fault) return {Stop::Fault, 0};
            if (proc.exiting) return {Stop::Exit, 0};
        }
        if (quiescence_) quiescence_->join(observed_generation_);
        const HaltReason hr = jit_->Run();
        if (quiescence_) observed_generation_.store(Quiescence::idle, std::memory_order_release);
        if (memory_abort_) {
            // The precise memory-abort exit restores the instruction PC before
            // a signal frame is made. Never change JIT state in its callback.
            const auto abort = std::move(*memory_abort_);
            memory_abort_.reset();
            if (abort.pc) jit_->SetPC(abort.pc);
            const uint64_t at = jit_->GetPC(), link = x(30);
            if (thread.fault || !proc.kernel.memory_exception(*this, abort.address, abort.code, abort.syndrome)) {
                if (!thread.fault) fault(abort.description, at, abort.address, true); // SIGBUS or SIGSEGV without a handler
                return {Stop::Fault, 0};
            }
            // A crash handler usually ends the process itself, without a report here.
            static std::atomic<unsigned> reported = 0;
            if (reported.fetch_add(1, std::memory_order_relaxed) < 8)
                std::fprintf(stderr, "[signal] the handler of the application gets: %s\n  pc=%s\n  lr=%s\n", abort.description.c_str(),
                             proc.describe(at).c_str(), proc.describe(link).c_str());
            if (proc.exiting) return {Stop::Exit, 0};
            // The other reasons of this halt still apply to the first instruction of the handler.
        } else if (Dynarmic::Has(hr, kHaltFault) || Dynarmic::Has(hr, HaltReason::MemoryAbort)) {
            if (!thread.fault) thread.fault = Fault{"memory abort", jit_->GetPC(), 0, jit_->GetRegister(30)};
            return {Stop::Fault, 0};
        }
        if (Dynarmic::Has(hr, kHaltExit)) return {Stop::Exit, 0};
        if (Dynarmic::Has(hr, kHaltThreadExit)) return {Stop::ThreadExit, 0};
        if (Dynarmic::Has(hr, kHaltReturned)) return {Stop::Returned, jit_->GetRegister(0), d(0)};
        if (Dynarmic::Has(hr, kHaltResetPcs)) {
            // restartable.c thread_reset_pcs_ast: a PC inside a registered
            // range restarts at its recovery address; then acknowledge.
            apply_restartable_recovery();
            thread.reset_pcs_pending = false;
        }
        // CacheInvalidation or a spurious halt: keep running.
    }
}

void Cpu::memory_fault(const char* kind, uint64_t addr, size_t size, uint64_t pc) {
    // An atomic operation reads and then writes through these callbacks before the
    // JIT stops. Its first fault counts.
    if (memory_abort_) return;
    proc.task_events.faults.fetch_add(1, std::memory_order_relaxed);
    if (proc.opts.trace_kernel) {
        std::ostringstream regs;
        regs << "[memory fault] pid=" << proc.pid << " thread=" << thread.processor_id << " " << kind
             << std::hex << " address=0x" << addr << " pc=0x" << jit_->GetPC()
             << " sp=0x" << jit_->GetSP() << '\n';
        for (unsigned i = 0; i < 31; ++i)
            regs << 'x' << std::dec << i << "=0x" << std::hex << x(i) << (i % 4 == 3 || i == 30 ? '\n' : ' ');
        std::fputs(regs.str().c_str(), stderr);
    }
    std::string what = std::string(kind) + " fault at " + proc.describe(addr) + " size " + std::to_string(size);
    if (!proc.opts.precise_faults) { fault(what, pc ? pc : jit_->GetPC(), addr); return; }
    const bool write = std::strstr(kind, "write") || std::strcmp(kind, "atomic") == 0;
    const int need = write ? kProtWrite : kProtRead;
    // An access across a page boundary fails at the first byte that is not permitted.
    const uint64_t next = GuestMemory::page_floor(addr) + GuestMemory::kPage;
    if (addr + size > next && proc.mem.permits(addr, next - addr, need)) size -= next - addr, addr = next;
    // arm64/proc_reg.h: DABORT_EL0, IL, WNR, alignment, level-3 translation and
    // permission faults; mach/arm/exception.h EXC_ARM_DA_ALIGN. A mapped, permitted
    // page that cannot be paged in is a memory error.
    const uint32_t code = !proc.mem.permits(addr, size, kProtNone) ? 1u : !proc.mem.permits(addr, size, need) ? 2u :
        std::strstr(kind, "misaligned") ? 0x101u : 10u;
    // WNR is clear for an atomic operation when its read already fails.
    const bool wnr = write && (std::strcmp(kind, "atomic") || proc.mem.permits(addr, size, kProtRead));
    const uint32_t syndrome = (0x24u << 26) | (1u << 25) | (wnr ? 1u << 6 : 0) |
        (code == 1 ? 7u : code == 2 ? 15u : code == 0x101 ? 0x21u : 16u);
    memory_abort_ = MemoryAbort{std::move(what), addr, code, syndrome, pc};
    jit_->HaltExecution(HaltReason::MemoryAbort);
}

// xnu-10002.81.5 arm64/proc_reg.h TCR_TBI0_TOPBYTE_IGNORED
static constexpr uint64_t untagged(uint64_t addr) { return addr & 0x00ffffffffffffffULL; }

template <typename T>
T Cpu::read(uint64_t addr) {
    addr = untagged(addr);
    T v{};
    if (!proc.mem.read(addr, &v, sizeof(T))) {
        memory_fault("read", addr, sizeof(T));
        return v;
    }
    return v;
}

template <typename T>
void Cpu::write(uint64_t addr, T value) {
    addr = untagged(addr);
    if (!proc.mem.write(addr, &value, sizeof(T))) {
        memory_fault("write", addr, sizeof(T));
        return;
    }
}

template <typename T>
bool Cpu::write_exclusive(uint64_t addr, T value, T expected) {
    if (memory_abort_) return false; // its value comes from a read that failed
    addr = untagged(addr);
    auto access = proc.mem.lock_access(addr, sizeof(T), kProtWrite);
    if (!access) {
        memory_fault("exclusive write", addr, sizeof(T));
        return false;
    }
    if (addr % sizeof(T)) {
        access.reset();
        memory_fault("misaligned exclusive write", addr, sizeof(T));
        return false;
    }
    std::atomic_ref<T> ref(*reinterpret_cast<T*>(access->data));
    return ref.compare_exchange_strong(expected, value);
}

std::optional<std::uint32_t> Cpu::MemoryReadCode(VAddr vaddr) {
    std::uint32_t word;
    if (!MemoryReadCodeWords(vaddr, &word, 1)) return {};
    return word;
}

bool Cpu::MemoryReadCodeWords(VAddr vaddr, std::uint32_t* out, size_t count) {
    if (!proc.mem.fetch_instructions(vaddr, out, count)) return false;
    for (const auto& site : probe_sites())
        for (size_t i = 0; i < count; ++i)
            if (site.matches(vaddr + 4 * i) && (out[i] & 0xFFFFF01Fu) == 0xD503201Fu) out[i] = 0xD4000001u | (kProbeSvc << 5);
    return true;
}

std::uint8_t Cpu::MemoryRead8(VAddr a) { return read<uint8_t>(a); }
std::uint16_t Cpu::MemoryRead16(VAddr a) { return read<uint16_t>(a); }
std::uint32_t Cpu::MemoryRead32(VAddr a) { return read<uint32_t>(a); }
std::uint64_t Cpu::MemoryRead64(VAddr a) { return read<uint64_t>(a); }
Vector Cpu::MemoryRead128(VAddr a) {
    a = untagged(a);
    Vector v{};
    if (!proc.mem.read(a, v.data(), 16)) {
        memory_fault("read", a, 16);
        return v;
    }
    return v;
}
void Cpu::MemoryWrite8(VAddr a, std::uint8_t v) { write(a, v); }
void Cpu::MemoryWrite16(VAddr a, std::uint16_t v) { write(a, v); }
void Cpu::MemoryWrite32(VAddr a, std::uint32_t v) { write(a, v); }
void Cpu::MemoryWrite64(VAddr a, std::uint64_t v) { write(a, v); }
void Cpu::MemoryWrite128(VAddr a, Vector v) {
    a = untagged(a);
    if (!proc.mem.write(a, v.data(), 16)) {
        memory_fault("write", a, 16);
        return;
    }
}
bool Cpu::MemoryWriteExclusive8(VAddr a, std::uint8_t v, std::uint8_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive16(VAddr a, std::uint16_t v, std::uint16_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive32(VAddr a, std::uint32_t v, std::uint32_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive64(VAddr a, std::uint64_t v, std::uint64_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive128(VAddr a, Vector v, Vector e) {
    if (memory_abort_) return false;
    a = untagged(a);
    auto access = proc.mem.lock_access(a, 16, kProtWrite);
    if (!access || a % 16) {
        access.reset();
        memory_fault(a % 16 ? "misaligned exclusive write" : "exclusive write", a, 16);
        return false;
    }
#ifdef _WIN32
    long long cmp[2] = {static_cast<long long>(e[0]), static_cast<long long>(e[1])};
    return _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(access->data),
                                          static_cast<long long>(v[1]), static_cast<long long>(v[0]), cmp) != 0;
#else
    unsigned __int128 expected = (unsigned __int128)e[1] << 64 | e[0];
    unsigned __int128 desired = (unsigned __int128)v[1] << 64 | v[0];
    return __atomic_compare_exchange_n(reinterpret_cast<unsigned __int128*>(access->data), &expected, desired, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
#endif
}

void Cpu::InterpreterFallback(VAddr pc, size_t num_instructions) {
    uint32_t insn = 0;
    proc.mem.fetch_instructions(pc, &insn, 1);
    fault("instruction not supported by the JIT (" + hex(insn) + ", " + std::to_string(num_instructions) +
              " instruction(s)) at " + proc.describe(pc),
          pc, 0);
}

namespace {

// LD<op>/SWP on a naturally aligned host location; returns the old value.
template <typename T>
uint64_t lse_rmw(T* p, unsigned opc, bool swp, T s) {
    using S = std::make_signed_t<T>;
    std::atomic_ref<T> a(*p);
    if (swp) return a.exchange(s);
    switch (opc) {
    case 0: return a.fetch_add(s);
    case 1: return a.fetch_and(T(~s));  // LDCLR
    case 2: return a.fetch_xor(s);
    case 3: return a.fetch_or(s);       // LDSET
    default: break;
    }
    T old = a.load();
    for (;;) {
        T next;
        switch (opc) {
        case 4: next = S(old) > S(s) ? old : s; break;  // LDSMAX
        case 5: next = S(old) < S(s) ? old : s; break;  // LDSMIN
        case 6: next = old > s ? old : s; break;        // LDUMAX
        default: next = old < s ? old : s; break;       // LDUMIN
        }
        if (a.compare_exchange_weak(old, next)) return old;
    }
}

template <typename T>
uint64_t lse_cas(T* p, T expected, T desired) {
    std::atomic_ref<T> a(*p);
    a.compare_exchange_strong(expected, desired);
    return expected;  // holds the old memory value either way
}

}  // namespace

// Executes the LSE instruction at PC-4 (see native/dynarmic_ext/ipa_a64_ext.cpp).
void Cpu::host_atomic() {
    const uint64_t pc = jit_->GetPC() - 4;
    uint32_t w = 0;
    if (!proc.mem.fetch_instructions(pc, &w, 1)) return fault("host atomic: cannot read instruction", pc, pc);
    auto reg = [&](unsigned r) -> uint64_t { return r >= 31 ? 0 : jit_->GetRegister(r); };
    auto set = [&](unsigned r, uint64_t v) {
        if (r < 31) jit_->SetRegister(r, v);
    };
    const unsigned Rn = (w >> 5) & 31, Rt = w & 31, Rs = (w >> 16) & 31;
    // xnu-10002.81.5 arm64/proc_reg.h TCR_TBI0_TOPBYTE_IGNORED:
    // LSE uses the same user data address translation as JIT loads/stores.
    const uint64_t addr = (Rn == 31 ? jit_->GetSP() : jit_->GetRegister(Rn)) & 0x00ffffffffffffffULL;
    std::optional<GuestMemory::LockedAccess> locked_access;
    auto access = [&](uint64_t bytes) -> uint8_t* {
        if (addr % bytes) {
            fault("misaligned atomic access at " + proc.describe(addr) + " by " + hex(w) + " at " + proc.describe(pc), pc,
                  addr);
            return nullptr;
        }
        locked_access = proc.mem.lock_access(addr, bytes, kProtRead | kProtWrite);
        if (!locked_access) {
            memory_fault("atomic", addr, size_t(bytes), pc); // the JIT is already at the next instruction
            return nullptr;
        }
        return locked_access->data;
    };
    if ((w & 0x3F200C00) == 0x38200000) {  // LD<op> / SWP, sizes B/H/W/X
        const unsigned size = w >> 30;
        const unsigned opc = (w >> 12) & 7;
        const bool swp = (w >> 15) & 1;
        uint8_t* p = access(uint64_t(1) << size);
        if (!p) return;
        const uint64_t s = reg(Rs);
        uint64_t old = 0;
        switch (size) {
        case 0: old = lse_rmw(reinterpret_cast<uint8_t*>(p), opc, swp, uint8_t(s)); break;
        case 1: old = lse_rmw(reinterpret_cast<uint16_t*>(p), opc, swp, uint16_t(s)); break;
        case 2: old = lse_rmw(reinterpret_cast<uint32_t*>(p), opc, swp, uint32_t(s)); break;
        default: old = lse_rmw(reinterpret_cast<uint64_t*>(p), opc, swp, s); break;
        }
        set(Rt, old);
        return;
    }
    if ((w & 0x3FA07C00) == 0x08A07C00) {  // CAS{B,H}, CAS (W/X)
        const unsigned size = w >> 30;
        uint8_t* p = access(uint64_t(1) << size);
        if (!p) return;
        const uint64_t e = reg(Rs), d = reg(Rt);
        uint64_t old = 0;
        switch (size) {
        case 0: old = lse_cas(reinterpret_cast<uint8_t*>(p), uint8_t(e), uint8_t(d)); break;
        case 1: old = lse_cas(reinterpret_cast<uint16_t*>(p), uint16_t(e), uint16_t(d)); break;
        case 2: old = lse_cas(reinterpret_cast<uint32_t*>(p), uint32_t(e), uint32_t(d)); break;
        default: old = lse_cas(reinterpret_cast<uint64_t*>(p), e, d); break;
        }
        set(Rs, old);
        return;
    }
    if ((w & 0xBFA07C00) == 0x08207C00) {  // CASP (W pair / X pair)
        if ((Rs & 1) || (Rt & 1)) return fault("CASP with odd register " + hex(w), pc, 0);
        if (!((w >> 30) & 1)) {
            uint8_t* p = access(8);
            if (!p) return;
            const uint64_t e = (reg(Rs) & 0xFFFFFFFF) | (reg(Rs + 1) << 32);
            const uint64_t d = (reg(Rt) & 0xFFFFFFFF) | (reg(Rt + 1) << 32);
            const uint64_t old = lse_cas(reinterpret_cast<uint64_t*>(p), e, d);
            set(Rs, old & 0xFFFFFFFF);
            set(Rs + 1, old >> 32);
            return;
        }
        uint8_t* p = access(16);
        if (!p) return;
#ifdef _WIN32
        long long cmp[2] = {static_cast<long long>(reg(Rs)), static_cast<long long>(reg(Rs + 1))};
        _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(p), static_cast<long long>(reg(Rt + 1)),
                                       static_cast<long long>(reg(Rt)), cmp);
        set(Rs, uint64_t(cmp[0]));
        set(Rs + 1, uint64_t(cmp[1]));
#else
        unsigned __int128 e = (unsigned __int128)reg(Rs + 1) << 64 | reg(Rs);
        const unsigned __int128 d = (unsigned __int128)reg(Rt + 1) << 64 | reg(Rt);
        __atomic_compare_exchange_n(reinterpret_cast<unsigned __int128*>(p), &e, d, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST);
        set(Rs, uint64_t(e));
        set(Rs + 1, uint64_t(e >> 64));
#endif
        return;
    }
    fault("host atomic trap for unknown instruction " + hex(w) + " at " + proc.describe(pc), pc, 0);
}

// The core of the virtual device on which a thread is, for TPIDR_EL0. Two threads that run at the same time should have
// different ones, so this follows the physical cores of the PC, counted off over those of the device.
static uint64_t current_cpu_number() {
#ifdef _WIN32
    static const std::array<uint8_t, 64> cores = [] {
        std::array<uint8_t, 64> of{};
        DWORD size = 0;
        GetLogicalProcessorInformation(nullptr, &size);
        std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> all(size / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION));
        const unsigned count = std::clamp(std::thread::hardware_concurrency(), 1u, 8u); // hw.ncpu (bsd.cpp)
        unsigned core = 0;
        if (GetLogicalProcessorInformation(all.data(), &size))
            for (const auto& each : all) {
                if (each.Relationship != RelationProcessorCore) continue;
                for (unsigned i = 0; i < 64; ++i)
                    if (each.ProcessorMask >> i & 1) of[i] = uint8_t(core % count);
                ++core;
            }
        return of;
    }();
    return cores[GetCurrentProcessorNumber() & 63];
#else
    return 0;
#endif
}

void Cpu::CallSVC(std::uint32_t swi) {
    if (swi == kHostAtomicSvc) {
        host_atomic();
        return;
    }
    std::optional<IpcMutex::Scope> ipc;
    if (IpcMutex::tracing) {
        const auto kind = swi == kBridgeSvc ? IpcMutex::Kind::Bridge
                        : swi == Hle::kSvcImm ? IpcMutex::Kind::Hle : IpcMutex::Kind::Svc;
        const int64_t number = kind == IpcMutex::Kind::Svc ? arm64_svc_number(x(16)) : int64_t(x(16));
        ipc.emplace(IpcMutex::Context{kind, proc.pid, number, thread.exec_main_thread && proc.foreground_application});
    }
    std::optional<MainCall> measurement;
    if (main_calls && swi != Hle::kSvcImm && !(swi == kProbeSvc && !probe_sites().empty()))
        measurement.emplace(*this,swi);
    std::optional<MainWait> waited;
    if (MainWait::on && thread.exec_main_thread && proc.foreground_application && swi != Hle::kSvcImm) waited.emplace(*this, swi);
    // Host and kernel callbacks can block or reenter via another Cpu. The
    // outer JIT does not execute guest instructions until this scope exits.
    struct KernelBoundary {
        Cpu& cpu;
        explicit KernelBoundary(Cpu& owner) : cpu(owner) {
            if (cpu.quiescence_) cpu.observed_generation_.store(Quiescence::idle, std::memory_order_release);
        }
        ~KernelBoundary() {
            if (cpu.quiescence_) cpu.quiescence_->join(cpu.observed_generation_);
            // xnu-10002.81.5 cswitch.s set_thread_registers: the core and the cluster (always 0 here, hw.nperflevels is 1).
            // libsyscall/os/tsd.h _os_cpu_number: malloc has a magazine for each core. With one number for all of them,
            // every thread of an App would take turns at the lock of the first one.
            cpu.thread.tpidr_el0 = current_cpu_number();
        }
    } boundary(*this);
    if (swi == Hle::kSvcImm) {
        const uint64_t id = jit_->GetRegister(16);
        if (id == Hle::kReturnId) {
            stop(Stop::Returned);
            return;
        }
        proc.hle.dispatch(*this, id);
        return;
    }
    if (swi == kProbeSvc && !probe_sites().empty()) {
        const uint64_t at = jit_->GetPC() - 4;
        bool entry_only = false;
        for (const auto& site : probe_sites())
            if (site.matches(at)) entry_only = site.entry_only;
        std::fprintf(stderr, "[probe] %s pid=%u x0=%llx x1=%llx x2=%llx x3=%llx x4=%llx x5=%llx lr=%s\n", proc.describe(at).c_str(),
                     proc.pid, (unsigned long long)x(0), (unsigned long long)x(1), (unsigned long long)x(2), (unsigned long long)x(3),
                     (unsigned long long)x(4), (unsigned long long)x(5), proc.describe(x(30)).c_str());
        if (std::getenv("IPA_PROBE_BACKTRACE")) std::fprintf(stderr, "%s", backtrace(at).c_str());
        // IPA_PROBE_MEMORY=N: the 192 bytes that x0..x3 point at, when
        // readable, and the same for the pointers found there, N levels deep.
        if (const char* depth = std::getenv("IPA_PROBE_MEMORY")) {
            std::vector<std::pair<uint64_t, int>> todo;
            std::set<uint64_t> seen;
            for (int r = 3; r >= 0; --r) todo.push_back({x(r), std::max(1, std::atoi(depth))});
            for (int dumps = 0; !todo.empty() && dumps < 160;) {
                const auto [address, levels] = todo.back();
                todo.pop_back();
                uint8_t bytes[192];
                if (address < 0x100000000ull || address & 7 || !seen.insert(address).second ||
                    !proc.mem.read(address, bytes, sizeof bytes)) continue;
                ++dumps;
                std::string line = "[probe]   " + hex(address) + ":", ascii;
                char text[4];
                for (size_t i = 0; i < sizeof bytes; ++i) {
                    std::snprintf(text, sizeof text, "%02x", bytes[i]);
                    line += (i % 8 ? "" : " ");
                    line += text;
                    ascii += bytes[i] >= 32 && bytes[i] < 127 ? char(bytes[i]) : '.';
                }
                std::fprintf(stderr, "%s  %s\n", line.c_str(), ascii.c_str());
                if (levels > 1)
                    for (int i = int(sizeof bytes / 8) - 1; i >= 0; --i) {
                        uint64_t next;
                        std::memcpy(&next, bytes + 8 * i, 8);
                        todo.push_back({next & 0x0000007ffffffff8ull, levels - 1});
                    }
            }
        }
        if (entry_only) return;
        static std::mutex stubs_mutex;
        static std::unordered_map<Process*, uint64_t> stubs;
        uint64_t stub;
        {
            std::lock_guard lock(stubs_mutex);
            auto& s = stubs[&proc];
            if (!s)
                s = proc.hle.make_stub("probe-return", [](Cpu& cpu) {
                    if (probe_frames.empty()) return;
                    const ProbeFrame frame = probe_frames.back();
                    probe_frames.pop_back();
                    std::fprintf(stderr, "[probe] %s returned x0=%llx\n", cpu.proc.describe(frame.pc).c_str(), (unsigned long long)cpu.x(0));
                    cpu.set_x(30, frame.lr);
                });
            stub = s;
        }
        probe_frames.push_back({at, x(30)});
        set_x(30, stub);
        return;
    }
    if (swi == kBridgeSvc) {  // IPAShim bridge (bridge.cpp)
        struct InBridge {
            GuestThread& t;
            explicit InBridge(GuestThread& t) : t(t) { t.in_bridge = true; }
            ~InBridge() { t.in_bridge = false; }
        } in_bridge(thread);
        bridge_call(*this);
        return;
    }
    // xnu-10002.81.5 osfmk/arm64/sleh.c dispatches every ESR_EC_SVC_64
    // to handle_svc(state), without checking the instruction's immediate.
    // The syscall selector is signed w16. Host bridge immediates were handled above.
    {
        // While in the kernel this thread cannot be inside a restartable range.
        struct InKernel {
            GuestThread& t;
            explicit InKernel(Cpu& cpu) : t(cpu.thread) {
                t.enter_kernel(cpu);
                if (t.workqueue_thread) {
                    const auto at = t.kernel_entered_at.load(std::memory_order_relaxed);
                    if (at != UINT64_MAX) t.proc.kernel.workqueue_worker_entered(at);
                }
            }
            ~InKernel() {
                if (t.cpu_limited.load(std::memory_order_relaxed)) t.block_over_cpu_limit();
                t.leave_kernel();
            }
        } in_kernel(*this);
        // Darwin kernel entry: signed w16 >= 0 BSD syscall, w16 < 0 Mach trap;
        // 0x80000000 selects the ARM platform calls (xnu arm64/sleh.c).
        // Unknown interfaces stop except in the explicit ENOSYS diagnostic.
        const int64_t num = arm64_svc_number(jit_->GetRegister(16));
        // xnu-10002.81.5 osfmk/arm64/sleh.c handle_svc: the platform and
        // ARM time traps return before the ordinary syscall statistics.
        const auto trap = int32_t(num);
        if (uint32_t(trap) != 0x80000000u && trap != -3 && trap != -4) {
            auto& counter = trap < 0 ? proc.task_events.syscalls_mach : proc.task_events.syscalls_unix;
            counter.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t at = jit_->GetPC() - 4;
        // Diagnostics: guest call stack at selected kernel entries.
        if (!proc.opts.backtrace_syscalls.empty() &&
            std::find(proc.opts.backtrace_syscalls.begin(), proc.opts.backtrace_syscalls.end(), num) !=
                proc.opts.backtrace_syscalls.end())
            std::fprintf(stderr, "[backtrace] %s %lld x0=%llx x1=%llx\n%s", num < 0 ? "trap" : "sys",
                         (long long)(num < 0 ? -num : num), (unsigned long long)jit_->GetRegister(0),
                         (unsigned long long)jit_->GetRegister(1), backtrace(at).c_str());
        if (proc.opts.trace_kernel) {
            const uint64_t a0 = jit_->GetRegister(0), a1 = jit_->GetRegister(1), a2 = jit_->GetRegister(2);
            uint32_t msg_id = 0;
            if (num == -47) msg_id = uint32_t(jit_->GetRegister(4) >> 32);
            const bool handled = proc.kernel.handle(*this, num);
            std::fprintf(stderr, "[kernel] %s %lld (%llx %llx %llx)%s -> x0=%llx%s from %s\n", num < 0 ? "trap" : "sys",
                         (long long)(num < 0 ? -num : num), (unsigned long long)a0, (unsigned long long)a1,
                         (unsigned long long)a2, msg_id ? (" msgh_id=" + std::to_string(msg_id)).c_str() : "",
                         (unsigned long long)jit_->GetRegister(0), handled ? "" : " UNHANDLED",
                         proc.describe(jit_->GetRegister(30)).c_str());
            if (handled) return;
        } else if (proc.kernel.handle(*this, num)) {
            return;
        }
        const std::string what = (num >= 0 ? "BSD syscall #" + std::to_string(num) : "Mach trap #" + std::to_string(-num)) +
                                 " (x0=" + hex(jit_->GetRegister(0)) + " x1=" + hex(jit_->GetRegister(1)) + ") at " +
                                 proc.describe(at) + ", LR " + proc.describe(jit_->GetRegister(30));
        std::string detail;
        if (num == -47 || num == -31) {  // mach_msg2 / mach_msg: name the MIG routine
            const uint64_t msg = jit_->GetRegister(0);
            auto id = proc.mem.load<int32_t>(msg + 20);
            auto remote = proc.mem.load<uint32_t>(msg + 8);
            if (id && remote) detail = " msgh_id=" + std::to_string(*id) + " remote_port=" + hex(*remote);
        }
        proc.note_syscall(num, what + detail);
        if (!proc.opts.syscall_enosys) return fault("unimplemented " + what + detail, at, 0);
        if (num >= 0) {
            jit_->SetRegister(0, 78);                             // ENOSYS
            jit_->SetPstate(jit_->GetPstate() | (1u << 29));      // carry = error
        } else {
            jit_->SetRegister(0, 5);  // KERN_FAILURE
        }
        return;
    }
}

// A JIT writes code through a writable alias of its executable mapping and then
// runs sys_icache_invalidate (libplatform cache.s): IC IVAU on each line of the
// executable addresses. Translations of those lines are made again on next entry.
// Model a 64-byte I-cache line (CTR_EL0.IminLine = 4, in log2 words),
// matching the IC IVAU stride of 21D61 libsystem_platform. The 128-byte
// system cache line need not be the L1 instruction line (xnu-10002.81.5
// osfmk/arm/cpuid.c reads CSSELR_INSTR separately from DATA_UNIFIED).
void Cpu::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, VAddr value) {
    constexpr uint64_t kLine = 64;
    if (op == Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU)
        proc.translations.invalidate(value & ~(kLine - 1) & 0x0000FFFFFFFFFFFFull, kLine);
    else
        proc.translations.invalidate(0, uint64_t(1) << 48);
}

void Cpu::ExceptionRaised(VAddr pc, Exception exception) {
    switch (exception) {
    case Exception::NoExecuteFault:
        if (auto name = proc.loader ? proc.loader->traps().name_at(pc) : std::nullopt)
            fault("call to missing symbol " + *name + " from " + proc.describe(jit_->GetRegister(30) - 4), pc, pc);
        else
            fault("execute fault at " + proc.describe(pc) + " (LR " + proc.describe(jit_->GetRegister(30)) + ")", pc, pc);
        return;
    case Exception::Breakpoint: {
        uint32_t insn = 0;
        proc.mem.fetch_instructions(pc, &insn, 1);
        fault("brk #" + hex((insn >> 5) & 0xFFFF) + " (trap) at " + proc.describe(pc), pc, 0, true);
        return;
    }
    case Exception::UnallocatedEncoding:
    case Exception::ReservedValue:
    case Exception::UnpredictableInstruction: {
        uint32_t insn = 0;
        proc.mem.fetch_instructions(pc, &insn, 1);
        fault("undefined/unsupported instruction " + hex(insn) + " at " + proc.describe(pc), pc, 0);
        return;
    }
    default:
        // Hints (WFE, YIELD, SEV...) are not hooked; nothing to do.
        return;
    }
}

uint64_t Cpu::counter_ticks() { return mach_ticks(); } // commpage.cpp

// --- GuestThread -------------------------------------------------------------

GuestThread::GuestThread(Process& p, int id, uint64_t low, uint64_t size, uint64_t block_addr)
    : proc(p),
      processor_id(id),
      stack_low(low),
      stack_size(size),
      block(block_addr),
      tsd(block_addr + kPthreadOffset + kTsdOffset),
      tpidrro_el0(block_addr + kPthreadOffset + kTsdOffset),
      host_schedule(std::make_shared<HostSchedule>()) {}

void GuestThread::refresh_host_schedule(bool defer) {
    // xnu-10002.81.5 osfmk/kern/thread_policy.c thread_policy_update_internal_spinlocked
    // and thread_qos_policy_params: interactive is above user-initiated (37).
    // Leave the host priority floor at NORMAL even for DARWIN_BG lock holders.
    using Role = HostSchedule::Role;
    host_schedule->request(effective_darwin_bg() ? Role::background :
                           !time_constraint && effective_priority() > 37 ? Role::interactive : Role::normal, defer);
}

GuestThread::~GuestThread() {
#ifdef _WIN32
    set_work_interval(nullptr); // work_interval_thread_terminate
    detach_host();
#endif
    if (host.joinable()) host.detach();
}

uint64_t GuestThread::errno_address() const { return block; }

RunResult GuestThread::call(uint64_t fn, std::initializer_list<uint64_t> args) {
    const int d = depth_ + 1;
    if (d >= 32) {
        fault = Fault{"host->guest call nesting too deep", fn, 0, 0};
        return {Stop::Fault, 0};
    }
    {
        std::lock_guard lock(cpus_mutex_);
        if (size_t(d) >= cpus_.size()) cpus_.push_back(std::make_unique<Cpu>(proc, *this, d));
        depth_ = d;
    }
    // Nested calls run below the interrupted frame (skip the 128-byte red zone).
    const uint64_t sp = d == 0 ? stack_low + stack_size : cpus_[size_t(d - 1)]->sp() - 256;
    const bool host_call = in_bridge.exchange(false); // guest code runs again
    RunResult r = cpus_[size_t(d)]->run(fn, sp, args);
    in_bridge = host_call;
    {
        std::lock_guard lock(cpus_mutex_);
        --depth_;
        // The calling frame is inside a host call, where no restartable range
        // is live: that answers a request the nested call left without one.
        reset_pcs_pending = false;
        suspension_changed_.notify_all();
    }
    return r;
}

RunResult GuestThread::start(uint64_t entry, uint64_t stack, std::initializer_list<uint64_t> args) {
    if (depth_ != -1) throw std::runtime_error("exec on an active guest thread");
    {
        std::unique_lock lock(cpus_mutex_);
        // A task_threads observer can already hold this worker while it has
        // no running Cpu. Keep the saved context available until release.
        suspension_changed_.wait(lock, [&] { return !user_stop_count_ || proc.exiting; });
        if (proc.exiting) return {Stop::Exit, 0};
        if (cpus_.empty()) cpus_.push_back(std::make_unique<Cpu>(proc, *this, 0));
        depth_ = 0;
    }
#if defined(_WIN32)
    // A workqueue thread can re-enter start() for multiple batches before exit.
    std::optional<ProcessClock::Execution> executing;
    if (!workqueue_thread) executing.emplace(proc.cpu_clock);
    attach_host();
#endif
    profiler::ThreadScope profiled(*this);
#ifdef _WIN32
    host_schedule->bind(exec_main_thread, proc.foreground_application);
#endif
    std::optional<MainCalls> trace;
    if (exec_main_thread && proc.foreground_application) {
        const char* value = std::getenv("IPA_TRACE_MAIN_SVC");
        if (value && !std::strcmp(value,"1")) {
            trace.emplace().slow.reserve(131072);
        }
    }
    RunResult result;
    {
        struct TraceScope {
            MainCalls* previous = main_calls;
            ~TraceScope() { main_calls = previous; }
        } scope;
        main_calls = trace ? &*trace : nullptr;
        result = cpus_[0]->run(entry, stack, args, true);
    }
    if (trace) trace->report(proc.pid);
#ifdef _WIN32
    if (exec_main_thread && proc.foreground_application && std::getenv("IPA_CHECK_LOANS"))
        std::fprintf(stderr, "[loans] pid=%u made=%llu lent=%lld\n", proc.pid, (unsigned long long)HostSchedule::made.load(),
                     (long long)HostSchedule::lent.load());
#endif
    {
        std::lock_guard lock(cpus_mutex_);
        saved_state_ = cpus_[0]->register_state();
        depth_ = -1;
        reset_pcs_pending = false;
        suspension_changed_.notify_all();
    }
    // Main-thread exit can wait for workers without going through
    // Process::forget_thread. Workqueue start() returns between batches and
    // must keep the same registration until the actual worker is retired.
    if (!workqueue_thread) {
        finished = true;
        proc.kernel.release_thread_exception_ports(*this);
    }
    return result;
}

void GuestThread::release_cpus() {
    std::vector<std::unique_ptr<Cpu>> cpus;
    std::lock_guard lock(cpus_mutex_);
    if (depth_ < 0) cpus.swap(cpus_);
}

void GuestThread::request_exit() {
    std::lock_guard lock(cpus_mutex_);
    for (auto& c : cpus_) c->request_exit();
    suspension_changed_.notify_all();
}

bool GuestThread::request_reset_pcs() {
    std::lock_guard lock(cpus_mutex_);
    if (depth_ < 0) return false; // not executing guest code yet
    cpus_[size_t(depth_)]->request_reset_pcs();
    if (parked_) suspension_changed_.notify_all();
    return true;
}

// xnu-10002.81.5 kern/thread_act.c::thread_suspend/thread_resume,
// thread_hold/thread_release. A remote caller waits for the AST boundary.
// A thread inside a syscall cannot return to guest execution while held.
int GuestThread::suspend(bool self) {
    std::unique_lock lock(cpus_mutex_);
    if (finished || proc.exiting) return 37; // KERN_TERMINATED
    if (++user_stop_count_ == 1 && depth_ >= 0 && !in_kernel)
        cpus_[size_t(depth_)]->request_suspend();
    if (!self)
        suspension_changed_.wait(lock, [&] { return depth_ < 0 || in_kernel || parked_ || proc.exiting; });
    return 0;
}

int GuestThread::resume() {
    std::lock_guard lock(cpus_mutex_);
    if (finished || proc.exiting) return 37;
    if (!user_stop_count_) return 5; // KERN_FAILURE
    if (!--user_stop_count_) suspension_changed_.notify_all();
    return 0;
}

// xnu-10002.81.5 osfmk/kern/thread_act.c thread_abort_safely,
// thread_apc_ast and sched_prim.c thread_mark_wait_locked. A running
// user thread has already passed the return-to-user AST boundary: no
// interruption of a future trap. In kernel, the pending bit also covers
// the interval before a safe wait is registered. Never unpark a suspended
// user thread and never turn this into pthread cancellation.
int GuestThread::abort_safely(bool signal_ast) {
    std::lock_guard lock(cpus_mutex_);
    if (finished || proc.exiting) return 37; // KERN_TERMINATED
    if (in_kernel) safe_abort_.store(true, std::memory_order_relaxed);
    // check_actforsig sets AST_BSD even when the target isn't sleeping.
    // Only the owning CPU builds a signal frame at the return-to-user boundary.
    if (signal_ast && depth_ >= 0) cpus_[size_t(depth_)]->request_suspend();
    return 0;
}

void GuestThread::enter_kernel(Cpu& cpu) {
    std::lock_guard lock(cpus_mutex_);
    // Like the EL0 exception frame: capture arguments before kernel code
    // changes return registers, including when a wait releases the IPC lock.
    // Construct the trivial ARM state directly in its slot. Assignment makes
    // MSVC copy the whole 272-byte result from a second frame on the stack.
    ::new (&saved_state_) ArmThreadState64(cpu.register_state());
    // XNU 10002.81.5 sys_ulock_wait2: waits marked WORKQ_DATA_CONTENTION
    // use THREAD_WAIT_NOREPORT (kern_types.h). Do not count this worker
    // as stalled, even when a different worker triggers a timer recheck.
    // arm/systemcalls.c: for indirect BSD calls the operation is in x1.
    // Only workers can appear in workqueue_running_ (workqueue.cpp).
    // Other threads have no stalled window to start on kernel entry.
    if (workqueue_thread) {
        const auto& x = saved_state_.x;
        const auto svc = arm64_svc_number(x[16]);
        const auto number = svc ? svc : int32_t(uint16_t(x[0]));
        const bool no_report = (number == 515 || number == 544) && (x[svc ? 0 : 1] & 0x10000u);
        kernel_entered_at.store(no_report ? UINT64_MAX : Cpu::counter_ticks(), std::memory_order_relaxed);
    }
    in_kernel = true;
    // A signal may have raced the last guest instruction before this trap.
    if (deliverable_signals()) safe_abort_.store(true, std::memory_order_relaxed);
    if (user_stop_count_) suspension_changed_.notify_all();
}

void GuestThread::leave_kernel() {
    std::unique_lock lock(cpus_mutex_);
    if (user_stop_count_)
        suspension_changed_.wait(lock, [&] { return !user_stop_count_ || proc.exiting; });
    if (safe_abort_pending()) safe_abort_.store(false, std::memory_order_relaxed);
    if (new_registers_ || new_vectors_) {
        // The saved context was replaced during the call, whose result still goes
        // to x0, x1 and the carry flag (arm_prepare_syscall_return, mach_syscall).
        auto& cpu = *cpus_[size_t(depth_)];
        const auto now = cpu.register_state();
        auto next = new_registers_.value_or(now);
        next.x[0] = now.x[0];
        if (arm64_svc_number(saved_state_.x[16]) >= 0) {
            next.x[1] = now.x[1];
            next.cpsr = (next.cpsr & ~(1u << 29)) | (now.cpsr & (1u << 29));
        }
        cpu.set_state(next, new_vectors_ ? *new_vectors_ : cpu.vector_state());
        new_registers_.reset();
        new_vectors_.reset();
    }
    in_kernel = false;
}

void GuestThread::suspension_point(Cpu& cpu) {
    std::unique_lock lock(cpus_mutex_);
    if (!user_stop_count_) return;
    parked_ = true;
    suspension_changed_.notify_all();
    while (user_stop_count_ && !proc.exiting) {
        // A stopped thread may still need to acknowledge AST_RESET_PCS.
        if (reset_pcs_pending) {
            cpu.apply_restartable_recovery();
            reset_pcs_pending = false;
        }
        suspension_changed_.wait(lock, [&] { return !user_stop_count_ || proc.exiting || reset_pcs_pending; });
    }
    parked_ = false;
}

std::optional<ArmThreadState64> GuestThread::stopped_state() {
    std::lock_guard lock(cpus_mutex_);
    if (parked_ && depth_ >= 0) return cpus_[size_t(depth_)]->register_state();
    if (in_kernel || depth_ < 0) return saved_state_;
    return {};
}

bool GuestThread::set_stopped_state(const ArmThreadState64* registers, const VectorState* vectors) {
    std::lock_guard lock(cpus_mutex_);
    if (depth_ < 0) return false;
    // arm64/status.c thread_state64_to_saved_state: only the flags of the CPSR.
    const auto merged = [&](uint32_t cpsr) {
        auto state = *registers;
        state.cpsr = (cpsr & ~0xf0000000u) | (state.cpsr & 0xf0000000u);
        state.flags = 1;
        return state;
    };
    auto& cpu = *cpus_[size_t(depth_)];
    if (parked_) { // waits in suspension_point, outside of its translated code
        const auto now = cpu.register_state();
        cpu.set_state(registers ? merged(now.cpsr) : now, vectors ? *vectors : cpu.vector_state());
        return true;
    }
    if (!in_kernel) return false;
    if (registers) saved_state_ = *(new_registers_ = merged(saved_state_.cpsr));
    if (vectors) new_vectors_ = *vectors;
    return true;
}

VectorState GuestThread::stopped_vectors() {
    std::lock_guard lock(cpus_mutex_);
    if (new_vectors_) return *new_vectors_;
    return depth_ >= 0 ? cpus_[size_t(depth_)]->vector_state() : VectorState{};
}

void GuestThread::prepare_pthread(const ArmThreadState64& initial, bool suspended) {
    std::lock_guard lock(cpus_mutex_);
    saved_state_ = initial;
    user_stop_count_ = suspended ? 1 : 0;
}

GuestThread::StopSnapshot GuestThread::stop_snapshot() {
    // cpus_mutex_ guards the vector, not a running JIT's registers. Obtain
    // one kernel entry, suspension or final state. Drop the CPU lock before
    // acquiring any VM locks or resolving symbols.
    const auto state = stopped_state();
    if (!state) return {"none (running)", "  (running)\n"};
    if (!state->pc && !state->sp) return {"none (not started)", "  (not started)\n"};
    const auto& x = state->x;
    char text[200];
    std::snprintf(text, sizeof text, "w16=%d x16=%llx x0..x6=%llx %llx %llx %llx %llx %llx %llx",
                  arm64_svc_number(x[16]), (unsigned long long)x[16],
                  (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
                  (unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5],
                  (unsigned long long)x[6]);
    std::string frames = "  #0 " + proc.describe(state->pc) + "\n  #1 " + proc.describe(x[30]) + "\n";
    // A peer can resume during unwinding. Confine atomic frame reads to
    // the readable region containing the sampled SP.
    const auto stack = proc.mem.region_at(state->sp);
    uint64_t fp = x[29];
    for (int i = 2; i < 64 && stack && (stack->prot & kProtRead) &&
         !(fp & 7) && fp >= state->sp && stack->size >= 16 &&
         fp - stack->start <= stack->size - 16; ++i) {
        const auto next = proc.mem.read_atomic(fp, 8);
        const auto ret = proc.mem.read_atomic(fp + 8, 8);
        if (!next || !ret || !*ret) break;
        frames += "  #" + std::to_string(i) + " " + proc.describe(*ret & 0x7fffffffffull) + "\n";
        if (*next <= fp) break;
        fp = *next;
    }
    return {text, std::move(frames)};
}

}  // namespace ipa
