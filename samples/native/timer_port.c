// A mk_timer port has one message of its own. A timer that goes off again
// before that one has been received sends nothing (xnu mk_timer_create_trap,
// ipc_kmsg_get_from_kernel). Run loops depend on it: they arm the timers of
// modes that nothing runs for as long as the App lives.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern mach_port_name_t mk_timer_create(void);
extern kern_return_t mk_timer_destroy(mach_port_name_t);
extern kern_return_t mk_timer_arm(mach_port_name_t, uint64_t);
extern kern_return_t mk_timer_cancel(mach_port_name_t, uint64_t *);

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

typedef struct { mach_msg_header_t header; uint8_t rest[256]; } Message;

static unsigned queued(mach_port_t port) {
    mach_port_status_t status;
    mach_msg_type_number_t count = MACH_PORT_RECEIVE_STATUS_COUNT;
    if (mach_port_get_attributes(mach_task_self(), port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&status, &count)) return ~0u;
    return status.mps_msgcount;
}

static kern_return_t receive(mach_port_t from, Message *m, unsigned ms) {
    memset(m, 0, sizeof *m);
    return mach_msg(&m->header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof *m, from, ms, MACH_PORT_NULL);
}

static int fire(mach_port_t port, int times) {
    for (int i = 0; i < times; ++i) {
        CHECK(!mk_timer_arm(port, mach_absolute_time()));
        uint64_t left = 1;
        for (int wait = 0; wait < 2000 && left; ++wait) { // until it has gone off: a cancel then finds nothing
            usleep(500);
            CHECK(!mk_timer_cancel(port, &left));
            if (left) CHECK(!mk_timer_arm(port, mach_absolute_time()));
        }
        CHECK(!left);
    }
    return 0;
}

int main(void) {
    Message m;
    const mach_port_t timer = mk_timer_create(), other = mk_timer_create();
    mach_port_t set = 0;
    CHECK(timer && other);
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set));
    CHECK(!mach_port_insert_member(mach_task_self(), timer, set));
    CHECK(!mach_port_insert_member(mach_task_self(), other, set));
    CHECK(queued(timer) == 0);

    CHECK(!fire(timer, 40));
    CHECK(queued(timer) == 1);
    CHECK(queued(other) == 0);
    CHECK(!fire(other, 3)); // each port has its own
    CHECK(queued(other) == 1 && queued(timer) == 1);

    unsigned got = 0;
    while (!receive(set, &m, 50)) {
        CHECK(m.header.msgh_id == 0 && m.header.msgh_size == 48);
        CHECK(m.header.msgh_local_port == timer || m.header.msgh_local_port == other);
        got |= m.header.msgh_local_port == timer ? 1 : 2;
    }
    CHECK(got == 3);
    CHECK(queued(timer) == 0 && queued(other) == 0);

    for (int i = 0; i < 5; ++i) { // once received, it can go out again
        CHECK(!fire(timer, 2));
        CHECK(!receive(timer, &m, 1000));
        CHECK(receive(timer, &m, 0) == MACH_RCV_TIMED_OUT);
    }

    // Received while it is armed for later: that one still comes.
    CHECK(!fire(timer, 1));
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    CHECK(!mk_timer_arm(timer, mach_absolute_time() + 50000000ull * base.denom / base.numer));
    CHECK(!receive(timer, &m, 0));
    CHECK(!receive(timer, &m, 5000));

    // A deadline before the one that everything waits for is noticed at once,
    // whatever was armed, moved back or cancelled before it.
    const uint64_t millisecond = 1000000ull * base.denom / base.numer;
    for (int i = 0; i < 60; ++i) {
        const uint64_t now = mach_absolute_time();
        CHECK(!mk_timer_arm(other, now + 20000 * millisecond));
        if (i % 3 == 1) CHECK(!mk_timer_arm(timer, now + 10000 * millisecond));
        if (i % 3 == 2) CHECK(!mk_timer_cancel(other, 0));
        usleep(i % 5 * 700);
        const uint64_t start = mach_absolute_time(), due = start + (i % 4) * millisecond;
        CHECK(!mk_timer_arm(timer, due));
        CHECK(!receive(timer, &m, 5000));
        const uint64_t end = mach_absolute_time();
        CHECK(end >= due && end - due < 2000 * millisecond);
        CHECK(receive(other, &m, 0) == MACH_RCV_TIMED_OUT);
    }
    // One that is moved to later does not go off at its first deadline.
    CHECK(!mk_timer_arm(timer, mach_absolute_time() + 20 * millisecond));
    CHECK(!mk_timer_arm(timer, mach_absolute_time() + 200 * millisecond));
    CHECK(receive(timer, &m, 100) == MACH_RCV_TIMED_OUT);
    CHECK(!receive(timer, &m, 5000));
    CHECK(!mk_timer_destroy(timer) && !mk_timer_destroy(other));
    puts("timer-port ok");
    return 0;
}
