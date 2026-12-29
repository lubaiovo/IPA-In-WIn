#include "mig_call.h"
#include "cpu.h"
#include "guest_process.h"
#include "kernel.h"
#include "iosurface.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Statistics of a task and of its threads: task_info, task_threads, thread_info.
// xnu-10002.81.5 osfmk/kern/task.c, kern/thread.c, mach/task_info.h and
// mach/thread_info.h. CPU times come from the host threads.
namespace ipa {
namespace {
constexpr int32_t kTimeshare = 1, kRoundRobin = 2; // mach/policy.h

uint64_t ticks(FILETIME t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; }
uint64_t mach_time(uint64_t t) { return t / 5 * 12 + t % 5 * 12 / 5; } // 100 ns to 24 MHz
void push_time(MigCall& m, uint64_t t) { // time_value_t
    m.push<int32_t>(int32_t(t / 10000000));
    m.push<int32_t>(int32_t(t % 10000000 / 10));
}
// The rate of the time stamp counter is measured from here.
const struct Start { uint64_t stamp = __rdtsc(), ticks = Cpu::counter_ticks(); } first_reading;
} // namespace

void GuestThread::attach_host() {
    std::lock_guard lock(usage_mutex_);
    if (host_handle_) return;
    host_handle_ = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
    FILETIME creation, exit, kernel, user;
    if (!host_handle_) return;
    if (!GetThreadTimes(host_handle_, &creation, &exit, &kernel, &user)) {
        CloseHandle(host_handle_);
        host_handle_ = nullptr;
        return;
    }
    started_ = {ticks(user), ticks(kernel)};
    sampled_at_ = GetTickCount64();
    ULONG64 cycles = 0;
    if (QueryThreadCycleTime(host_handle_, &cycles)) started_cycles_ = cycles;
}
void GuestThread::detach_host() {
    std::lock_guard lock(usage_mutex_);
    if (host_handle_) CloseHandle(host_handle_);
    host_handle_ = nullptr;
}

std::optional<GuestThread::Usage> GuestThread::usage(bool require_running) {
    std::lock_guard lock(usage_mutex_);
    Usage result;
    if (!host_handle_ && require_running) return std::nullopt;
    if (!host_handle_) return result; // not started
    FILETIME creation, exit, kernel, user;
    if (!GetThreadTimes(host_handle_, &creation, &exit, &kernel, &user)) return {};
    result.user = ticks(user) - started_[0];
    result.system = ticks(kernel) - started_[1];
    // The scheduler of XNU ages the load 8 times a second. Here it is the mean
    // since the previous query, over at least one such interval.
    const uint64_t now = GetTickCount64(), total = result.user + result.system;
    if (now - sampled_at_ >= 125) {
        load_ = int(std::min<uint64_t>(1000, (total - sampled_) / (10 * (now - sampled_at_)))); // TH_USAGE_SCALE
        sampled_ = total;
        sampled_at_ = now;
    }
    result.load = load_;
    return result;
}

// GetThreadTimes stays at zero until a tick of the scheduler finds the thread running. To clock_gettime of Libc (21D61
// 0x18fdf20f4) a CPU time of zero is an error, on which WTF::CPUTime::forCurrentThread ends the App: a watchdog that
// JavaScriptCore sets on a new thread did that. The time stamp counter is what XNU's precise accounting is too.
uint64_t GuestThread::runtime() {
    static std::atomic<uint64_t> cycles_per_second = 0;
    uint64_t rate = cycles_per_second.load();
    if (!rate) {
        // One rate for good, so that no reading is behind the one before it.
        uint64_t ticks = Cpu::counter_ticks() - first_reading.ticks;
        while (ticks < 24000 * 5) ticks = Cpu::counter_ticks() - first_reading.ticks; // 5 ms, long over when a task runs
        const uint64_t measured = uint64_t(double(__rdtsc() - first_reading.stamp) / double(ticks) * 24e6);
        rate = cycles_per_second.compare_exchange_strong(rate, measured) ? measured : cycles_per_second.load();
    }
    ULONG64 cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    const uint64_t used = cycles > started_cycles_ ? cycles - started_cycles_ : 0;
    return std::max<uint64_t>(1, used / rate * 24000000 + uint64_t(double(used % rate) / double(rate) * 24e6));
}

// xnu-10002.81.5 osfmk/kern/thread.c thread_set_cpulimit(THREAD_CPULIMIT_BLOCK).
// GetThreadTimes advances by 15.6 ms, half of the interval that UIKit asks for
// (90% of 30 ms, UIKitCore 0x18b1cbca8). The cycles that Windows counts for a
// thread are those of the time stamp counter, whose rate the clock gives.
void GuestThread::limit_cpu(uint8_t percentage, uint64_t interval_ns) {
    ULONG64 cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    const uint64_t now = Cpu::counter_ticks();
    const auto to_ticks = [](uint64_t ns) { return ns / 125 * 3 + ns % 125 * 3 / 125; };
    cpu_limit = {to_ticks(interval_ns), to_ticks(interval_ns / 100 * percentage), now, now, 0, __rdtsc(), cycles};
    cpu_limited.store(true);
}

// osfmk/kern/ledger.c ledger_check_new_balance, ledger_refill and
// ledger_perform_blocking. XNU credits the time at every interrupt and blocks
// the thread on its return to user mode; here that is the end of a kernel call.
void GuestThread::block_over_cpu_limit() {
    auto& l = cpu_limit;
    const uint64_t now = Cpu::counter_ticks(), stamp = __rdtsc();
    ULONG64 cycles = 0;
    if (stamp <= l.began_stamp || !QueryThreadCycleTime(GetCurrentThread(), &cycles)) return;
    const uint64_t credit = uint64_t(double(cycles - l.began_cycles) * double(now - l.began) / double(stamp - l.began_stamp));
    if (now - l.last_refill > l.period) {
        const uint64_t periods = (now - l.last_refill) / l.period, balance = credit - std::min(credit, l.refilled);
        const uint64_t due = std::min(periods * l.limit, balance);
        l.refilled += due;
        l.last_refill = due == balance ? now : l.last_refill + periods * l.period;
    }
    if (credit <= l.refilled + l.limit) return;
    while (!proc.exiting.load(std::memory_order_relaxed) && !safe_abort_pending()) { // an interval may be hours long
        const int64_t left = int64_t(l.last_refill + l.period - Cpu::counter_ticks());
        if (left <= 0) break;
        std::this_thread::sleep_for(std::chrono::microseconds(std::min<int64_t>(left / 24 + 1, 10000)));
    }
}

// xnu-10002.81.5 osfmk/kern/work_interval.c thread_set_work_interval for an
// explicit join. No workload configuration is loaded (work_interval_ctl
// SET_WORKLOAD_ID), so work_interval_set_policy / clear_policy and
// thread_rt_evaluate change nothing. recount.c adds a thread's CPU time to
// the tracks of its telemetry interval as it runs; here the thread's usage
// is read at the join and at the leave instead.
int GuestThread::set_work_interval(std::shared_ptr<WorkInterval> interval) {
    constexpr uint32_t kTypeMask = 0xf0000000u, kCoreAudio = 0x10000000u, kTelemetry = 0x100;
    constexpr uint32_t kRtAllowed = 1u << 1, kAlreadyJoined = 1u << 31;
    if (interval) {
        // A group whose creation waits for the workload id cannot be joined yet.
        if (!interval->has_group) return 4; // KERN_INVALID_ARGUMENT
        uint32_t type = interval->create_flags & kTypeMask;
        // No kern_work_interval_set_workload_id can happen after this point.
        uint32_t wlid = 0;
        interval->wlid_flags.compare_exchange_strong(wlid, kAlreadyJoined);
        if (wlid & kRtAllowed) type = 0;
        if (type == kCoreAudio && !time_constraint) return 4; // not TH_MODE_REALTIME
    }
    const bool leaving = work_interval && (work_interval->create_flags & kTelemetry);
    const bool joining = interval && (interval->create_flags & kTelemetry);
    const auto now = leaving || joining ? usage() : std::optional<Usage>(Usage{});
    if (auto old = std::move(work_interval); leaving) {
        std::lock_guard lock(old->usage_mutex);
        const auto mine = std::find_if(old->members.begin(), old->members.end(),
                                       [&](const WorkInterval::Member& m) { return m.thread == this; });
        if (mine != old->members.end()) {
            if (now) old->user += now->user - mine->user, old->system += now->system - mine->system;
            old->members.erase(mine);
        }
    }
    if (interval) {
        uint32_t group = 0;
        interval->group_flags.compare_exchange_strong(group, 1 /* WORK_INTERVAL_GROUP_FLAGS_THREAD_JOINED */);
        if (joining) {
            std::lock_guard lock(interval->usage_mutex);
            interval->members.push_back({this, now ? now->user : 0, now ? now->system : 0});
        }
    }
    work_interval = std::move(interval);
    return 0;
}

bool WorkInterval::usage(uint64_t& user_mach, uint64_t& system_mach) {
    std::lock_guard lock(usage_mutex);
    uint64_t user_total = user, system_total = system;
    for (const auto& member : members) {
        const auto now = member.thread->usage();
        if (!now) return false;
        user_total += now->user - member.user;
        system_total += now->system - member.system;
    }
    user_mach = mach_time(user_total), system_mach = mach_time(system_total);
    return true;
}

int GuestThread::run_state(int& suspended) {
    std::lock_guard lock(cpus_mutex_);
    suspended = int(user_stop_count_);
    if (finished) return 5;                       // TH_STATE_HALTED
    if (user_stop_count_) return 2;               // TH_STATE_STOPPED
    return in_kernel && current != this ? 3 : 1;  // TH_STATE_WAITING, TH_STATE_RUNNING
}

bool Kernel::task_statistics(const std::shared_ptr<Port>& port, MigCall& m) {
    const auto flavor = get<int32_t>(m.req, 32);
    if (flavor == 26) { // TASK_POWER_INFO_V2
        // task.c accepts TASK_POWER_INFO_V2_COUNT_OLD (22 natural_t) and leaves
        // the count as passed: the MIG reply holds min(count, 89 + 1) words.
        // task_power_info_locked: CPU times as TASK_POWER_INFO; ml_gpu_stat is
        // 0 on arm; per-perflevel time, energy and pset switches are not kept
        // by this scheduler (as rusage ri_*_ptime and ri_energy_nj).
        if (m.req.size() != 40 || (get<uint32_t>(m.req, 0) & 0x80000000u)) return m.begin(MIG_BAD_ARGUMENTS), true;
        const auto it = domain_->live_tasks.find(uint32_t(port->object));
        const uint32_t count = get<uint32_t>(m.req, 36);
        if (count < 22 || it == domain_->live_tasks.end()) return m.begin(KERN_INVALID_ARGUMENT), true;
        Process& task = *it->second;
        const auto ended = task.cpu_clock.terminated_times();
        const auto live = task.cpu_clock.live_times();
        if (!ended || !live) return m.begin(KERN_FAILURE), true;
        std::array<uint64_t, 45> info{}; // 90 natural_t; task_power_info_v2 is the first 26
        info[0] = mach_time(ended->user + live->user);
        info[1] = mach_time(ended->system + live->system);
        const uint32_t words = std::min<uint32_t>(count, 90);
        m.begin(KERN_SUCCESS);
        m.push(words);
        const auto* bytes = reinterpret_cast<const uint8_t*>(info.data());
        for (size_t i = 0; i < size_t(words) * 4; ++i) m.push(bytes[i]);
        return true;
    }
    constexpr struct { int32_t flavor; uint32_t words; } sizes[] = {
        {1, 8}, {3, 4}, {4, 8}, {5, 8}, {18, 10}, {19, 16}, {20, 12}, {21, 12}, {28, 1}};
    const auto* size = std::find_if(std::begin(sizes), std::end(sizes), [&](auto& s) { return s.flavor == flavor; });
    if (size == std::end(sizes)) return false;
    if (m.req.size() != 40 || (get<uint32_t>(m.req, 0) & 0x80000000u)) return m.begin(MIG_BAD_ARGUMENTS), true;
    const auto it = domain_->live_tasks.find(uint32_t(port->object));
    if (get<uint32_t>(m.req, 36) < size->words || it == domain_->live_tasks.end()) return m.begin(KERN_INVALID_ARGUMENT), true;
    Process& task = *it->second;
    const auto reply = [&] { m.begin(KERN_SUCCESS); m.push(size->words); };
    if (flavor == 28) { // TASK_FLAGS_INFO: TF_64B_ADDR and TF_64B_DATA
        reply();
        return m.push<uint32_t>(3), true;
    }
    if (flavor == 19) { // TASK_EXTMOD_INFO. There is no task_for_pid, and no task changes another one.
        reply();
        for (auto byte : task.executable_uuid) m.push(byte);
        for (int i = 0; i < 6; ++i) m.push<int64_t>(0);
        return true;
    }
    const auto ended = task.cpu_clock.terminated_times();
    if (!ended) return m.begin(KERN_FAILURE), true;
    if (flavor == 1 || flavor == 3 || flavor == 21) { // TASK_ABSOLUTETIME_INFO, TASK_THREAD_TIMES_INFO, TASK_POWER_INFO
        const auto live = task.cpu_clock.live_times();
        if (!live) return m.begin(KERN_FAILURE), true;
        reply();
        if (flavor == 3) return push_time(m, live->user), push_time(m, live->system), true;
        m.push(mach_time(ended->user + live->user));
        m.push(mach_time(ended->system + live->system));
        if (flavor == 1) return m.push(mach_time(live->user)), m.push(mach_time(live->system)), true;
        for (int i = 0; i < 4; ++i) m.push<uint64_t>(0); // the guest has no idle CPUs that a thread could wake
        return true;
    }
    uint64_t virtual_size = 0;
    uint64_t resident = 0;
    if (!task.mem.resident_size(virtual_size, resident)) return m.begin(KERN_FAILURE), true;
    const auto times = [&] { push_time(m, ended->user); push_time(m, ended->system); };
    reply();
    if (flavor == 20) { // MACH_TASK_BASIC_INFO
        task.peak_resident = std::max(task.peak_resident, resident); // seen by these queries
        m.push(virtual_size);
        m.push(resident);
        m.push(task.peak_resident);
        times();
        m.push(kTimeshare);
        m.push<int32_t>(0); // no task-level suspension in this kernel
        return true;
    }
    m.push<int32_t>(0);
    if (flavor == 18) { // TASK_BASIC_INFO_64_2
        m.push(virtual_size);
        m.push(resident);
    } else { // TASK_BASIC_INFO_32, also for the number of TASK_BASIC_INFO_64
        m.push(uint32_t(virtual_size));
        m.push(uint32_t(std::min<uint64_t>(resident, UINT32_MAX)));
    }
    times();
    m.push(kTimeshare);
    return true;
}

void Kernel::task_threads(Cpu& cpu, MigCall& m, MachMessage& answer) {
    if (m.req.size() != 24 || (get<uint32_t>(m.req, 0) & 0x80000000u)) return m.begin(MIG_BAD_ARGUMENTS);
    auto threads = cpu.proc.threads();
    std::erase_if(threads, [](const auto& t) { return t->finished.load() || t->control_retired; });
    {
        // task->threads is in the order of creation: the main thread is the first one.
        std::lock_guard lock(bsd_mutex);
        for (const auto& t : threads)
            if (!t->thread_id) t->thread_id = next_thread_id++;
    }
    std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) {
        return a->exec_main_thread != b->exec_main_thread ? a->exec_main_thread : a->thread_id < b->thread_id;
    });
    MachMessage::Ool names{28, std::vector<uint8_t>(threads.size() * 4)};
    for (size_t i = 0; i < threads.size(); ++i) {
        const uint32_t name = thread_port_for(threads[i]);
        std::memcpy(&names.data[i * 4], &name, 4);
    }
    m.begin_complex(1);
    m.push<uint64_t>(0);         // address, set on receive
    m.push<uint32_t>(0x02110100); // OOL_PORTS, MOVE_SEND, VIRTUAL_COPY
    m.push(uint32_t(threads.size()));
    m.ndr();
    m.push(uint32_t(threads.size()));
    answer.ool.push_back(std::move(names));
}

// proc_pidinfo flavors 5, 6, 15 and 28: bsd/kern/proc_info.c, osfmk/kern/bsd_kern.c
// fill_taskthreadinfo and fill_taskthreadlist. A handle is the pthread_t of the thread.
bool Kernel::thread_information(Cpu& cpu, uint32_t flavor) {
    const auto fail = [&](int error) { cpu.set_x(0, uint64_t(error)); cpu.set_pstate(cpu.pstate() | 1u << 29); return true; };
    const auto done = [&](uint64_t value) { cpu.set_x(0, value); cpu.set_pstate(cpu.pstate() & ~(1u << 29)); return true; };
    const uint32_t capacity = uint32_t(cpu.x(5));
    const bool list = flavor == 6 || flavor == 28, by_id = flavor >= 15;
    if (capacity < (list ? 8u : 112u)) return fail(12);
    if (int32_t(cpu.x(1)) != int32_t(cpu.proc.pid)) return fail(3);
    auto threads = cpu.proc.threads();
    std::erase_if(threads, [](const auto& t) { return t->finished.load(); });
    {
        std::lock_guard lock(bsd_mutex);
        for (const auto& t : threads)
            if (!t->thread_id) t->thread_id = next_thread_id++;
    }
    const auto key = [&](const auto& t) { return by_id ? t->thread_id : t->tpidrro_el0; };
    if (list) {
        std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) {
            return a->exec_main_thread != b->exec_main_thread ? a->exec_main_thread : a->thread_id < b->thread_id;
        });
        std::vector<uint64_t> out;
        for (const auto& t : threads)
            if (out.size() < capacity / 8) out.push_back(key(t));
        if (!cpu.proc.mem.write(cpu.x(4), out.data(), out.size() * 8)) return fail(14);
        return done(out.size() * 8);
    }
    const auto found = std::find_if(threads.begin(), threads.end(), [&](const auto& t) { return key(t) == cpu.x(3); });
    const auto used = found == threads.end() ? std::nullopt : (*found)->usage();
    if (!used) return fail(3);
    const auto& thread = **found;
    int suspended = 0;
    const int priority = int((*found)->effective_priority());
    struct {
        uint64_t user, system;
        int32_t usage, policy, state, flags, sleep, current, priority, maximum;
        char name[64];
    } info{used->user * 100, used->system * 100, used->load, thread.timeshare ? kTimeshare : kRoundRobin,
           (*found)->run_state(suspended), 0, 0, priority, priority, 63, {}};
    static_assert(sizeof info == 112);
    std::copy_n(thread.bsd_name.begin(), std::min(thread.bsd_name.size(), sizeof info.name), info.name);
    if (!cpu.proc.mem.write(cpu.x(4), &info, sizeof info)) return fail(14);
    return done(sizeof info);
}

namespace {
// xnu-10002.81.5 osfmk/kern/{ledger.h,task.c}, release task template.
// CONFIG_FREEZE, CONFIG_SCHED_SFI, CONFIG_PHYS_WRITE_ACCT and CONFIG_MEMORYSTATUS.
// sfi.c registers by class ID (mach/sfi_class.h), sharing the first occurrence
// of each ledger name. The wire index is the template ordinal, not the entry ID.
struct LedgerName { char key[32], group[32], units[32]; };
constexpr LedgerName task_template[] = {
    {"cpu_time", "sched", "ns"},
    {"tkm_private", "physmem", "bytes"},
    {"tkm_shared", "physmem", "bytes"},
    {"phys_mem", "physmem", "bytes"},
    {"wired_mem", "physmem", "bytes"},
    {"internal", "physmem", "bytes"},
    {"iokit_mapped", "mappings", "bytes"},
    {"alternate_accounting", "physmem", "bytes"},
    {"alternate_accounting_compressed", "physmem", "bytes"},
    {"page_table", "physmem", "bytes"},
    {"phys_footprint", "physmem", "bytes"},
    {"internal_compressed", "physmem", "bytes"},
    {"reusable", "physmem", "bytes"},
    {"external", "physmem", "bytes"},
    {"purgeable_volatile", "physmem", "bytes"},
    {"purgeable_nonvolatile", "physmem", "bytes"},
    {"purgeable_volatile_compress", "physmem", "bytes"},
    {"purgeable_nonvolatile_compress", "physmem", "bytes"},
    {"tagged_nofootprint", "physmem", "bytes"},
    {"tagged_footprint", "physmem", "bytes"},
    {"tagged_nofootprint_compressed", "physmem", "bytes"},
    {"tagged_footprint_compressed", "physmem", "bytes"},
    {"network_volatile", "physmem", "bytes"},
    {"network_nonvolatile", "physmem", "bytes"},
    {"network_volatile_compressed", "physmem", "bytes"},
    {"network_nonvolatile_compressed", "physmem", "bytes"},
    {"media_nofootprint", "physmem", "bytes"},
    {"media_footprint", "physmem", "bytes"},
    {"media_nofootprint_compressed", "physmem", "bytes"},
    {"media_footprint_compressed", "physmem", "bytes"},
    {"graphics_nofootprint", "physmem", "bytes"},
    {"graphics_footprint", "physmem", "bytes"},
    {"graphics_nofootprint_compressed", "physmem", "bytes"},
    {"graphics_footprint_compressed", "physmem", "bytes"},
    {"neural_nofootprint", "physmem", "bytes"},
    {"neural_footprint", "physmem", "bytes"},
    {"neural_nofootprint_compressed", "physmem", "bytes"},
    {"neural_footprint_compressed", "physmem", "bytes"},
    {"frozen_to_swap", "physmem", "bytes"},
    {"platform_idle_wakeups", "power", "count"},
    {"interrupt_wakeups", "power", "count"},
    {"SFI_CLASS_DARWIN_BG", "sfi", "MATUs"},
    {"SFI_CLASS_APP_NAP", "sfi", "MATUs"},
    {"SFI_CLASS_MANAGED", "sfi", "MATUs"},
    {"SFI_CLASS_DEFAULT", "sfi", "MATUs"},
    {"SFI_CLASS_OPTED_OUT", "sfi", "MATUs"},
    {"SFI_CLASS_UTILITY", "sfi", "MATUs"},
    {"SFI_CLASS_LEGACY", "sfi", "MATUs"},
    {"SFI_CLASS_USER_INITIATED", "sfi", "MATUs"},
    {"SFI_CLASS_USER_INTERACTIVE", "sfi", "MATUs"},
    {"SFI_CLASS_MAINTENANCE", "sfi", "MATUs"},
    {"cpu_time_billed_to_me", "sched", "ns"},
    {"cpu_time_billed_to_others", "sched", "ns"},
    {"physical_writes", "res", "bytes"},
    {"logical_writes", "res", "bytes"},
    {"logical_writes_to_external", "res", "bytes"},
    {"fs_metadata_writes", "res", "bytes"},
    {"energy_billed_to_me", "power", "nj"},
    {"energy_billed_to_others", "power", "nj"},
    {"memorystatus_dirty_time", "physmem", "ns"},
    {"swapins", "physmem", "bytes"},
};
constexpr int32_t ledger_count = int32_t(std::size(task_template));
struct LedgerInfo { char name[32]; int64_t id, count; };
struct LedgerEntry {
    int64_t balance = 0, credit = 0, debit = 0;
    uint64_t limit = INT64_MAX, period = 0, since = 0; // mach/mach_types.h LEDGER_LIMIT_INFINITY
};
static_assert(sizeof(LedgerName) == 96 && sizeof(LedgerInfo) == 48 && sizeof(LedgerEntry) == 48);
uint64_t ledger_ns(uint64_t ticks) { return ticks / 3 * 125 + ticks % 3 * 125 / 3; } // 24 MHz
} // namespace

// bsd/kern/sys_generic.c ledger and osfmk/kern/ledger.c ledger_*_info.
// 21D61 sysent[373] 0xfffffff02829a798..870 rejects LEDGER_LIMIT (no
// LEDGER_DEBUG) and all higher commands. This kernel has no entry-info V2.
int Kernel::task_ledger(Cpu& c) {
    constexpr int info = 0, entries = 1, names = 2;
    const int32_t op = int32_t(c.x(0));
    if (op < info || op > names) return 22; // EINVAL before copyin
    auto& mem = c.proc.mem;
    const uint64_t out = c.x(op == names ? 1 : 2), len = c.x(op == names ? 2 : 3);
    int32_t count = 0;
    if (op != info) {
        if (!mem.read(len, &count, sizeof count)) return 14; // EFAULT
        if (count < 0) return 22;
        count = std::min(count, ledger_count);
    }
    if (op == names) {
        if (count && !mem.write(out, task_template, count * sizeof(LedgerName))) return 14;
        return mem.store<int32_t>(len, count) ? 0 : 14;
    }

    LedgerInfo header{"Per-task ledger", 0, ledger_count};
    std::array<LedgerEntry, ledger_count> values{};
    {
        // live_tasks pins the target under the domain lock, as in pid_rusage.
        // No target pointers survive the unlock or the subsequent copyouts.
        std::lock_guard lock(mutex_);
        auto it = domain_->live_tasks.find(uint32_t(c.x(1)));
        if (it == domain_->live_tasks.end() || it->second->exiting) return 3; // ESRCH
        auto& task = *it->second;
        // security/mac_process.c mac_proc_check_ledger, 21D61 Sandbox
        // process-info-ledger. Restrict cross-task reads to trusted images
        // with the process-info exception. An ad hoc entitlement is insufficient.
        if (&task != &c.proc && !((c.proc.static_trust == true || c.proc.cryptex_trust == true) &&
                c.proc.executable_signature && !c.proc.invalid_code_pages &&
                signed_boolean_entitlement(*c.proc.executable_signature, "com.apple.security.exception.process-info") == true))
            return 1; // EPERM
        header.id = int64_t(task.unique_id); // one ledger per task in this domain
        if (op == entries && count) {
            const auto now = Cpu::counter_ticks();
            const auto cpu_us = task.cpu_clock.microseconds();
            const auto usage = task.mem.task_usage();
            SurfaceLedger surfaces;
            GuestMemory::VmPageCounts pages;
            if (!cpu_us || !surface_ledger(*domain_, task.pid, surfaces) ||
                !task.mem.count_purgeable_pages(pages) || !task.mem.count_vm_pages(pages, true, &task == &c.proc))
                return 5; // host accounting failure (EIO), as for pid_rusage
            // Same balances as TASK_VM_INFO. The VM here keeps current
            // charges, not cumulative allocations and frees. No refill timers.
            // Despite the template's "ns", sched_prim.c:3513 and priority.c:128
            // credit mach absolute ticks. ledger_fill_entry_info converts only
            // the two refill timestamps to nanoseconds.
            values[0].credit = int64_t(mach_time(*cpu_us * 10));
            values[3].credit = int64_t(usage.internal + usage.external);
            values[4].credit = int64_t(pages.wired * GuestMemory::kPage);
            values[5].credit = int64_t(usage.internal);
            values[10].credit = int64_t(surfaces.task_footprint(usage.internal));
            values[13].credit = int64_t(usage.external);
            values[14].credit = int64_t(pages.ledger_volatile) + surfaces.other[0];
            values[15].credit = int64_t(pages.ledger_nonvolatile) + surfaces.nonvolatile[0];
            for (size_t tag = 1; tag <= 5; ++tag) {
                const size_t index = 18 + (tag - 1) * 4;
                values[index].credit = pages.tagged_nofootprint[tag] + surfaces.other[tag];
                values[index + 1].credit = pages.tagged_footprint[tag] + surfaces.nonvolatile[tag];
            }
            const auto& state = task.kernel;
            // kern_memorystatus.c proc_jetsam_state_is_active_locked and
            // task.c task_ledger_settle_dirty_time. Include the open interval
            // once, without moving its start on every read.
            const bool active = state.activity_control & 1 ? state.activity_dirty :
                !state.memory_limits || state.memory_limits->priority >= 100;
            values[10].limit = uint64_t(state.memory_limit(active)) << 20;
            values[59].credit = int64_t(ledger_ns(state.dirty_ticks +
                (state.activity_dirty ? now - state.dirty_start : 0)));
            for (auto& e : values) {
                e.balance = e.credit - e.debit;
                e.since = ledger_ns(now);
            }
        }
    }
    if (op == info) return mem.write(out, &header, sizeof header) ? 0 : 14;
    if (count && !mem.write(out, values.data(), count * sizeof(LedgerEntry))) return 14;
    return mem.store<int32_t>(len, count) ? 0 : 14;
}

// proc_info PROC_INFO_CALL_PIDRUSAGE (9): xnu-10002.81.5 bsd/kern/proc_info.c
// proc_pid_rusage, bsd/kern/kern_resource.c proc_get_rusage/gather_rusage_info,
// osfmk/kern/bsd_kern.c fill_task_rusage. Every task here runs as mobile, so
// CHECK_SAME_USER passes. Flavors RUSAGE_INFO_V0..V6 copy out a prefix of
// rusage_info_v6 (bsd/sys/resource.h). No buffer size is passed or checked.
void Kernel::pid_rusage(Cpu& cpu) {
    const auto fail = [&](int error) { cpu.set_x(0, uint64_t(error)); cpu.set_pstate(cpu.pstate() | 1u << 29); };
    constexpr size_t sizes[] = {96, 144, 160, 232, 296, 304, 464}; // sizeof rusage_info_v0..v6
    const auto flavor = int32_t(cpu.x(2));
    std::lock_guard lock(mutex_);
    const auto it = domain_->live_tasks.find(uint32_t(cpu.x(1)));
    if (it == domain_->live_tasks.end()) return fail(3); // ESRCH: no zombie rusage is kept
    if (flavor < 0 || flavor > 6) return fail(22);      // EINVAL
    Process& task = *it->second;
    const auto ended = task.cpu_clock.terminated_times();
    const auto live = task.cpu_clock.live_times();
    const auto usage = task.mem.task_usage();
    SurfaceLedger surfaces;
    if (!ended || !live || !surface_ledger(*domain_, task.pid, surfaces)) return fail(5); // EIO
    const auto [internal, external, regions, virtual_size] = usage;
    // The same phys_footprint and phys_mem ledgers as TASK_VM_INFO.
    const uint64_t footprint = surfaces.task_footprint(internal);
    task.observe_footprint(footprint);
    std::array<uint64_t, 58> ri{}; // 16-byte UUID then 56 uint64_t fields
    std::memcpy(ri.data(), task.executable_uuid.data(), 16);
    auto set = [&](size_t field, uint64_t value) { ri[2 + field] = value; };
    // fill_task_rusage: task_power_info totals in mach absolute time. The guest
    // has no idle CPUs that a thread could wake and no pager (wakeups, pageins 0).
    set(0, mach_time(ended->user + live->user));
    set(1, mach_time(ended->system + live->system));
    set(5, 0);                    // ri_wired_size: get_task_wired_mem, no wired guest pages
    set(6, internal + external);  // ri_resident_size: phys_mem ledger
    set(7, footprint);            // ri_phys_footprint
    set(8, task.start_abstime);   // ri_proc_start_abstime = pstats ps_start
    // V1: rusage of reaped children (none are waited for in this domain).
    // V2: task_io_stats are not collected here (fill_task_io_rusage leaves 0).
    // V3: per-QoS and bank-billed times are not kept by this scheduler.
    // kern_resource.c gather_rusage_info, RUSAGE_INFO_V4. Logical writes
    // (field 27) stay 0 with the I/O statistics. Reading does not reset.
    if (flavor >= 4) {
        set(28, task.peak_footprint);
        set(33, task.interval_footprint);
    }
    // V5 ri_flags: RU_PROC_RUNS_RESLIDE needs a reslid shared region; this one is not.
    std::vector<uint8_t> out(sizes[flavor]);
    std::memcpy(out.data(), ri.data(), out.size());
    if (!cpu.proc.mem.write(cpu.x(4), out.data(), out.size())) return fail(14);
    cpu.set_x(0, 0);
    cpu.set_pstate(cpu.pstate() & ~(1u << 29));
}

void Kernel::thread_statistics(const std::shared_ptr<Port>& port, MigCall& m) {
    if (m.req.size() != 40 || (get<uint32_t>(m.req, 0) & 0x80000000u)) return m.begin(MIG_BAD_ARGUMENTS);
    const auto flavor = get<int32_t>(m.req, 32);
    const auto capacity = get<uint32_t>(m.req, 36);
    const auto thread = port->thread_object.lock();
    if (!thread || thread->finished) return m.begin(KERN_INVALID_ARGUMENT);
    const auto start = [&](uint32_t words) {
        m.begin(capacity < words ? KERN_INVALID_ARGUMENT : KERN_SUCCESS);
        if (capacity >= words) m.push(words);
        return capacity >= words;
    };
    if (flavor == 4) { // THREAD_IDENTIFIER_INFO
        if (!start(6)) return;
        {
            std::lock_guard lock(bsd_mutex);
            if (!thread->thread_id) thread->thread_id = next_thread_id++;
        }
        m.push(thread->thread_id);
        m.push(thread->tpidrro_el0);
        m.push(thread->tpidrro_el0 ? thread->tpidrro_el0 + pthread_reg.dispatch_queue_offset : 0);
        return;
    }
    const int priority = int(thread->effective_priority());
    if (flavor == 10 || flavor == 11 || flavor == 12) { // THREAD_SCHED_{TIMESHARE,RR,FIFO}_INFO
        if (flavor == 12 || (flavor == 10) != thread->timeshare) {
            if (capacity < (flavor == 12 ? 4u : 5u)) return m.begin(KERN_INVALID_ARGUMENT);
            return m.begin(28); // KERN_INVALID_POLICY
        }
        if (!start(5)) return;
        m.push<int32_t>(63); // MAXPRI_USER
        m.push(priority);
        m.push(flavor == 10 ? priority : 10); // current priority, or the quantum in milliseconds
        m.push<int32_t>(0); // not depressed
        m.push<int32_t>(-1);
        return;
    }
    if (flavor != 3 && flavor != 5) return m.begin(flavor == 6 ? 46 : KERN_INVALID_ARGUMENT); // KERN_NOT_SUPPORTED
    if (!start(flavor == 3 ? 10 : 28)) return;
    const auto used = thread->usage();
    if (!used) return m.begin(KERN_FAILURE);
    int suspended = 0;
    const int state = thread->run_state(suspended);
    if (flavor == 3) { // THREAD_BASIC_INFO
        push_time(m, used->user);
        push_time(m, used->system);
    } else {           // THREAD_EXTENDED_INFO
        m.push(used->user / 10 * 1000);
        m.push(used->system / 10 * 1000);
    }
    m.push(used->load);
    m.push(thread->timeshare ? kTimeshare : kRoundRobin);
    m.push(state);
    m.push<int32_t>(0); // flags
    if (flavor == 3) m.push(suspended);
    m.push<int32_t>(0); // sleep_time
    if (flavor == 3) return;
    m.push(priority);
    m.push(priority);
    m.push<int32_t>(63);
    for (char c : thread->bsd_name) m.push(c);
}

// osfmk/kern/ipc_tt.c mach_ports_register and mach_ports_lookup.
void Kernel::registered_ports(Cpu& cpu, int32_t id, MigCall& m, MachMessage& answer) {
    const bool complex = (get<uint32_t>(m.req, 0) & 0x80000000u) != 0;
    if (id == 3404) {
        if (complex || m.req.size() != 24) return m.begin(MIG_BAD_ARGUMENTS);
        MachMessage::Ool names{28, std::vector<uint8_t>(registered_.size() * 4)};
        for (size_t i = 0; i < registered_.size(); ++i) {
            const uint32_t name = registered_[i] ? copyout_send_right(registered_[i], 17) : 0;
            std::memcpy(&names.data[i * 4], &name, 4);
        }
        m.begin_complex(1);
        m.push<uint64_t>(0);
        m.push<uint32_t>(0x02110100);
        m.push(uint32_t(registered_.size()));
        m.ndr();
        m.push(uint32_t(registered_.size()));
        answer.ool.push_back(std::move(names));
        return;
    }
    // The descriptor: address, deallocate, copy, disposition, type, count.
    if (!complex || m.req.size() != 56 || get<uint32_t>(m.req, 24) != 1 || m.req[39] != 2) return m.begin(MIG_BAD_ARGUMENTS);
    const uint32_t count = get<uint32_t>(m.req, 40);
    if (count != get<uint32_t>(m.req, 52)) return m.begin(MIG_BAD_ARGUMENTS);
    if (count > registered_.size()) return m.begin(KERN_INVALID_ARGUMENT);
    std::array<uint32_t, 3> names{};
    if (count && !cpu.proc.mem.read(get<uint64_t>(m.req, 28), names.data(), count * 4)) return m.begin(1);
    std::array<std::shared_ptr<Port>, 3> ports;
    for (uint32_t i = 0; i < count; ++i) {
        if (!names[i] || names[i] == UINT32_MAX) continue;
        const auto* e = entry(names[i]);
        if (!e || !e->send_refs || !e->port) return m.begin(20); // KERN_INVALID_CAPABILITY
        ports[i] = e->port;
    }
    // The array came in as send rights of this message (kernel.cpp, copyin): the registration keeps them, the
    // names lose the reference they got for it.
    for (uint32_t i = 0; i < count; ++i) {
        if (!ports[i]) continue;
        if (ports[i]->active && ports[i]->counts_send_rights()) ++ports[i]->send_rights;
        port_deallocate(task_port_, names[i]);
    }
    for (const auto& old : std::exchange(registered_, std::move(ports)))
        if (old && old->active && old->counts_send_rights()) release_send(*old);
    m.begin(KERN_SUCCESS);
}

void Kernel::release_thread_exception_ports(GuestThread& thread) {
    // ipc_tt.c ipc_thread_terminate: the exception actions belong to the
    // thread, not its send-right names or the lifetime of a host observer.
    std::lock_guard lock(mutex_);
    retire_thread_port(thread);
    if (!thread.exception_actions) return;
    for (auto& action : *thread.exception_actions)
        if (const auto port = std::exchange(action.port, nullptr)) release_send(*port);
    thread.exception_actions.reset();
}

// osfmk/kern/ipc_tt.c {task,thread}_{get,set,swap}_exception_ports. Registration
// retains real rights for the named owner. Delivery is still an explicit
// unsupported boundary in memory_exception; registration does not deliver it.
void Kernel::exception_ports(const std::shared_ptr<Port>& target, int32_t id, MigCall& m) {
    const bool thread_call = target->kind == PortKind::Thread;
    const bool get_only = id == 3414 || id == 3614;
    const bool set_only = id == 3413 || id == 3613;
    const bool complex = (get<uint32_t>(m.req, 0) & 0x80000000u) != 0;
    if (get_only ? complex || m.req.size() != 36
                 : !complex || m.req.size() != 60 || get<uint32_t>(m.req, 24) != 1 || m.req[38] != 17 || m.req[39] != 0)
        return m.begin(MIG_BAD_ARGUMENTS);
    const uint32_t mask = get<uint32_t>(m.req, get_only ? 32 : 48);
    const uint32_t name = get_only ? 0 : get<uint32_t>(m.req, 28);
    // copy_body normalized COPY_SEND to a temporary MOVE_SEND name. XNU's
    // MIG server destroys that request right on errors too; do not leak a
    // user uref when validation rejects the requested action.
    auto consume_request = [&] {
        if (name && name != UINT32_MAX) port_deallocate(task_port_, name);
    };
    auto error = [&](int32_t code) { consume_request(); m.begin(code); };
    std::shared_ptr<GuestThread> thread;
    ExceptionActions* actions = nullptr;
    if (thread_call) {
        thread = target->thread_object.lock();
        if (!thread) return error(KERN_INVALID_ARGUMENT);
    } else {
        // A task port can cross an IPC-space boundary. Update its owner's
        // table, while input/output port names remain in the caller's space.
        auto owner = domain_->live_tasks.find(uint32_t(target->object));
        if (owner == domain_->live_tasks.end()) return error(KERN_INVALID_ARGUMENT);
        auto& kernel = owner->second->kernel;
        const auto* control = kernel.entry(kernel.task_port_);
        if (!control || control->port != target) return error(KERN_INVALID_ARGUMENT);
        actions = &kernel.exception_actions_;
    }
    ExceptionAction action = get_only ? ExceptionAction{} :
        ExceptionAction{nullptr, get<uint32_t>(m.req, 52), get<uint32_t>(m.req, 56)};
    if (mask & ~0x3ffeu) return error(KERN_INVALID_ARGUMENT); // EXC_MASK_VALID
    if (!get_only) {
        auto* right = entry(name);
        if (right && right->port && right->port->active) action.port = right->port;
        action.dead = name == UINT32_MAX || (right && right->port && !right->port->active);
        const uint32_t kind = action.behavior & 0x1fffffff; // without MACH_EXCEPTION_MASK
        constexpr uint32_t flavors = 0x3fe | 1u << 14 | 1u << 15 | 1u << 16 | 1u << 17 | 1u << 27; // thread_status.h
        if (action.port && (kind < 1 || kind > 4)) return error(KERN_INVALID_ARGUMENT);
        // thread_set alone permits an immovable receive port that explicitly
        // opted out of identity protection (MPO_PROVISIONAL_ID_PROT_OPTOUT).
        const bool opted_out = action.port && (action.port->construct_flags & 0x8000);
        if (action.port && (action.port->immovable_receive || opted_out) && !(thread_call && set_only && opted_out))
            return error(17); // KERN_INVALID_RIGHT
        if (action.flavor > 31 || (action.flavor && !(flavors >> action.flavor & 1))) return error(KERN_INVALID_ARGUMENT);
        if ((kind == 4 || (action.behavior & 0x20000000)) && !(action.behavior & 0x80000000)) return error(KERN_INVALID_ARGUMENT);
    }
    if (thread_call) {
        // ipc_tt.c checks active after the arguments; get on an untouched
        // thread returns no groups, unlike a task's initialized empty table.
        if (thread->finished) return error(KERN_FAILURE);
        if (!thread->exception_actions && !get_only) thread->exception_actions.emplace();
        if (thread->exception_actions) actions = &*thread->exception_actions;
    }
    struct Group { uint32_t mask; ExceptionAction action; };
    std::vector<Group> groups;
    std::vector<std::shared_ptr<Port>> replaced;
    for (uint32_t i = 1; actions && i < actions->size(); ++i) {
        if (!(mask >> i & 1)) continue;
        auto& current = (*actions)[i];
        const auto same = std::find_if(groups.begin(), groups.end(), [&](const Group& g) { return g.action == current; });
        if (same != groups.end()) same->mask |= 1u << i;
        else groups.push_back({1u << i, current});
        if (get_only) continue;
        auto old = std::exchange(current, action);
        if (current.port) ++current.port->send_rights;
        if (old.port) replaced.push_back(std::move(old.port));
    }
    consume_request();
    if (set_only) {
        for (const auto& old : replaced) release_send(*old);
        return m.begin(KERN_SUCCESS);
    }
    m.begin_complex(32);
    for (size_t i = 0; i < 32; ++i) {
        const auto port = i < groups.size() ? groups[i].action.port : nullptr;
        m.push(port ? copyout_send_right(port, 17) :
            (i < groups.size() && groups[i].action.dead ? UINT32_MAX : 0u));
        m.push<uint32_t>(0);
        m.push<uint32_t>(17u << 16); // MACH_MSG_TYPE_MOVE_SEND
    }
    m.ndr();
    m.push(uint32_t(groups.size()));
    for (const auto& g : groups) m.push(g.mask);
    for (const auto& g : groups) m.push(g.action.behavior);
    for (const auto& g : groups) m.push(g.action.flavor);
    for (const auto& old : replaced) release_send(*old);
}
} // namespace ipa
