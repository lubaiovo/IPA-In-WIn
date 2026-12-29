// xnu-10002.81.5 ipc_pset_destroy and ipc_mqueue_receive_results.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { printf("line %d\n", __LINE__); return 1; } } while (0)

static atomic_int entered;
enum { Destroy, Post, Link, Large };
static int mode;
static void *receive(void *arg) {
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } rx = {0};
    atomic_store(&entered, 1);
    int options = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_INTERRUPT;
    if (mode == Large) options |= MACH_RCV_LARGE | MACH_RCV_LARGE_IDENTITY;
    return (void *)(intptr_t)mach_msg(&rx.h, options, 0, mode == Large ? 16 : sizeof rx,
                                     (mach_port_t)(uintptr_t)arg, 3000, 0);
}

static int wait_on_set(int handoff) {
    mach_port_t set, member;
    atomic_store(&entered, 0);
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set));
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &member));
    mode = handoff;
    if (mode != Link) CHECK(!mach_port_insert_member(mach_task_self(), member, set));
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, receive, (void *)(uintptr_t)set));
    int waiting = 0;
    for (int i = 0; i < 1000 && !waiting; ++i) {
        usleep(1000);
        if (!atomic_load(&entered)) continue;
        thread_basic_info_data_t info;
        mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
        CHECK(!thread_info(pthread_mach_thread_np(worker), THREAD_BASIC_INFO, (thread_info_t)&info, &count));
        waiting = info.run_state == TH_STATE_WAITING;
    }
    CHECK(waiting);
    if (handoff) {
        // ipc_mqueue_post hands this to the blocked receiver before
        // the sender starts its own zero-timeout receive in the same trap.
        struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } msg = {
            .h = {.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0), .msgh_remote_port=member}
        };
        int options = MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT;
        if (mode == Link) {
            CHECK(!mach_msg(&msg.h, MACH_SEND_MSG, sizeof msg.h, 0, 0, 0, 0));
            CHECK(!mach_port_insert_member(mach_task_self(), member, set));
            options &= ~MACH_SEND_MSG;
        }
        int kr = mach_msg(&msg.h, options, mode == Link ? 0 : sizeof msg.h, sizeof msg, member, 0, 0);
        printf("competing receive=%#x\n", kr);
        CHECK(kr == (mode == Large ? MACH_MSG_SUCCESS : MACH_RCV_TIMED_OUT));
    }
    CHECK(!mach_port_deallocate(mach_task_self(), set));
    void *result;
    CHECK(!pthread_join(worker, &result));
    printf("destroyed set: blocked=%#x\n", (unsigned)(uintptr_t)result);
    CHECK((intptr_t)result == (mode == Large ? MACH_RCV_TOO_LARGE : handoff ? KERN_SUCCESS : MACH_RCV_PORT_CHANGED));
    CHECK((intptr_t)receive((void *)(uintptr_t)set) == MACH_RCV_INVALID_NAME);
    return 0;
}

// Keep a send right so ipc_right_copyout coalesces the receiver back
// into its old name before the first kqfile scan.
static int move_back(void) {
    mach_port_t task = mach_task_self(), port, carrier;
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &carrier));
    int fd = kqueue();
    struct kevent64_s event = {.ident=port, .filter=EVFILT_MACHPORT, .flags=EV_ADD}, out;
    CHECK(fd >= 0 && !kevent64(fd, &event, 1, NULL, 0, 0, NULL));
    struct {
        mach_msg_header_t h;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t right;
        mach_msg_max_trailer_t trailer;
    } msg = {
        .h = {.msgh_bits=MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
              .msgh_remote_port=carrier},
        .body = {.msgh_descriptor_count=1},
        .right = {.name=port, .disposition=MACH_MSG_TYPE_MOVE_RECEIVE, .type=MACH_MSG_PORT_DESCRIPTOR}
    };
    CHECK(!mach_msg(&msg.h, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                    __builtin_offsetof(typeof(msg), trailer), sizeof msg, carrier, 0, 0));
    CHECK(msg.right.name == port && msg.right.disposition == MACH_MSG_TYPE_PORT_RECEIVE);
    int count = kevent64(fd, NULL, 0, &out, 1, KEVENT_FLAG_IMMEDIATE, NULL);
    printf("moved back: events=%d\n", count);
    CHECK(count == 1 && out.ident == port && (out.flags & EV_EOF));
    CHECK(!kevent64(fd, NULL, 0, &out, 1, KEVENT_FLAG_IMMEDIATE, NULL));
    return close(fd);
}

int main(void) {
    int failed = wait_on_set(Destroy);
    failed |= move_back();
    return wait_on_set(Post) || wait_on_set(Link) || wait_on_set(Large) || failed;
}
