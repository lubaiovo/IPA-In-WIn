#include "kernel.h"
#include "cpu.h"
#include "code_signature.h"
#include "guest_process.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <system_error>
#include <thread>

// System calls about the identity and the relations of a process. A task runs
// with one credential (Options::uid/gid: mobile for Apps, root or mobile for
// system jobs), in the process group and session of its launcher, without
// children. xnu-10002.81.5 bsd/kern/kern_prot.c, kern_resource.c, kern_time.c,
// kern_fork.c, kern_exit.c, mach_process.c.
namespace ipa {
bool Kernel::process_call(Cpu& c, int64_t number) {
    const uint32_t uid = c.proc.euid(), gid = c.proc.egid();
    const auto done = [&](uint64_t value = 0) {
        c.set_x(0, value);
        c.set_pstate(c.pstate() & ~(1u << 29));
        return true;
    };
    const auto fail = [&](int error) {
        c.set_x(0, uint64_t(error));
        c.set_pstate(c.pstate() | 1u << 29);
        return true;
    };
    const auto stop = [&](const std::string& what) { return c.fault(what + " is not implemented", c.pc() - 4, 0), true; };
    const uint32_t first = uint32_t(c.x(0)), second = uint32_t(c.x(1));
    const bool own = !first || first == c.proc.pid;
    switch (number) {
    // The sandbox of an app denies process-fork and process-exec.
    case 2: case 59: case 66: case 244: case 380: return fail(1);
    case 7: case 400: case 173: case 416: return fail(10); // ECHILD
    // kern_prot.c: setting the current ID changes nothing, and a non-root
    // caller may set no other. The superuser may, but a credential change
    // is not modelled.
    case 23: case 181: case 182: case 183: {  // setuid, setgid, setegid, seteuid
        const uint32_t current = number == 23 || number == 183 ? uid : gid;
        if (first == current) return done();
        return uid == 0 ? stop("credential change by the superuser") : fail(1);
    }
    case 126: case 127: {                     // setreuid, setregid
        const uint32_t current = number == 126 ? uid : gid;
        if ((first == current || first == UINT32_MAX) && (second == current || second == UINT32_MAX)) return done();
        return uid == 0 ? stop("credential change by the superuser") : fail(1);
    }
    case 79: { // getgroups
        // kern_prot.c getgroups: the count for a size of 0, EINVAL for a
        // smaller buffer, else cr_groups (the effective group first).
        std::vector<uint32_t> groups{gid};
        for (const auto group : c.proc.opts.groups)
            if (std::find(groups.begin(), groups.end(), group) == groups.end()) groups.push_back(group);
        if (!first) return done(groups.size());
        if (first < groups.size()) return fail(22);
        return c.proc.mem.write(c.x(1), groups.data(), groups.size() * 4) ? done(groups.size()) : fail(14);
    }
    case 80: return fail(1);        // setgroups
    case 81: return done(0);        // getpgrp
    case 151: case 310: return own ? done(0) : fail(3); // getpgid, getsid
    case 82:                        // setpgid: the first call makes a group of its own
        return own && (!second || second == c.proc.pid) ? stop("setpgid") : fail(own ? 1 : 3);
    case 52: return c.proc.mem.store<uint32_t>(c.x(0), 0) ? done() : fail(14); // sigpending: no signal is held back
    case 83: case 86: { // setitimer, getitimer
        if (first > 2) return fail(22);
        const std::array<int64_t, 4> none{};
        const uint64_t old = c.x(number == 83 ? 2 : 1);
        if (number == 83) {
            std::array<int64_t, 4> value{};
            if (c.x(1) && !c.proc.mem.read(c.x(1), value.data(), sizeof value)) return fail(14);
            if (value[2] || int32_t(value[3])) return stop("setitimer"); // SIGALRM from outside of the thread
        }
        return !old || c.proc.mem.write(old, none.data(), sizeof none) ? done() : fail(14);
    }
    case 89: return done(uint64_t(c.proc.files.descriptor_limit())); // getdtablesize
    case 96: case 100: { // setpriority, getpriority
        const uint32_t who = second;
        if (number == 100 && first == 6) {
            // PRIO_DARWIN_ROLE: kern_resource.c getpriority and proc_get_darwin_role,
            // task_policy.c proc_task_role_to_darwin_role. Nothing sets a role after
            // spawn (setpriority of this class and task_policy_set stop): the App the
            // runner presents is TASK_FOREGROUND_APPLICATION (PRIO_DARWIN_ROLE_UI_FOCAL),
            // every other task TASK_UNSPECIFIED (PRIO_DARWIN_ROLE_DEFAULT).
            if (who > 0x7fffffff) return fail(22);
            if (who && who != c.proc.pid) {
                {
                    std::lock_guard lock(mutex_);
                    if (!domain_->live_tasks.contains(who)) return fail(3);
                }
                return stop("getpriority PRIO_DARWIN_ROLE of another task (MACF proc_check_sched)");
            }
            return done(c.proc.foreground_application ? 1 : 0);
        }
        if (first > 2) return stop("getpriority class " + std::to_string(first));
        if (who && (first == 0 ? who != c.proc.pid : first == 2 ? who != uid : true)) return fail(3);
        if (number == 100) return done(uint64_t(int64_t(nice_.load())));
        const int32_t value = std::clamp(int32_t(c.x(2)), -20, 20);
        if (value < nice_ && uid != 0) return fail(13); // only root gets more time
        nice_ = value; // kept; the scheduler of the host does not use it
        return done();
    }
    case 26: // ptrace
        if (first == 31) return done(); // PT_DENY_ATTACH: nothing attaches
        return stop("ptrace request " + std::to_string(first));
    case 250: // minherit: there is no child that could inherit
        return second > 2 ? fail(22) : c.proc.mem.check(GuestMemory::page_floor(c.x(0)), GuestMemory::page_ceil(c.x(1)), kProtNone) ? done() : fail(22);
    case 323: { // process_policy
        // xnu-10002.81.5 bsd/kern/process_policy.c, as built for iOS.
        const int32_t policy = int32_t(c.x(2)), subtype = int32_t(c.x(3)), target_pid = int32_t(c.x(5));
        if (first != 1 && first != 2) return fail(22); // PROC_POLICY_SCOPE_PROCESS, _THREAD
        uint32_t target_uid = uid;
        if (target_pid && uint32_t(target_pid) != c.proc.pid) {
            std::lock_guard lock(mutex_);
            const auto it = domain_->live_tasks.find(uint32_t(target_pid));
            if (it == domain_->live_tasks.end()) return fail(3); // ESRCH
            target_uid = it->second->euid();
        }
        const uint32_t ruid = c.proc.audit_token[3];
        if (uid && ruid && uid != target_uid && ruid != target_uid) return fail(1); // EPERM
        if (policy == 4) { // PROC_POLICY_RESOURCE_USAGE
            // bsd/kern/process_policy.c handle_cpuuse, bsd/sys/process_policy.h
            if (subtype < 0 || subtype > 6) return fail(22);
            if (subtype != 3) return fail(45); // only RUSAGE_CPU
            if (target_pid && uint32_t(target_pid) != c.proc.pid) return stop("cross-task CPU usage policy");
            const int error = cpu_usage_policy(c, second, c.x(4), uid);
            if (error < 0) return true; // stopped
            return error ? fail(error) : done();
        }
        if (policy != 5) return stop("process_policy policy " + std::to_string(policy));
        switch (subtype) {
        case 0: return done();    // PROC_POLICY_APPLIFE_NONE
        case 1: return fail(45);  // PROC_POLICY_APPLIFE_STATE: ENOTSUP
        case 2: return stop("process_policy device status (the freezer hint)");
        case 3: break;            // PROC_POLICY_APPLIFE_PIDBIND
        default: return fail(22);
        }
        // handle_applifecycle. mac_proc_check_suspend_resume(MAC_PROC_CHECK_
        // PIDBIND): the hook of 21D61 Sandbox (0xfffffff02a15723c) evaluates
        // operation 0xb5 of the caller's profile and nothing else; no task
        // here has a profile (see sandbox_query). Other policies' hooks were
        // not examined.
        int32_t state = 0;
        if (!c.proc.mem.read(c.x(4), &state, sizeof state)) return fail(14);
        if (second != 1) return fail(22); // PROC_POLICY_ACTION_APPLY
        // osfmk/kern/task_policy.c proc_lf_pidbind: the thread of this task
        // with that ID takes the background state of the target task's
        // watchers (tep_watchers_bg) and follows it from then on. That state
        // is on for a task with DARWIN_BG or the role TASK_DARWINBG_
        // APPLICATION; nothing here gives a task either (setpriority
        // PRIO_DARWIN_BG and task_policy_set stop), so a bound thread stays
        // as it is and only the binding is kept.
        const uint64_t tid = c.x(6);
        const auto threads = c.proc.threads();
        std::lock_guard lock(bsd_mutex);
        for (const auto& thread : threads) {
            if (thread->finished.load() || !thread->thread_id || thread->thread_id != tid) continue;
            if (!state) return thread->taskwatch_pid = 0, done(); // also when it was not bound
            if (thread->taskwatch_pid) return fail(16); // EBUSY: bound already
            thread->taskwatch_pid = target_pid ? uint32_t(target_pid) : c.proc.pid;
            return done();
        }
        return fail(3); // task_findtid
    }
    case 324: case 325: return fail(78); // mlockall, munlockall: ENOSYS
    // csrctl: syscalls.master builds it only with CONFIG_CSR. The 21D61
    // sysent entry 483 (table at 0xfffffff027937bd0) is enosys, no
    // arguments, at 0xfffffff0282968e4 (mov w0, #ENOSYS; no SIGSYS).
    case 483: return fail(78);
    default: return false;
    }
}

namespace {
constexpr uint64_t kNsecPerSec = 1000000000ull;
// osfmk/kern/task_policy.c proc_init_cpumon_params: DEFAULT_CPUMON_PERCENTAGE
// and DEFAULT_CPUMON_INTERVAL (3 * 60 seconds). The boot-args of this virtual
// device set neither max_cpumon_percentage nor max_cpumon_interval, and the
// /defaults node of the D84 device tree (.build/references/device-21D61)
// has no kern.max_cpumon_percentage or kern.max_cpumon_interval.
constexpr uint8_t kMaxCpumonPercentage = 50;
constexpr uint64_t kMaxCpumonInterval = 3 * 60 * kNsecPerSec;
// osfmk/kern/thread.c MINIMUM_CPULIMIT_INTERVAL_MS.
constexpr uint64_t kMinimumCpulimitInterval = 1 * 1000000ull;
// nanoseconds_to_absolutetime for the 24 MHz timebase: 125/3 ns per unit.
uint64_t ns_to_abs(uint64_t ns) { return ns / 125 * 3 + ns % 125 * 3 / 125; }
// GuestThread::Usage counts 100 ns.
uint64_t usage_to_abs(const GuestThread::Usage& u) { return ns_to_abs((u.user + u.system) * 100); }
} // namespace

// xnu-10002.81.5 bsd/kern/process_policy.c handle_cpuuse with
// osfmk/kern/task_policy.c proc_get_task_ruse_cpu, proc_set_task_ruse_cpu,
// proc_clear_task_ruse_cpu, task_resume_cpumon and task_set_cpuusage.
int Kernel::cpu_usage_policy(Cpu& c, uint32_t action, uint64_t address, uint32_t uid) {
    // bsd/sys/process_policy.h proc_policy_cpuusage_attr_t.
    struct { uint32_t policy, percentage; uint64_t interval, deadline; } attr{};
    static_assert(sizeof attr == 24);
    const auto stop = [&](const std::string& what) { c.fault(what + " is not implemented", c.pc() - 4, 0); return -1; };
    // handle_cpuuse: priv_check_cred(PRIV_PROC_CPUMON_OVERRIDE). kern_priv.c
    // grants root; otherwise the MAC policy grants it for the entitlement
    // com.apple.private.kernel.override-cpumon. The check has no side effect,
    // so it is evaluated only where its result is used.
    const auto privileged = [&]() -> std::optional<bool> {
        if (!uid) return true;
        const auto& sig = c.proc.executable_signature;
        return sig ? signed_boolean_entitlement(*sig, "com.apple.private.kernel.override-cpumon")
                   : std::optional<bool>(false);
    };
    switch (action) {
    case 11: { // PROC_POLICY_ACTION_GET
        {
            // task_get_cpuusage: with the per-thread monitor active the scope
            // maps back to NOTIFY_EXC; otherwise policy and values stay zero
            // (no task-wide or deadline limit is ever installed below).
            std::lock_guard lock(mutex_);
            if (cpu_monitor_.enabled) {
                attr.policy = 5; // TASK_POLICY_RESOURCE_ATTRIBUTE_NOTIFY_EXC
                attr.percentage = cpu_monitor_.percentage;
                attr.interval = cpu_monitor_.interval / kNsecPerSec;
            }
        }
        return c.proc.mem.write(address, &attr, sizeof attr) ? 0 : 14;
    }
    case 2: { // PROC_POLICY_ACTION_RESTORE: proc_clear_task_ruse_cpu
        // task_clear_cpuusage_locked: no task-wide or deadline limit exists;
        // the monitor is disabled only for a privileged caller.
        const auto priv = privileged();
        if (!priv) return stop("CPU usage policy entitlement decoding");
        std::lock_guard lock(mutex_);
        if (*priv && cpu_monitor_.enabled) { // task_disable_cpumon
            cpu_monitor_ = {};
            cpu_monitor_check_at_.store(0, std::memory_order_relaxed);
        }
        return 0;
    }
    case 5: { // PROC_POLICY_ACTION_ENABLE: task_resume_cpumon
        std::lock_guard lock(mutex_);
        // task_enable_cpumon_locked returns KERN_INVALID_ARGUMENT (4) without
        // parameters; handle_cpuuse passes that kern_return_t on as the error.
        if (!cpu_monitor_.percentage || !cpu_monitor_.interval) return 4;
        cpu_monitor_.enabled = true;
        apply_cpu_monitor(Cpu::counter_ticks());
        return 0;
    }
    case 1: case 10: break; // PROC_POLICY_ACTION_APPLY, _SET
    default: return 22;     // PROC_POLICY_ACTION_REMOVE and the rest
    }
    if (!c.proc.mem.read(address, &attr, sizeof attr)) return 14;
    // handle_cpuuse: seconds to nanoseconds (wrapping like the kernel's
    // uint64_t product), keeping -1.
    uint64_t interval = attr.interval != UINT64_MAX ? attr.interval * kNsecPerSec : UINT64_MAX;
    uint8_t percentage = uint8_t(std::min<uint32_t>(attr.percentage, UINT8_MAX));
    // proc_set_task_ruse_cpu: the matrix of supported configurations.
    switch (uint16_t(attr.policy)) {
    case 0: case 1: // NONE, THROTTLE: task-wide scope only
        if (attr.deadline) return 45; // ENOTSUP
        if (percentage) return stop("CPU usage task-wide throttle (LEDGER_ACTION_BLOCK)");
        return 0; // task_set_cpuusage changes nothing
    case 2: case 3: case 4: // SUSPEND, TERMINATE, NOTIFY_KQ: deadline only
        if (percentage) return 45;
        if (attr.deadline) return stop("CPU usage deadline action " + std::to_string(uint16_t(attr.policy)));
        return 0;
    case 5: // NOTIFY_EXC: per-thread scope only
        if (attr.deadline) return 45;
        break;
    default: return 22;
    }
    // task_set_cpuusage, scope TASK_RUSECPU_FLAGS_PERTHR_LIMIT.
    if (!interval) interval = kNsecPerSec; // refill once per second
    if (!percentage) return 0;
    std::optional<bool> priv;
    const bool needs_privilege = percentage == 0xFF || percentage > kMaxCpumonPercentage ||
                                 (interval != UINT64_MAX && interval > kMaxCpumonInterval);
    if (needs_privilege && !(priv = privileged())) return stop("CPU usage policy entitlement decoding");
    std::lock_guard lock(mutex_);
    if (percentage == 0xFF) { // PROC_POLICY_CPUMON_DISABLE
        if (*priv) {
            // task_disable_cpumon fails harmlessly when the monitor is off,
            // keeping its parameters; task_set_cpuusage returns 0 anyway.
            if (cpu_monitor_.enabled) {
                cpu_monitor_ = {};
                cpu_monitor_check_at_.store(0, std::memory_order_relaxed);
            }
            return 0;
        }
        // Without the entitlement this is a request for the defaults (the
        // kernel prints "denied attempt to escape CPU monitor").
        percentage = 0xFE;
    }
    if (percentage == 0xFE) { // PROC_POLICY_CPUMON_DEFAULTS
        percentage = kMaxCpumonPercentage;
        interval = kMaxCpumonInterval;
    }
    if (percentage > 100) percentage = 100;
    if (interval == UINT64_MAX) interval = cpu_monitor_.enabled ? cpu_monitor_.interval : kMaxCpumonInterval;
    if (!priv && (percentage > kMaxCpumonPercentage || interval > kMaxCpumonInterval)) {
        priv = privileged();
        if (!priv) return stop("CPU usage policy entitlement decoding");
    }
    if (percentage > kMaxCpumonPercentage && !*priv) percentage = kMaxCpumonPercentage;
    if (interval > kMaxCpumonInterval && !*priv) interval = kMaxCpumonInterval;
    cpu_monitor_.percentage = percentage;
    cpu_monitor_.interval = interval;
    cpu_monitor_.enabled = true; // task_enable_cpumon_locked: both are non-zero here
    apply_cpu_monitor(Cpu::counter_ticks());
    return 0;
}

// ledger.c ledger_ast for each thread of the task: a thread whose limit no
// longer matches the task's gets thread_set_cpulimit(THREAD_CPULIMIT_EXCEPTION),
// whose ledger_set_limit + ledger_set_period zero the balance and restart the
// refill period now. A thread already at these parameters keeps its balance.
// XNU applies this at each thread's next AST (act_set_astledger); here it is
// applied when the task's limit changes, for every live thread at once.
void Kernel::apply_cpu_monitor(uint64_t now) {
    auto& m = cpu_monitor_;
    if (!m.enabled) return;
    for (const auto& thread : process_.threads()) {
        if (thread->finished.load()) continue;
        auto& ledger = m.ledgers[thread];
        if (ledger.last_refill && ledger.percentage == m.percentage && ledger.interval == m.interval) continue;
        // thread_set_cpulimit refuses an interval below 1 ms: no limit then.
        if (m.interval < kMinimumCpulimitInterval) { m.ledgers.erase(thread); continue; }
        const auto usage = thread->usage();
        ledger = {usage ? usage_to_abs(*usage) : 0, 0, now, m.percentage, m.interval};
    }
    schedule_cpu_monitor(now);
}

void Kernel::schedule_cpu_monitor(uint64_t at) {
    const uint64_t pending = cpu_monitor_check_at_.load(std::memory_order_relaxed);
    if (pending && pending <= at) return;
    if (!timer_service_.joinable()) {
        try { timer_service_ = std::thread(&Kernel::service_timers, this); }
        catch (const std::system_error&) { return; }
    }
    cpu_monitor_check_at_.store(at, std::memory_order_relaxed);
    timer_cv_.notify_one();
}

// ledger.c ledger_entry_check_new_balance, ledger_refill and limit_exceeded
// for the cpu_time entry of every thread. XNU checks whenever the thread is
// credited CPU time; a thread cannot be credited faster than wall time, so
// checking again after (limit - balance) units, and at the latest after one
// limit (which also covers threads created in between), finds every excess.
std::optional<std::string> Kernel::check_cpu_monitor(uint64_t now, std::optional<uint64_t>& next) {
    auto& m = cpu_monitor_;
    cpu_monitor_check_at_.store(0, std::memory_order_relaxed);
    if (!m.enabled || m.interval < kMinimumCpulimitInterval) return std::nullopt;
    // thread.c thread_create_internal: a thread created while the task has
    // a per-thread limit starts with that limit and a zero balance. It is
    // registered here at its first check, all its CPU time counted.
    for (const auto& thread : process_.threads())
        if (!thread->finished.load() && !m.ledgers.contains(thread))
            m.ledgers[thread] = {0, 0, now, m.percentage, m.interval};
    uint64_t wait = UINT64_MAX;
    for (auto it = m.ledgers.begin(); it != m.ledgers.end();) {
        const auto thread = it->first.lock();
        if (!thread || thread->finished.load()) { it = m.ledgers.erase(it); continue; }
        auto& le = it->second;
        const uint64_t limit = ns_to_abs(le.interval * le.percentage / 100);
        const uint64_t period = ns_to_abs(le.interval);
        const auto usage = thread->usage();
        const uint64_t credit = usage ? usage_to_abs(*usage) - std::min(le.baseline, usage_to_abs(*usage)) : 0;
        // ledger_refill (unsigned arithmetic as in the kernel).
        if (period && now > le.last_refill && now - le.last_refill > period) {
            uint64_t elapsed = now - le.last_refill, periods = 0;
            while (periods < 2 && elapsed > 0) { ++periods; elapsed -= period; }
            if (elapsed > 0) periods = (now - le.last_refill) / period;
            const int64_t balance = int64_t(credit - le.debit);
            int64_t due = int64_t(periods * limit);
            if (balance - due < 0) due = balance;
            le.debit += uint64_t(due);
            if (balance == due) le.last_refill = now;
            else le.last_refill += period * periods;
        }
        const int64_t balance = int64_t(credit - le.debit);
        // limit_exceeded: a positive limit is exceeded by a larger balance.
        if (balance > int64_t(limit)) {
            char text[256];
            std::snprintf(text, sizeof text,
                "CPU usage monitor EXC_RESOURCE (RESOURCE_TYPE_CPU, FLAVOR_CPU_MONITOR) for thread %llu: "
                "%llu of %llu units over %u%% of %llu s",
                static_cast<unsigned long long>(thread->thread_id), static_cast<unsigned long long>(balance),
                static_cast<unsigned long long>(limit), unsigned(le.percentage),
                static_cast<unsigned long long>(le.interval / kNsecPerSec));
            return std::string(text) + " delivery";
        }
        wait = std::min(wait, limit - uint64_t(std::max<int64_t>(balance, 0)) + 1);
        ++it;
    }
    if (wait == UINT64_MAX) wait = ns_to_abs(m.interval * m.percentage / 100) + 1;
    wait = std::min(wait, ns_to_abs(m.interval * m.percentage / 100) + 1);
    const uint64_t at = now + wait;
    cpu_monitor_check_at_.store(at, std::memory_order_relaxed);
    if (!next || at < *next) next = at;
    return std::nullopt;
}
} // namespace ipa
