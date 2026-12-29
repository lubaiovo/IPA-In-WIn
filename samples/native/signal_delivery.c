// xnu-10002.81.5 bsd/kern/kern_sig.c: directed and process signals,
// sigsuspend, __sigwait, clear_procsiglist and NOTE_SIGNAL.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/ucontext.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { printf("FAIL %d: %s errno=%d\n", __LINE__, #expr, errno); fflush(stdout); return 1; } } while (0)
extern int __sigsuspend_nocancel(sigset_t);
static atomic_int entered, calls, error;
static pthread_t expected;
static mach_port_t inbox;
static const sigset_t one = sigmask(SIGUSR1), two = sigmask(SIGUSR2);
enum { Busy, Returns, Held, Receive, Suspend, Process, Wait, WaitNoCancel };

static int wait_nocancel(const sigset_t* set, int* result) {
    // syscalls.master 422, no syscall stub.
    register uintptr_t x0 asm("x0") = (uintptr_t)set, x1 asm("x1") = (uintptr_t)result, x16 asm("x16") = 422;
    asm volatile("svc #0x80" : "+r"(x0) : "r"(x1), "r"(x16) : "cc", "memory");
    return (int)x0;
}

static void handler(int sig, siginfo_t* info, void* context) {
    int saved = errno;
    ucontext_t* state = context;
    sigset_t mask = 0;
    if (sig != SIGUSR1 || info->si_signo != sig || info->si_code ||
        info->si_status != sig || info->si_pid != getpid() || info->si_uid != getuid() ||
        !pthread_equal(expected, pthread_self()) || !state->uc_mcontext ||
        !__darwin_arm_thread_state64_get_pc(state->uc_mcontext->__ss) ||
        pthread_sigmask(SIG_BLOCK, NULL, &mask) || (mask & (one|two)) != (one|two))
        atomic_store(&error, 1);
    atomic_fetch_add(&calls, 1);
    errno = saved;
}

// Warm the return link, then fill every prediction with that link. The
// final RET keeps returning to itself until the directed signal arrives.
extern void busy_returns(atomic_int *, atomic_int *);
__asm__(".text\n.p2align 2\n_busy_returns:\n"
        "mov x9, x30\nmov w2, #1\nmov w3, #0\nb Lbusy1\n"
        "Lbusy1: bl Lbusy3\ncbnz w3, Lbusy2\nmov w3, #1\nmov w2, #64\nb Lbusy1\n"
        "Lbusy2: stlr w3, [x0]\nldar w4, [x1]\ncbnz w4, Lbusy4\nret\n"
        "Lbusy3: subs w2, w2, #1\nb.ne Lbusy1\nret\n"
        "Lbusy4: ret x9\n");

static void* worker(void* arg) {
    const int mode = (int)(intptr_t)arg;
    sigset_t initial = mode == Suspend || mode >= Wait ? one : 0, after;
    expected = pthread_self();
    if (pthread_sigmask(SIG_SETMASK, &initial, NULL)) return (void*)1;
    if (mode == Returns) busy_returns(&entered, &calls);
    else atomic_store(&entered, 1);
    if (mode <= Held) {
        register uint64_t marker asm("x19") = UINT64_C(0x55123456abfe88ff);
        while (!atomic_load(&calls)) asm volatile("" : "+r"(marker));
        if (marker != UINT64_C(0x55123456abfe88ff)) return (void*)2;
    } else if (mode == Receive) {
        struct { mach_msg_header_t h; uint8_t trailer[128]; } msg = {0};
        if (mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_INTERRUPT,
                     0, sizeof msg, inbox, 3000, 0) != MACH_RCV_INTERRUPTED) return (void*)3;
    } else if (mode >= Wait) {
        int s = 0;
        if ((mode == Wait ? sigwait(&one, &s) : wait_nocancel(&one, &s)) || s != SIGUSR1) return (void*)4;
    } else if (__sigsuspend_nocancel(0) != -1 || errno != EINTR) return (void*)5;
    if (pthread_sigmask(SIG_BLOCK, NULL, &after) || after != initial) return (void*)6;
    return NULL;
}

static int waiting(thread_t t) {
    for (int i=0; i<1000; ++i) {
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        if (thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&info, &count)) return 0;
        if (info.run_state == TH_STATE_WAITING) return 1;
        usleep(1000);
    }
    return 0;
}

int main(void) {
    struct sigaction action = {.sa_flags=SA_SIGINFO, .sa_mask=two};
    action.sa_sigaction = handler;
    CHECK(!sigaction(SIGUSR1, &action, NULL));
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &inbox));
    int queue = kqueue();
    struct kevent ev;
    EV_SET(&ev, SIGUSR1, EVFILT_SIGNAL, EV_ADD, 0, 0, 0);
    CHECK(queue >= 0 && !kevent(queue, &ev, 1, NULL, 0, NULL));
    CHECK(!pthread_sigmask(SIG_SETMASK, &one, NULL));
    for (int mode=Busy; mode<=WaitNoCancel; ++mode) {
        pthread_t worker_id;
        atomic_store(&entered, 0);
        atomic_store(&calls, 0);
        CHECK(!pthread_create(&worker_id, NULL, worker, (void*)(intptr_t)mode));
        while (!atomic_load(&entered)) usleep(1000);
        thread_t port = pthread_mach_thread_np(worker_id);
        if (mode >= Receive) CHECK(waiting(port));
        if (mode == Held) CHECK(!thread_suspend(port));
        CHECK(!pthread_kill(worker_id, 0));
        if (mode == Process || mode == Wait) CHECK(!kill(getpid(), SIGUSR1));
        else CHECK(!pthread_kill(worker_id, SIGUSR1));
        if (mode == Held) {
            usleep(10000);
            CHECK(!atomic_load(&calls) && !thread_resume(port));
        }
        void* result;
        CHECK(!pthread_join(worker_id, &result));
        if (result) printf("mode=%d error=%ld\n", mode, (long)result);
        CHECK(!result && !atomic_load(&error) && atomic_load(&calls) == (mode < Wait));
    }
    expected = pthread_self();
    sigset_t pending, after;
    CHECK(!raise(SIGUSR1) && !raise(SIGUSR1) && !sigpending(&pending) && pending == one && !atomic_load(&calls));
    CHECK(!pthread_sigmask(SIG_UNBLOCK, &one, NULL) && atomic_load(&calls) == 1);
    CHECK(!sigpending(&pending) && !pending && !pthread_sigmask(SIG_BLOCK, &one, NULL));
    CHECK(!pthread_kill(expected, SIGUSR1) && __sigsuspend_nocancel(0) == -1 && errno == EINTR);
    CHECK(atomic_load(&calls) == 2 && !pthread_sigmask(SIG_BLOCK, NULL, &after) && after == one);
    int received = 0;
    const sigset_t invalid = sigmask(SIGSTOP) | sigmask(SIGKILL);
    CHECK(wait_nocancel(NULL, &received) == EINVAL && wait_nocancel(&invalid, &received) == EINVAL);
    CHECK(wait_nocancel((void*)1, &received) == EFAULT);
    CHECK(!pthread_kill(expected, SIGUSR1) && wait_nocancel(&one, (void*)1) == EFAULT);
    CHECK(!sigpending(&pending) && !pending);
    CHECK(!pthread_kill(expected, SIGUSR1) && !sigwait(&one, &received) && received == SIGUSR1);
    CHECK(!pthread_kill(expected, SIGUSR1) && !sigpending(&pending) && pending == one);
    CHECK(signal(SIGUSR1, SIG_IGN) != SIG_ERR && !sigpending(&pending) && !pending);
    CHECK(!pthread_kill(expected, SIGUSR1) && !kill(getpid(), SIGUSR1));
    CHECK(!sigpending(&pending) && !pending && !atomic_load(&error) && atomic_load(&calls) == 2);
    struct timespec now = {0};
    CHECK(kevent(queue, NULL, 0, &ev, 1, &now) == 1);
    printf("signal events=%lld\n", (long long)ev.data);
    CHECK(ev.data == 3 && !kevent(queue, NULL, 0, &ev, 1, &now));
    CHECK(!close(queue) && !mach_port_destroy(mach_task_self(), inbox));
    puts("signals busy held receive suspend process wait pending coalesced ignored restored");
    return 0;
}
