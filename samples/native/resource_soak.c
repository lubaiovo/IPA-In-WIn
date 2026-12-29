// Run one family at a time so process commit and handles have a useful baseline.
#include <arpa/inet.h>
#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

extern mach_port_name_t mk_timer_create(void);
extern kern_return_t mk_timer_destroy(mach_port_name_t);
extern kern_return_t mk_timer_arm(mach_port_name_t, uint64_t);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d errno %d: %s\n", __LINE__, errno, #x); exit(1); } } while (0)

static void *echo(void *p) { return p; }
static void thread(unsigned i) {
    pthread_t t;
    void *result;
    CHECK(!pthread_create(&t, NULL, echo, &i));
    CHECK(!pthread_join(t, &result) && result == &i);
}

static void ipc(unsigned i) {
    mach_port_t p;
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p));
    struct { mach_msg_header_t h; uint8_t trailer[128]; } msg = {
        .h = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
              .msgh_remote_port = p, .msgh_id = i}
    };
    CHECK(!mach_msg(&msg.h, MACH_SEND_MSG, sizeof msg.h, 0, 0, 0, 0));
    if (i & 1) {
        CHECK(!mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, p, 100, 0));
        CHECK(msg.h.msgh_id == (int)i);
    }
    CHECK(!mach_port_destroy(mach_task_self(), p)); // alternate empty and nonempty
    p = mk_timer_create();
    CHECK(p && !mk_timer_arm(p, mach_absolute_time() + 240000000));
    CHECK(!mk_timer_destroy(p));
    int q = kqueue();
    struct kevent e;
    EV_SET(&e, i, EVFILT_TIMER, EV_ADD, 0, 10000, NULL);
    CHECK(q >= 0 && !kevent(q, &e, 1, NULL, 0, NULL));
    CHECK(!close(q));
}

static struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET};
static int listener;
static void tcp(unsigned i) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(s >= 0 && !connect(s, (struct sockaddr *)&addr, sizeof addr));
    int peer = accept(listener, NULL, NULL);
    unsigned char byte = i, got;
    CHECK(peer >= 0 && send(s, &byte, 1, 0) == 1 && recv(peer, &got, 1, 0) == 1 && byte == got);
    // Do not fill the host's ephemeral port range with TIME_WAIT sockets.
    struct linger reset = {1, 0};
    CHECK(!setsockopt(peer, SOL_SOCKET, SO_LINGER, &reset, sizeof reset));
    CHECK(!close(peer) && !close(s));
}

static size_t page;
static void output(unsigned i) {
    static char line[1024];
    memset(line, 'a' + i % 26, sizeof line - 1);
    line[sizeof line - 1] = '\n';
    CHECK(write(1, line, sizeof line) == sizeof line);
}

static void mapping(unsigned i) {
    volatile unsigned *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(p != MAP_FAILED && !*p);
    *p = i;
    CHECK(!mprotect((void *)p, page, PROT_READ) && *p == i);
    CHECK(!munmap((void *)p, page));
}

static char *pool;
static void jit(unsigned i) {
    uint32_t *code = (uint32_t *)(pool + i * page);
    for (unsigned j = 0; j < 2; ++j) {
        unsigned n = (2 * i + j) & 65535;
        code[0] = 0x52800000u | (n << 5); // mov w0, #n
        code[1] = 0xd65f03c0u;            // ret
        CHECK(!mprotect(code, page, PROT_READ | PROT_EXEC));
        sys_icache_invalidate(code, 8);
        CHECK(((unsigned (*)(void))code)() == n);
        CHECK(!mprotect(code, page, PROT_READ | PROT_WRITE));
    }
    CHECK(!munmap(code, page));
}

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
int main(int argc, char **argv) {
    CHECK(argc == 3);
    int rounds = atoi(argv[2]);
    CHECK(rounds > 0 && rounds <= 32768);
    page = getpagesize();
    void (*step)(unsigned) = NULL;
    if (!strcmp(argv[1], "thread")) step = thread;
    if (!strcmp(argv[1], "ipc")) step = ipc;
    if (!strcmp(argv[1], "map")) step = mapping;
    if (!strcmp(argv[1], "log")) step = output;
    if (!strcmp(argv[1], "tcp")) {
        step = tcp;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof addr;
        listener = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(listener >= 0 && !bind(listener, (struct sockaddr *)&addr, len));
        CHECK(!getsockname(listener, (struct sockaddr *)&addr, &len) && !listen(listener, 4));
    }
    const size_t span = 128u << 20;
    void *bulk = NULL;
    if (!strcmp(argv[1], "jit")) {
        step = jit;
        pool = mmap(NULL, page * rounds, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        bulk = mmap(NULL, span, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
        CHECK(pool != MAP_FAILED && bulk != MAP_FAILED);
    }
    CHECK(step);
    for (int i = 0; i < rounds;) {
        int start = i;
        uint64_t from = now();
        for (; i < rounds && i < start + 2000; ++i) step(i);
        double us = (now() - from) / 1e3 / (i - start);
        double scan = 0;
        if (bulk) {
            // Invalidate a disjoint, large range after retiring each batch.
            from = now();
            for (int j = 0; j < 32; ++j) {
                CHECK(!mprotect(bulk, span, PROT_READ | PROT_EXEC));
                CHECK(!mprotect(bulk, span, PROT_READ));
            }
            scan = (now() - from) / 32e3;
        }
        printf("soak %s %d us=%.3f bulk_us=%.3f ppid=%d\n", argv[1], i, us, scan, getppid());
        fflush(stdout);
        usleep(50000); // let the host flush stdout and the observer sample this batch
    }
    if (bulk) CHECK(!munmap(bulk, span));
    if (step == tcp) CHECK(!close(listener));
    return 0;
}
