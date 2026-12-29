// Guest CPU (one dynarmic A64 JIT) and guest thread.
//
// Each guest thread runs on its own host thread. A GuestThread owns a stack
// of Cpu objects: depth 0 runs the thread's code; when host code inside an
// SVC callback has to call back into the guest (initializers called from
// HLE, comparators, pthread_once, ...), the call runs on the next depth's
// JIT, because a dynarmic Jit cannot be re-entered from its own callback.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <initializer_list>
#include <memory>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "exception_action.h"

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>

namespace ipa {

struct Process;
class GuestThread;
class HostSchedule;
struct Port;

// xnu-10002.81.5 osfmk/kern/work_interval.c struct work_interval. Joined
// threads hold references, and so does the IKOT_WORK_INTERVAL port of a
// joinable one.
struct WorkInterval {
    uint64_t id = 0;
    uint32_t create_flags = 0;
    uint64_t creator_uniqueid = 0;
    uint32_t creator_pid = 0, creator_pidversion = 0;
    std::atomic<uint32_t> wlid_flags{0};   // WORK_INTERVAL_WORKLOAD_ID_*
    std::atomic<uint32_t> group_flags{0};  // WORK_INTERVAL_GROUP_FLAGS_THREAD_JOINED
    std::atomic<bool> has_group{false};    // wi_group != NULL
    // wi_recount of an interval with WORK_INTERVAL_FLAG_ENABLE_TELEMETRY_DATA:
    // the CPU time of its threads while they are joined, in 100 ns units.
    struct Member { GuestThread* thread; uint64_t user, system; }; // usage at the join
    std::mutex usage_mutex;
    std::vector<Member> members;
    uint64_t user = 0, system = 0; // of threads that left
    // Sums the above with the joined threads' time; false if the host cannot tell.
    bool usage(uint64_t& user_mach, uint64_t& system_mach);
};

// xnu-10002.81.5 mach/arm/_structs.h, _STRUCT_ARM_THREAD_STATE64.
struct ArmThreadState64 {
    std::array<uint64_t, 31> x;
    uint64_t sp, pc;
    uint32_t cpsr, flags;
};
static_assert(sizeof(ArmThreadState64) == 68 * sizeof(uint32_t));
// _STRUCT_ARM_NEON_STATE64
struct VectorState {
    std::array<Dynarmic::A64::Vector, 32> v;
    uint32_t fpsr, fpcr;
    uint64_t pad;
};
static_assert(sizeof(VectorState) == 528);

enum class Stop { Returned, Exit, ThreadExit, Fault };

struct RunResult {
    Stop stop = Stop::Returned;
    uint64_t x0 = 0;
    double d0 = 0;
};

struct Fault {
    std::string what;
    uint64_t pc = 0;
    uint64_t addr = 0;
    uint64_t lr = 0;
    std::string backtrace;  // frame-pointer chain, one "  #n addr [image+off]" per line
    // The guest executed brk: on a device, EXC_BREAKPOINT ends the process
    // (SIGTRAP), as for any crash of its own. Other faults are this
    // runtime's named stops.
    bool guest_trap = false;
};

class Cpu final : public Dynarmic::A64::UserCallbacks {
public:
    Cpu(Process& proc, GuestThread& thread, int depth);
    ~Cpu() override;

    uint64_t x(int i) const { return jit_->GetRegister(size_t(i)); }
    void set_x(int i, uint64_t v) { jit_->SetRegister(size_t(i), v); }
    double d(int i) const;
    void set_d(int i, double v);
    uint64_t sp() const { return jit_->GetSP(); }
    uint64_t pc() const { return jit_->GetPC(); }
    uint32_t pstate() const { return jit_->GetPstate(); }
    void set_pstate(uint32_t v) { jit_->SetPstate(v); }
    // Convenience for HLE: x0 return value.
    void ret(uint64_t v) { set_x(0, v); }

    // Ends the current Run() with the given reason.
    void stop(Stop reason);
    void fault(const std::string& what, uint64_t pc, uint64_t addr, bool guest_trap = false);
    std::string backtrace(uint64_t pc) const;
    // Called from other host threads (process exit).
    void request_exit();
    // Called from another host thread: AST_RESET_PCS (task_restartable_ranges_synchronize).
    void request_reset_pcs();
    void request_suspend();
    void apply_restartable_recovery();
    ArmThreadState64 register_state() const;
    VectorState vector_state() const;
    void set_state(const ArmThreadState64&, const VectorState&);
    void set_sp(uint64_t v) { jit_->SetSP(v); }
    void set_pc(uint64_t v) { jit_->SetPC(v); }

    RunResult run(uint64_t pc, uint64_t sp, std::initializer_list<uint64_t> args, bool exec = false);

    Process& proc;
    GuestThread& thread;
    const int depth;

    // UserCallbacks
    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override;
    bool MemoryReadCodeWords(Dynarmic::A64::VAddr vaddr, std::uint32_t* out, size_t count) override;
    std::uint8_t MemoryRead8(Dynarmic::A64::VAddr vaddr) override;
    std::uint16_t MemoryRead16(Dynarmic::A64::VAddr vaddr) override;
    std::uint32_t MemoryRead32(Dynarmic::A64::VAddr vaddr) override;
    std::uint64_t MemoryRead64(Dynarmic::A64::VAddr vaddr) override;
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr vaddr) override;
    void MemoryWrite8(Dynarmic::A64::VAddr vaddr, std::uint8_t value) override;
    void MemoryWrite16(Dynarmic::A64::VAddr vaddr, std::uint16_t value) override;
    void MemoryWrite32(Dynarmic::A64::VAddr vaddr, std::uint32_t value) override;
    void MemoryWrite64(Dynarmic::A64::VAddr vaddr, std::uint64_t value) override;
    void MemoryWrite128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value) override;
    bool MemoryWriteExclusive8(Dynarmic::A64::VAddr vaddr, std::uint8_t value, std::uint8_t expected) override;
    bool MemoryWriteExclusive16(Dynarmic::A64::VAddr vaddr, std::uint16_t value, std::uint16_t expected) override;
    bool MemoryWriteExclusive32(Dynarmic::A64::VAddr vaddr, std::uint32_t value, std::uint32_t expected) override;
    bool MemoryWriteExclusive64(Dynarmic::A64::VAddr vaddr, std::uint64_t value, std::uint64_t expected) override;
    bool MemoryWriteExclusive128(Dynarmic::A64::VAddr vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) override;
    void InterpreterFallback(Dynarmic::A64::VAddr pc, size_t num_instructions) override;
    void CallSVC(std::uint32_t swi) override;
    void ExceptionRaised(Dynarmic::A64::VAddr pc, Dynarmic::A64::Exception exception) override;
    void InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, Dynarmic::A64::VAddr value) override;
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return ~uint64_t(0); }
    static uint64_t counter_ticks();
    std::uint64_t GetCNTPCT() override { return counter_ticks(); }

private:
    template <typename T>
    T read(uint64_t addr);
    template <typename T>
    void write(uint64_t addr, T value);
    template <typename T>
    bool write_exclusive(uint64_t addr, T value, T expected);
    void memory_fault(const char* kind, uint64_t addr, size_t size, uint64_t pc = 0);
    void host_atomic();
    // CallSupervisor immediate used by the dynarmic LSE extension.
    static constexpr std::uint32_t kHostAtomicSvc = 0x10000;

    std::unique_ptr<Dynarmic::A64::Jit> jit_;
    friend class Quiescence;
    std::shared_ptr<class Quiescence> quiescence_;
    std::atomic<uint64_t> observed_generation_{UINT64_MAX};
    Stop pending_ = Stop::Returned;
    struct MemoryAbort { std::string description; uint64_t address; uint32_t code, syndrome; uint64_t pc; };
    std::optional<MemoryAbort> memory_abort_;
};

class GuestThread {
public:
    std::shared_ptr<Port> special_reply_port;
    // While blocked in ipc_mqueue_receive, protected by the IPC domain
    // mutex. Remember the result of clear_wait until the waiter runs.
    uint32_t receive_wait_name = 0;
    bool receive_wait_interrupted = false;
    // xnu-10002.81.5 kern/thread.c ith_voucher, retained independently
    // of any IPC-space send right. Access under the IPC domain lock.
    std::shared_ptr<Port> voucher;
    // ipc_tt.c: thread exception actions are allocated by the first successful
    // set/swap, and are neither inherited from the task nor another thread.
    // Protected by the shared IPC domain mutex, like voucher.
    std::optional<ExceptionActions> exception_actions;
    // Thread block layout (Darwin, iOS 15-17): errno at +0, struct _pthread at
    // +0x1000, its TSD array at struct + kTsdOffset (TPIDRRO_EL0 points there).
    static constexpr uint64_t kBlockSize = 0x8000;
    static constexpr uint64_t kPthreadOffset = 0x1000;
    static constexpr uint64_t kTsdOffset = 0xE0;  // offsetof(struct _pthread, tsd)
    GuestThread(Process& proc, int processor_id, uint64_t stack_low, uint64_t stack_size, uint64_t block);
    ~GuestThread();

    // Calls a guest function on this thread (must be this host thread).
    RunResult call(uint64_t fn, std::initializer_list<uint64_t> args);
    RunResult start(uint64_t entry, uint64_t stack, std::initializer_list<uint64_t> args = {});
    struct Usage { uint64_t user = 0, system = 0; int load = 0; }; // 100 ns units, load of 1000
    std::optional<Usage> usage(bool require_running = false);
    uint64_t runtime(); // CPU time of the calling thread, this one, in 24 MHz ticks
    int run_state(int& suspended); // TH_STATE_* and the suspend count
    // Diagnostics for a caller or a peer. Only a stopped context may be read.
    struct StopSnapshot { std::string trap, backtrace; };
    StopSnapshot stop_snapshot();
    Cpu* current_cpu() { return depth_ >= 0 ? cpus_[size_t(depth_)].get() : nullptr; }
    void release_cpus(); // of a thread that has ended: they hold on to the translated code
    void request_exit();
    // osfmk/kern/restartable.c act_set_ast_reset_pcs: halts this thread's
    // guest code so it checks its PC against the task's restartable ranges.
    // in_kernel: inside a kernel entry (svc #0x80), where no range can be live.
    bool request_reset_pcs(); // false when no guest code runs on this thread yet
    int suspend(bool self);
    int resume();
    int abort_safely(bool signal_ast = false);
    bool safe_abort_pending() const { return safe_abort_.load(std::memory_order_relaxed); }
    void enter_kernel(Cpu&);
    void leave_kernel();
    void suspension_point(Cpu&);
    std::optional<ArmThreadState64> stopped_state();
    VectorState stopped_vectors(); // the thread is in the kernel, suspended or not started
    // thread_set_state of the calling thread or of one that suspend() has stopped.
    // False: no context to change (not started, or held inside a host call).
    bool set_stopped_state(const ArmThreadState64* registers, const VectorState* vectors);
    void prepare_pthread(const ArmThreadState64& initial, bool suspended);
    std::atomic<bool> in_kernel{false}, reset_pcs_pending{false};
    // Inside a host call of the shim (bridge.cpp): no guest code runs, as in
    // a kernel entry, but without the accounting of one.
    std::atomic<bool> in_bridge{false};
    // ipc_tt.c: one movable control object per live thread. IPC domain
    // mutex protects the object and local name hint, including retirement.
    std::shared_ptr<Port> control_port;
    uint32_t control_name = 0;
    bool control_retired = false;
    // Read outside the domain by waiters, invalidated before last uref
    // loss and retirement. Exiting unrelated threads need no invalidation.
    std::atomic<uint64_t> control_epoch{1};
    // Read and written only by this guest thread. Positive translations
    // for adaptive spin and unfair waits; revalidate identity and right
    // epoch after the locked comparison. Targeted wakes always resolve.
    struct SpinOwner {
        uint64_t epoch = 0;
        uint32_t name = 0;
        std::weak_ptr<GuestThread> thread;
    };
    // Mach names have an 8-bit generation. Mix the higher index bits too:
    // concurrent owners separated by one small table stride otherwise evict
    // each other on every wait. Retain weak references only.
    struct OwnerSet {
        std::array<SpinOwner,4> entries{};
        unsigned next = 0;
    };
    std::array<OwnerSet,32> spin_owners{};
    OwnerSet& owner_set(uint32_t name) {
        const uint32_t index = name >> 8;
        return spin_owners[(index ^ (index >> 5) ^ (index >> 10)) % spin_owners.size()];
    }
    std::shared_ptr<GuestThread> cached_owner(uint32_t name) {
        for (const auto& item : owner_set(name).entries) {
            if (item.name != name) continue;
            auto t = item.thread.lock();
            if (t && &t->proc == &proc && t.get() != this && !t->finished &&
                item.epoch == t->control_epoch.load()) return t;
            break;
        }
        return {};
    }
    void cache_owner(uint32_t name, const std::shared_ptr<GuestThread>& t) {
        auto& set = owner_set(name);
        SpinOwner* slot = nullptr;
        for (auto& item : set.entries) {
            if (item.name == name) { slot = &item; break; }
            if (!slot && (!item.name || item.thread.expired())) slot = &item;
        }
        if (!slot) slot = &set.entries[set.next++ % set.entries.size()];
        *slot = {t->control_epoch.load(), name, t};
    }
    // osfmk/kern/thread.c thread_set_cpulimit(THREAD_CPULIMIT_BLOCK): once it has used its share of an interval, this
    // thread waits for the next one. The members are its own; the CPU usage monitor of the task leaves such a thread out.
    void limit_cpu(uint8_t percentage, uint64_t interval_ns);
    void block_over_cpu_limit(); // on the way out of the kernel
    std::atomic<bool> cpu_limited{false};
    struct CpuLimit { // counter ticks; the share used is measured in cycles since `began`
        uint64_t period, limit, began, last_refill, refilled, began_stamp, began_cycles;
    } cpu_limit{};
    // Counter ticks at the last kernel entry: the workqueue treats a worker that
    // stays in the kernel past the stalled window as blocked, not active.
    std::atomic<uint64_t> kernel_entered_at{0};
    std::atomic<uint64_t> host_blocked_at{0}; // the same for a wait in a host call (host_wait.h), 0 outside

    Process& proc;
    const int processor_id;
    const uint64_t stack_low, stack_size;
    const uint64_t block;          // thread block (see layout above)
    const uint64_t tsd;            // TPIDRRO_EL0 value: Darwin TSD array
    uint64_t tpidrro_el0;
    uint64_t tpidr_el0 = 0;
    uint64_t pthread_self() const { return block + kPthreadOffset; }
    uint64_t errno_address() const;

    std::optional<Fault> fault;
    uint64_t exit_value = 0;
    // XNU kern_sig.c: uu_sigmask, uu_siglist and uu_sigwait. Check for
    // deliverable signals without locking on the JIT path. Sender metadata
    // and sigwait state are protected by the IPC domain lock.
    std::atomic<uint32_t> sigmask{0}, pending_signals{0};
    struct SignalSender { uint32_t pid = 0, uid = 0; };
    std::array<SignalSender, 32> signal_senders{};
    uint32_t sigwait_mask = 0, sigwait_result = 0;
    uint32_t deliverable_signals() const {
        const auto pending = pending_signals.load(std::memory_order_relaxed);
        return pending ? pending & ~sigmask.load(std::memory_order_relaxed) : 0;
    }
    struct AltStack { uint64_t address = 0, size = 0; uint32_t flags = 4, pad = 0; };
    AltStack signal_stack;
    uint64_t signal_token = 0;
    std::string directory; // pthread_chdir_np; empty: that of the process
    std::optional<uint32_t> sigsuspend_oldmask; // UT_SAS_OLDMASK, consumed at caught-signal delivery
    bool no_thread_signals = false, cancel_disabled = false;
    std::atomic<bool> cancel_pending{false};
    bool cancel_consumed = false, cancel_point = false; // !UT_NOTCANCELPT, for its own calls
    bool cancellation_requested() const { return cancel_pending.load() && !cancel_disabled; }
    bool workqueue_thread = false, workqueue_returned = false, workqueue_kill_allowed = false;
    bool terminated = false; // bsdthread_terminate released its stack and port
    bool exec_main_thread = false;
    int workqueue_event_count = 0;
    uint64_t workqueue_event_sp = 0;
    uint64_t bound_workloop = 0;
    unsigned bound_bucket = 0;
    uint64_t bound_event_thread = 0; // pthread address stored by the event request
    uint64_t thread_id = 0;   // thread_selfid(), assigned by the kernel on first use
    uint32_t latency_tier = 0, throughput_tier = 0; // THREAD_LATENCY_QOS_POLICY, THREAD_THROUGHPUT_QOS_POLICY; under waiter_priority_mutex
    uint32_t taskwatch_pid = 0; // proc_pidbind: the task whose app state this thread follows; under bsd_mutex
    std::array<char, 64> bsd_name{}; // xnu bsd/sys/bsdtask_info.h: MAXTHREADNAMESIZE
    bool bsd_name_allocated = false;  // uthread pth_name is non-NULL once a name was set
    std::shared_ptr<WorkInterval> work_interval; // osfmk/kern/work_interval.c th_work_interval
    // thread_set_work_interval with THREAD_WI_EXPLICIT_JOIN_POLICY, called on
    // the thread itself; null leaves. Returns a kern_return_t.
    int set_work_interval(std::shared_ptr<WorkInterval> interval);
    uint32_t pthread_priority = 0; // requested QoS and relative priority
    struct QosOverride { uint32_t references = 0, tier = 0; };
    std::map<uint64_t, QosOverride> explicit_qos; // resource -> reference count and peak tier
    std::map<uint64_t, uint32_t> workloop_qos; // dynamic workloop ID -> knote/request override
    uint32_t dispatch_qos_override = 0; // uu_workq_pri.qos_override (BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH)
    bool timeshare = true; // THREAD_EXTENDED_POLICY (bsdthread_set_self fixed-priority/timeshare flags)
    // mach/thread_policy.h thread_time_constraint_policy (absolute time units).
    struct TimeConstraint { uint32_t period, computation, constraint, preemptible; };
    std::optional<TimeConstraint> time_constraint;
    int set_time_constraint(GuestThread& caller, std::optional<TimeConstraint> policy);
    int importance = 0;   // THREAD_PRECEDENCE_POLICY relative to BASEPRI_DEFAULT
    // THREAD_BACKGROUND_POLICY requests (thrp_int_darwinbg, set by the thread
    // itself, and thrp_ext_darwinbg, by another thread of its task).
    bool darwin_bg_internal = false, darwin_bg_external = false;
    // Read under the IPC domain or, for a thread immobilized in a ulock
    // queue, under its bucket and Process::waiter_priority_mutex.
    uint32_t effective_priority() const;
    // Refresh under the IPC domain. Defer workq changes until start(), outside IPC.
    void refresh_host_schedule(bool defer = false);
    const std::shared_ptr<HostSchedule> host_schedule;
    // mach_msg with an urgent request that waits for its reply, and what it lends to the thread that serves it.
    bool lends_request = false;
    std::shared_ptr<class HostLoan> request_loan;
    bool effective_darwin_bg() const;    // thep_darwinbg, under the same lock
    bool workqueue_overcommit = false;
    bool workqueue_cooperative = false;
    int dataless_policy = 0; // kern_resource.c: thread DEFAULT inherits the task's policy
    std::atomic<bool> finished{false};
    bool detached = false;
    std::thread host;

    static thread_local GuestThread* current;

private:
    // set_stopped_state inside a kernel entry: takes effect on the way out of it.
    std::optional<ArmThreadState64> new_registers_; // guarded by cpus_mutex_, as the next
    std::optional<VectorState> new_vectors_;
    void attach_host(); // by the host thread that runs this guest thread
    void detach_host();
    std::mutex usage_mutex_;
    void* host_handle_ = nullptr;
    std::array<uint64_t, 2> started_{};
    uint64_t started_cycles_ = 0;
    uint64_t sampled_ = 0, sampled_at_ = 0;
    int load_ = 0;
    std::vector<std::unique_ptr<Cpu>> cpus_;
    int depth_ = -1;
    mutable std::mutex cpus_mutex_;  // guards cpus_ vector growth against request_exit()
    std::condition_variable suspension_changed_;
    unsigned user_stop_count_ = 0;
    std::atomic<bool> safe_abort_{false}; // only THREAD_ABORTSAFE wait sites consult this
    bool parked_ = false;
    // XNU arm64/pcb.c::machine_thread_create allocates the user save area
    // before a new worker is assigned its first upcall. status.c::
    // machine_thread_state_initialize clears it and selects EL0. This JIT
    // has no SSBS state; register_state() exports the no-PAC flag.
    ArmThreadState64 saved_state_{{}, 0, 0, 0, 1};
};

}  // namespace ipa
