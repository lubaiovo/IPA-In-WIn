// Independent loopback-only probe. Send verified Mach messages while
// dispatch has idle TCP read knotes, then prove real data still wakes each
// source. The timed loop contains no deliberate networking or sleeps.
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int sender, reader;
    dispatch_source_t source;
    unsigned value;
} Pair;
static Pair sockets[64];
static dispatch_semaphore_t done;
static atomic_int failure;
static void read_ready(void *context) {
    Pair *p = context;
    unsigned char v;
    if (recv(p->reader, &v, 1, MSG_DONTWAIT) != 1 || v != p->value+1)
        atomic_store(&failure, 1);
    ++p->value;
    dispatch_semaphore_signal(done);
}
static void cancelled(void *context) {
    dispatch_semaphore_signal(done);
}
static int drain(int n) {
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC);
    for (int i=0; i<n; ++i) if (dispatch_semaphore_wait(done, deadline)) return 1;
    return atomic_load(&failure);
}
static int transfer(int n, unsigned char value) {
    for (int i=0; i<n; ++i) if (send(sockets[i].sender, &value, 1, 0) != 1) return 1;
    if (drain(n)) return 1;
    for (int i=0; i<n; ++i) if (sockets[i].value != value) return 1;
    return 0;
}
int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 16;
    int rounds = argc > 2 ? atoi(argv[2]) : 1000;
    if (n<0 || n>64 || rounds<1 || rounds>1000000) return 1;
    done = dispatch_semaphore_create(0);
    dispatch_queue_t queue = dispatch_queue_create("probe.tcp", DISPATCH_QUEUE_SERIAL);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof addr;
    if (!done || !queue || s<0 || bind(s, (struct sockaddr *)&addr, len) || listen(s, 4) ||
        getsockname(s, (struct sockaddr *)&addr, &len)) return 2;
    for (int i=0; i<n; ++i) {
        Pair *p = sockets+i;
        p->sender = socket(AF_INET, SOCK_STREAM, 0);
        if (p->sender<0 || connect(p->sender, (struct sockaddr *)&addr, len)) return 3;
        if ((p->reader=accept(s, NULL, NULL))<0) return 4;
        p->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, p->reader, 0, queue);
        if (!p->source) return 5;
        dispatch_set_context(p->source, p);
        dispatch_source_set_event_handler_f(p->source, read_ready);
        dispatch_source_set_cancel_handler_f(p->source, cancelled);
        dispatch_resume(p->source);
    }
    if (close(s) || transfer(n, 1)) return 6;
    mach_port_t inbox;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &inbox) ||
        mach_port_insert_right(mach_task_self(), inbox, inbox, MACH_MSG_TYPE_MAKE_SEND)) return 7;
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i=0; i<rounds; ++i) {
        struct { mach_msg_header_t h; char trailer[128]; } msg = {
            .h={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0), .msgh_size=sizeof msg.h,
                .msgh_remote_port=inbox, .msgh_id=500+i}};
        if (mach_msg(&msg.h, MACH_SEND_MSG|MACH_RCV_MSG|MACH_RCV_TIMEOUT, sizeof msg.h, sizeof msg,
                     inbox, 2000, 0) || msg.h.msgh_id != 500+i) return 8;
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    if (mach_port_destroy(mach_task_self(), inbox) || transfer(n, 2)) return 9;
    for (int i=0; i<n; ++i) dispatch_source_cancel(sockets[i].source);
    if (drain(n)) return 10;
    for (int i=0; i<n; ++i) {
        dispatch_release(sockets[i].source);
        if (close(sockets[i].sender) || close(sockets[i].reader)) return 11;
    }
    dispatch_release(queue);
    dispatch_release(done);
    printf("mach=%d sockets=%d reads=%d elapsed_us=%lld\n", rounds, n, 2*n,
           (long long)(b.tv_sec-a.tv_sec)*1000000 + (b.tv_nsec-a.tv_nsec)/1000);
    return 0;
}
