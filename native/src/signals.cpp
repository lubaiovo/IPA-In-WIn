#include "kernel.h"
#include "cpu.h"
#include "guest_process.h"
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <random>

// xnu-10002.81.5 bsd/kern/kern_sig.c postsig_locked and bsd/dev/arm/unix_signal.c
// sendsig/sigreturn, for process- and thread-directed signals
// and the BSD fallback for synchronous data aborts.
namespace ipa {
namespace {
struct Frame {
    struct {
        int32_t signal = 0, error = 0, code = 0, pid = 0;
        uint32_t uid = 0;
        int32_t status = 0;
        uint64_t address = 0, value = 0, band = 0, pad[7]{};
    } info;
    struct {
        int32_t on_stack = 0;
        uint32_t mask = 0;
        uint64_t stack = 0, stack_size = 0;
        uint32_t stack_flags = 0, pad = 0;
        uint64_t link = 0, context_size = 0, context = 0;
    } user;
    struct {
        uint64_t address = 0;
        uint32_t syndrome = 0, exception = 0;
        ArmThreadState64 registers{};
        VectorState vectors{};
    } machine;
};
static_assert(sizeof(Frame::info) == 104 && sizeof(Frame::user) == 56 && sizeof(Frame::machine) == 816 && sizeof(Frame) == 976);

constexpr uint32_t kCannotMask = 1u << (9 - 1) | 1u << (17 - 1);
constexpr uint32_t kStops = 1u << 17 | 1u << 18 | 1u << 21 | 1u << 22; // sigprop, indexed by signum
// sys/signal.h SA_ONSTACK, SA_RESETHAND, SA_NODEFER, SA_SIGINFO
constexpr int32_t kOnStack = 1, kReset = 4, kNoDefer = 0x10, kSigInfo = 0x40;

uint64_t token_of(GuestThread& thread, uint64_t context) {
    if (!thread.signal_token) {
        std::random_device random;
        thread.signal_token = uint64_t(random()) << 32 | random();
    }
    return context ^ thread.signal_token;
}
} // namespace

bool signal_ignored(unsigned signal, uint64_t handler) {
    if (handler == 1) return signal != 19; // SIG_IGN, except SIGCONT
    return !handler && (signal == 16 || signal == 20 || signal == 23 || signal == 28 || signal == 29);
}

bool Kernel::memory_exception(Cpu& c, uint64_t address, uint32_t code, uint32_t syndrome) {
    // uxkern/ux_exception.c ux_exception: EXC_BAD_ACCESS maps INVALID_ADDRESS
    // to SIGSEGV, all other VM errors to SIGBUS. The user signal path supplies
    // FAR and BUS_ADRALN / SEGV_ACCERR (arm/unix_signal.c sendsig).
    const unsigned signal = code == 1 ? 11 : 10;
    bool mach_handler = false;
    bool thread_handler = false;
    SigAction action;
    uint32_t restored = 0;
    {
        std::scoped_lock lock(mutex_, bsd_mutex);
        // kern/exception.c exception_triage_thread checks the thread before
        // the task. A registered thread handler must not bypass Mach delivery
        // and accidentally enter the BSD signal fallback.
        if (c.thread.exception_actions) {
            const auto& action = (*c.thread.exception_actions)[1];
            thread_handler = action.port && action.port->active;
        }
        mach_handler = thread_handler || (exception_actions_[1].port && exception_actions_[1].port->active);
        action = sigactions[signal];
        if (!mach_handler && (action.handler <= 1 || (c.thread.sigmask & (1u << (signal - 1))))) return false;
        if (!mach_handler) restored = prepare_signal_locked(c.thread, signal, action);
    }
    if (mach_handler) {
        std::fprintf(stderr, "[exec] EXC_BAD_ACCESS delivery to a Mach exception port is not implemented\n");
        c.fault(std::string("EXC_BAD_ACCESS delivery to a Mach exception port is not implemented (") +
            (thread_handler ? "thread)" : "task)"), c.pc(), address);
        return false;
    }
    const MemoryException exception{address, syndrome};
    send_signal_frame(c, signal, action, restored, 0, 0, &exception);
    return true;
}

void Kernel::interrupt_safe_wait(GuestThread& thread) {
    // thread_act.c clear_wait_internal wins only if no message has already
    // woken the receive. Peek in the target's space without rotating its set.
    if (!thread.safe_abort_pending()) return;
    uint32_t member = 0;
    if (thread.receive_wait_name && !ready_receiver(thread.receive_wait_name, member))
        thread.receive_wait_interrupted = true;
    interrupt_ulocks();
    cv_.notify_all();
    thread.proc.files.interrupt_waits();
}

std::pair<unsigned, Kernel::HostSignal> Kernel::terminate_job() {
    // proc_info.c proc_terminate -> kern_memorystatus.c memorystatus_on_terminate.
    // Serialize P_DIRTY_TERMINATED with proc_set_dirty and signal selection.
    std::scoped_lock lock(mutex_, bsd_mutex);
    activity_terminated = true;
    const unsigned signal = (activity_control & 1 /* PROC_DIRTY_TRACK */) && !activity_dirty ? 9 : 15;
    return {signal, post_signal_locked(signal, nullptr)};
}

Kernel::HostSignal Kernel::post_signal_locked(unsigned signal, Cpu* sender, GuestThread* target, bool prefer_self) {
    // kern_sig.c psignal_internal: PSIG_THREAD does not post a process knote.
    // For process signals NOTE_SIGNAL precedes the p_sigignore test.
    if (!target) {
        ++signal_posts_[signal];
        if (!notify_event_queues() && !process_.exiting) return HostSignal::unscheduled;
    }
    const auto handler = sigactions[signal].handler;
    if (process_.exiting || signal_ignored(signal, handler)) return HostSignal::ignored;
    if (signal == 9) return HostSignal::terminates;
    const uint32_t bit = 1u << (signal - 1);
    std::vector<std::shared_ptr<GuestThread>> threads;
    if (!target) {
        // get_signalthread: first eligible ordinary thread, then a worker.
        // get_signalact falls back to the first live thread when all block.
        auto eligible = [&](GuestThread& t) {
            return !t.finished && !t.no_thread_signals && (!(t.sigmask & bit) || (t.sigwait_mask & bit));
        };
        if (prefer_self && sender && eligible(sender->thread)) target = &sender->thread;
        if (!target) {
            threads = process_.threads();
            GuestThread* fallback = nullptr;
            for (auto& t : threads) {
                if (t->finished) continue;
                if (!fallback) fallback = t.get();
                if (!eligible(*t)) continue;
                if (!t->workqueue_thread) { target = t.get(); break; }
                if (!target) target = t.get();
            }
            if (!target) target = fallback;
        }
    }
    if (!target) return HostSignal::unscheduled;
    if (target->sigwait_mask & bit) {
        target->sigwait_result = bit;
        target->sigwait_mask = 0;
        target->pending_signals &= ~bit;
        cv_.notify_all();
        return HostSignal::queued;
    }
    if (signal == 19 && handler <= 1) return HostSignal::ignored; // SIGCONT, no stopped process
    const bool blocked = (target->sigmask & bit) != 0;
    // kern_sig.c psignal_internal: an unblocked SIG_DFL with SA_KILL
    // acts like SIGKILL. Commit the task's exit before the sender resumes.
    if (!blocked && !handler && !(kStops >> signal & 1)) return HostSignal::terminates;
    // One bit per ordinary signal. Keep sender identity with that bit until
    // postsig, including while held. proc_terminate is issued by launchd.
    target->signal_senders[signal] = sender
        ? GuestThread::SignalSender{sender->proc.pid, sender->proc.audit_token[3]}
        : GuestThread::SignalSender{1, 0};
    target->pending_signals |= bit;
    if (!(target->sigmask & bit)) {
        if (sender && &sender->thread == target) sender->request_suspend();
        else if (!target->abort_safely(true)) interrupt_safe_wait(*target);
    }
    return HostSignal::queued;
}

void Kernel::report_signal_end(Cpu& c, unsigned signal) {
    if (!(0x1df8u >> signal & 1)) return; // xnu-10002.81.5 bsd/sys/signalvar.h sigprop: SA_CORE, 3 to 8 and 10 to 12
    std::fprintf(stderr, "[exec] process %s (pid %u) ended with signal %u\n  lr=%s\nbacktrace:\n%s",
                 c.proc.bundle_identifier.c_str(), c.proc.pid, signal, c.proc.describe(c.x(30)).c_str(), c.backtrace(c.pc()).c_str());
    if (const auto said = c.proc.crash_messages(); !said.empty())
        std::fprintf(stderr, "[exec] the system libraries said:\n%s", said.c_str());
}

void Kernel::raise_signal(Cpu& c, unsigned signal, bool prefer_self) {
    HostSignal result;
    {
        std::scoped_lock lock(mutex_, bsd_mutex);
        result = post_signal_locked(signal, &c, nullptr, prefer_self);
    }
    if (result == HostSignal::terminates) {
        report_signal_end(c, signal);
        c.proc.request_signal_exit(signal);
        c.stop(Stop::Exit);
    } else if (result == HostSignal::unscheduled && !c.proc.exiting) {
        c.fault("could not schedule signal " + std::to_string(signal), c.pc() - 4, 0);
    }
}

int Kernel::wait_signal(Cpu& c, bool cancellable) {
    // kern_sig.c __sigwait_nocancel: even another thread's pending signal
    // can satisfy the wait. Otherwise atomically install a temporary mask.
    if (!c.x(0)) return 22;
    auto set = c.proc.mem.load<uint32_t>(c.x(0));
    if (!set) return 14;
    const auto wanted = *set & ~kCannotMask;
    if (!wanted) return 22;
    std::unique_lock lock(mutex_);
    uint32_t found = 0;
    for (auto& thread : process_.threads()) {
        const auto pending = thread->pending_signals & wanted;
        if (!pending) continue;
        found = pending & (0u - pending);
        thread->pending_signals &= ~found;
        break;
    }
    if (!found) {
        auto& t = c.thread;
        const uint32_t old = t.sigmask.exchange(~(wanted | kCannotMask));
        t.sigwait_mask = wanted;
        t.sigwait_result = 0;
        cv_.wait(lock, [&] { return t.sigwait_result || c.proc.exiting || t.safe_abort_pending() ||
                                   (cancellable && t.cancellation_requested()); });
        t.sigmask = old;
        t.sigwait_mask = 0;
        found = t.sigwait_result;
        t.sigwait_result = 0;
        if (t.deliverable_signals()) c.request_suspend();
        if (!found) return 4;
    }
    lock.unlock();
    if (c.x(1) && !c.proc.mem.store<int32_t>(c.x(1), std::countr_zero(found) + 1)) return 14;
    return 0;
}

void Kernel::deliver_pending_signal(Cpu& c) {
    // kern_sig.c issignal_locked / postsig_locked. Resolve the disposition
    // at delivery, once the target has left any syscall and saved its result.
    auto& thread = c.thread;
    SigAction action;
    GuestThread::SignalSender sender;
    unsigned signal = 0;
    uint32_t restored = 0;
    {
        std::scoped_lock lock(mutex_, bsd_mutex);
        while (const auto bits = thread.deliverable_signals()) {
            const unsigned index = std::countr_zero(bits);
            thread.pending_signals &= ~(1u << index);
            if (signal_ignored(index + 1, sigactions[index + 1].handler)) continue;
            signal = index + 1;
            action = sigactions[signal];
            sender = thread.signal_senders[signal];
            if (action.handler > 1) restored = prepare_signal_locked(thread, signal, action);
            break;
        }
    }
    if (!signal) return;
    if (action.handler <= 1) {
        if (kStops >> signal & 1) {
            c.fault("process stop by signal " + std::to_string(signal) + " is not implemented", c.pc(), 0);
            return;
        }
        if (signal == 19) return;
        report_signal_end(c, signal);
        c.proc.request_signal_exit(signal);
        return;
    }
    send_signal_frame(c, signal, action, restored, sender.pid, sender.uid);
}

uint32_t Kernel::prepare_signal_locked(GuestThread& thread, unsigned signal, const SigAction& action) {
    const auto restored = thread.sigsuspend_oldmask.value_or(thread.sigmask.load());
    thread.sigsuspend_oldmask.reset();
    thread.sigmask |= action.mask & ~kCannotMask;
    if (!(action.flags & kNoDefer)) thread.sigmask |= 1u << (signal - 1);
    if ((action.flags & kReset) && signal != 4 && signal != 5) {
        sigactions[signal].handler = 0;
        sigactions[signal].flags &= ~(kSigInfo | kNoDefer);
    }
    return restored;
}

void Kernel::send_signal_frame(Cpu& c, unsigned signal, const SigAction& action, uint32_t restored,
                               uint32_t pid, uint32_t uid, const MemoryException* exception) {
    auto& thread = c.thread;
    if (c.proc.opts.trace_kernel)
        std::fprintf(stderr, "[sendsig] pid=%u thread=%d signal=%u sender=%u uid=%u\n",
                     c.proc.pid, thread.processor_id, signal, pid, uid);
    Frame frame;
    frame.machine.registers = c.register_state();
    frame.machine.vectors = c.vector_state();
    uint64_t sp = c.sp(), stack_size = 0;
    const bool on_stack = thread.signal_stack.flags & 1;
    if (!(thread.signal_stack.flags & 4) && !on_stack && (action.flags & kOnStack)) {
        sp = thread.signal_stack.address + thread.signal_stack.size;
        stack_size = thread.signal_stack.size;
        thread.signal_stack.flags |= 1;
    }
    sp = (sp - sizeof(Frame) - 128) & ~uint64_t(15);
    const uint64_t info = sp, context = sp + offsetof(Frame, user);
    frame.user.on_stack = on_stack;
    frame.user.mask = restored;
    frame.user.stack = sp;
    frame.user.stack_size = stack_size;
    frame.user.stack_flags = on_stack;
    frame.user.context_size = sizeof frame.machine;
    frame.user.context = sp + offsetof(Frame, machine);
    frame.info.signal = int32_t(signal);
    frame.info.address = frame.machine.registers.pc;
    // kern_exit.c siginfo_user_to_user64 copies the public fields only.
    frame.info.pid = int32_t(pid);
    frame.info.uid = uid;
    if (!exception && signal != 20) frame.info.status = int32_t(signal);
    if (exception) {
        frame.info.code = signal == 10 ? 1 : 2; // BUS_ADRALN / SEGV_ACCERR
        frame.info.address = exception->address;
        frame.info.pid = 0;
        frame.info.uid = 0;
        frame.machine.address = exception->address;
        frame.machine.syndrome = exception->syndrome;
        // arm64 exception_asm.h SPILL_REGISTERS saves FAR/ESR, while the
        // legacy exception-number member remains zero in the saved PCB.
    }
    if (!c.proc.mem.write(sp, &frame, sizeof frame)) {
        std::fprintf(stderr, "[exec] process ended: no stack for a signal handler\n");
        c.proc.request_signal_exit(4); // sendsig: SIGILL without a handler
        c.stop(Stop::Exit);
        return;
    }
    c.set_x(0, action.handler);
    c.set_x(1, action.flags & kSigInfo ? 0x1e : 1); // UC_FLAVOR, UC_TRAD
    c.set_x(2, signal);
    c.set_x(3, info);
    c.set_x(4, context);
    c.set_x(5, token_of(thread, context));
    c.set_pstate(0);
    c.set_sp(sp);
    c.set_pc(action.tramp);
}

bool Kernel::signal_return(Cpu& c) {
    // sigreturn(uctx, infostyle, token)
    const uint64_t address = c.x(0);
    const auto fail = [&](int error) {
        c.set_x(0, uint64_t(error));
        c.set_pstate(c.pstate() | 1u << 29);
        return true;
    };
    decltype(Frame::user) user;
    decltype(Frame::machine) machine;
    if (!c.proc.mem.read(address, &user, sizeof user)) return fail(14);
    if (user.context_size != sizeof machine) return fail(22);
    if (!c.proc.mem.read(user.context, &machine, sizeof machine)) return fail(14);
    if (c.x(2) != token_of(c.thread, address)) return fail(22);
    c.thread.signal_stack.flags = user.on_stack & 1 ? c.thread.signal_stack.flags | 1u : c.thread.signal_stack.flags & ~1u;
    {
        std::lock_guard lock(mutex_);
        c.thread.sigmask = user.mask & ~kCannotMask;
    }
    c.set_state(machine.registers, machine.vectors);
    if (c.thread.deliverable_signals()) c.request_suspend();
    return true;
}
}
