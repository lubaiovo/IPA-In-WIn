// Several threads look up launchd endpoints at once, some of names that do not
// exist. Every lookup of the existing name has to succeed.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t bootstrap_check_in(mach_port_t, const char *, mach_port_t *);
typedef void *xpc_object_t;
extern void xpc_release(xpc_object_t);
extern xpc_object_t xpc_endpoint_create_bs_named(const char *, uint64_t, uint8_t *);

static _Atomic int failed, found, wrong;
static const char *present;
static int rounds = 1500;

static void *work(void *argument) {
    const long self = (long)argument;
    for (int i = 0; i < rounds; ++i) {
        if (self & 1) {
            mach_port_t port = MACH_PORT_NULL;
            if (bootstrap_look_up(bootstrap_port, "dev.ipaworkbench.absent", &port) != 1102) ++wrong;
        } else {
            uint8_t type = 0;
            xpc_object_t endpoint = xpc_endpoint_create_bs_named(present, 0, &type);
            if (endpoint) { ++found; xpc_release(endpoint); }
            else if (++failed < 5) printf("no endpoint, thread %ld round %d\n", self, i);
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    present = argc > 1 ? argv[1] : "com.apple.system.notification_center";
    pthread_t threads[8];
    for (long i = 0; i < 8; ++i) pthread_create(&threads[i], NULL, work, (void *)i);
    for (int i = 0; i < 8; ++i) pthread_join(threads[i], NULL);
    printf("%s found=%d failed=%d wrong=%d\n", failed || wrong ? "FAIL" : "endpoint-race ok", found, failed, wrong);
    return failed || wrong;
}
