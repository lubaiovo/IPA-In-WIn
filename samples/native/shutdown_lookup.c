// Look up real 21D61 launchd.plist MachServices, without sending them
// any application data. The parent exits as geod is starting; other jobs
// can be torn down before geod completes its own bootstrap lookups.
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);

static int resolve(const char *name) {
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = bootstrap_look_up(bootstrap_port, name, &port);
    if (kr != KERN_SUCCESS || !MACH_PORT_VALID(port)) {
        fprintf(stderr, "lookup %s failed %d\n", name, kr);
        return 1;
    }
    return mach_port_deallocate(mach_task_self(), port) != KERN_SUCCESS;
}

int main(int argc, char **argv) {
    const int ms = argc > 1 ? atoi(argv[1]) : 1000;
    if (ms < 0 || ms > 10000) return 1;
    if (resolve("com.apple.trustd")) return 2;
    if (argc > 2 && resolve("com.apple.nano.nanoregistry.paireddeviceregistry")) return 3;
    usleep(700000);
    if (resolve("com.apple.geod")) return 4;
    usleep(ms * 1000);
    puts("shutdown lookup completed");
    return 0;
}
