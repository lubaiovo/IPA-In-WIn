// 21D61 libxpc xpc_pipe_create_from_port, xpc_pipe_routine. A received
// message other than 0x20000000 maps to EIO (0x1f1f4c48c, 0x1f1f4c504).
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>

extern void *xpc_dictionary_create(const char *const *, const void *const *, size_t);
extern void xpc_dictionary_set_uint64(void *, const char *, uint64_t);
extern void xpc_release(void *);

int main(void) {
    void *(*create)(mach_port_t, uint64_t) = dlsym(RTLD_DEFAULT, "xpc_pipe_create_from_port");
    int (*call)(void *, void *, void **) = dlsym(RTLD_DEFAULT, "xpc_pipe_routine");
    mach_port_t bootstrap;
    if (!create || !call || task_get_bootstrap_port(mach_task_self(), &bootstrap)) return 1;
    void *pipe = create(bootstrap, 0);
    if (!pipe) return 2;
    for (int i = 0; i < 3; ++i) {
        void *request = xpc_dictionary_create(NULL, NULL, 0), *reply = NULL;
        xpc_dictionary_set_uint64(request, "sequence", i);
        if (i != 0) xpc_dictionary_set_uint64(request, "subsystem", i == 1 ? 1 : 12);
        if (i != 1) xpc_dictionary_set_uint64(request, "routine", 206);
        int result = call(pipe, request, &reply);
        xpc_release(request);
        if (result != EIO || reply) return 3 + i;
    }
    xpc_release(pipe);
    puts("launchd demux: missing subsystem, missing routine, invalid subsystem all EIO without reply");
    return 0;
}
