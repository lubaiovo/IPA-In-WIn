// XNU 10002.81.5 thread_act.c thread_abort_safely. Use actual blocking
// syscalls, not a sleep to guess when the target has reached a safe wait.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_switch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <sys/event.h>

extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
static unsigned gate;
static atomic_int entered, finished;
static semaphore_t token;
static mach_port_t inbox;
static int queue;
enum { Deadline, Semaphore, Receive, Ulock, Kevent, Restart, Send, DeliverFirst, Held, SwitchWait, Contention };
static kern_return_t raw_wait(uint64_t deadline) {
    register uint64_t x0 __asm("x0") = deadline, x16 __asm("x16") = -90;
    __asm volatile("svc #0x80" : "+r"(x0) : "r"(x16) : "cc", "memory");
    return (kern_return_t)x0;
}
static int send_message(int id, int timeout) {
    mach_msg_header_t msg = {.msgh_remote_port=inbox, .msgh_id=id, .msgh_size=sizeof msg,
                             .msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0)};
    return mach_msg(&msg, MACH_SEND_MSG|MACH_SEND_TIMEOUT|MACH_SEND_INTERRUPT, sizeof msg, 0, 0, timeout, 0);
}
static int receive(int restart, int timeout) {
    struct { mach_msg_header_t h; uint8_t trailer[128]; } msg = {0};
    int code=mach_msg(&msg.h, MACH_RCV_MSG|MACH_RCV_TIMEOUT|(restart ? 0 : MACH_RCV_INTERRUPT),
                      0, sizeof msg, inbox, timeout, 0);
    return code ? code : msg.h.msgh_id;
}
static void* worker(void* arg) {
    const int mode = (int)(intptr_t)arg;
    int rc = 0;
    struct timespec limit = {4, 0};
    struct kevent out;
    atomic_store(&entered,1);
    switch (mode) {
    case Deadline: rc = raw_wait(UINT64_MAX); break;
    case Semaphore: rc = semaphore_timedwait(token,(mach_timespec_t){4,0}); break;
    case Receive: case Restart: case DeliverFirst: rc = receive(mode==Restart,4000); break;
    case Held: rc = semaphore_timedwait(token,(mach_timespec_t){4,0}); break;
    case Ulock: rc = __ulock_wait(1,&gate,0,4000000)==-1 ? errno : -1; break;
    case Kevent: rc = kevent(queue,NULL,0,&out,1,&limit)==-1 ? errno : -1; break;
    case Send: rc = send_message(88,4000); break;
    case SwitchWait: rc = thread_switch(MACH_PORT_NULL, SWITCH_OPTION_WAIT, 8000); break;
    case Contention: rc = thread_switch(MACH_PORT_NULL, 3, 8000000); break;
    }
    atomic_store(&finished,1);
    if (mode >= SwitchWait && semaphore_signal(token)) return (void*)1;
    if (raw_wait(1)!=KERN_SUCCESS) rc = -2;
    return (void*)(intptr_t)rc;
}
int main(void) {
    if (semaphore_create(mach_task_self(),&token,SYNC_POLICY_FIFO,0) ||
        mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&inbox) ||
        mach_port_insert_right(mach_task_self(),inbox,inbox,MACH_MSG_TYPE_MAKE_SEND) ||
        (queue=kqueue())<0) return 1;
    if (thread_abort_safely(mach_thread_self()) || raw_wait(1)) return 2;
    const int expected[] = {KERN_ABORTED, KERN_ABORTED, MACH_RCV_INTERRUPTED, EINTR, EINTR, 77,
                            MACH_SEND_INTERRUPTED, 89, KERN_ABORTED, KERN_SUCCESS, KERN_SUCCESS};
    for (int mode=Deadline; mode<=Contention; ++mode) {
        if (mode==Send)
            for (int i=0; i<MACH_PORT_QLIMIT_DEFAULT; ++i) if (send_message(100+i,0)) return 3;
        atomic_store(&entered,0);
        atomic_store(&finished,0);
        pthread_t thread;
        if (pthread_create(&thread,NULL,worker,(void*)(intptr_t)mode)) return 4;
        const thread_t target = pthread_mach_thread_np(thread);
        int waiting = 0;
        for (int i=0; i<1000 && !waiting; ++i) {
            usleep(1000);
            if (!atomic_load(&entered)) continue;
            thread_basic_info_data_t info;
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            if (thread_info(target,THREAD_BASIC_INFO,(thread_info_t)&info,&count)) return 5;
            waiting = info.run_state == TH_STATE_WAITING;
        }
        if (!waiting) return 6;
        if ((mode==DeliverFirst || mode==Held) && thread_suspend(target)) return 23;
        if (mode==DeliverFirst && send_message(89,0)) return 24;
        if (thread_abort_safely(target)) return 25;
        // Both thread_switch variants return success even on timeout. Require
        // progress well before that timeout, after observing a blocked trap.
        if (mode>=SwitchWait && semaphore_timedwait(token,(mach_timespec_t){2,0})) return 29;
        if (mode==Receive && send_message(78,0)) return 26;
        if (mode==DeliverFirst || mode==Held) {
            usleep(10000);
            if (atomic_load(&finished) || thread_resume(target)) return 27;
        }
        if (mode==Semaphore && semaphore_signal(token)) return 7;
        if (mode==Restart) {
            usleep(20000);
            if (atomic_load(&finished) || send_message(77,0)) return 8;
        }
        void* result;
        if (pthread_join(thread,&result)) return 9;
        if (mode>=SwitchWait) printf("thread_switch mode=%d returned=%d\n",mode,(int)(intptr_t)result);
        else printf("abort mode=%d returned=%d expected=%d\n",mode,(int)(intptr_t)result,expected[mode]);
        fflush(stdout);
        if ((intptr_t)result != expected[mode]) return 10+mode;
        if (mode==Receive && receive(0,0)!=78) return 28;
        if (mode==Send)
            for (int i=0; i<MACH_PORT_QLIMIT_DEFAULT; ++i) if (receive(0,0)!=100+i) return 21;
        if (mode==Semaphore && (semaphore_timedwait(token,(mach_timespec_t){0,0}) ||
            semaphore_timedwait(token,(mach_timespec_t){0,0})!=KERN_OPERATION_TIMED_OUT)) return 20;
    }
    if (receive(0,0)!=MACH_RCV_TIMED_OUT || close(queue) || semaphore_destroy(mach_task_self(),token) ||
        mach_port_destroy(mach_task_self(),inbox)) return 22;
    puts("safe abort: nine waits, restart, queue, token and suspension preserved");
    return 0;
}
