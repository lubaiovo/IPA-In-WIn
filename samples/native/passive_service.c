// launchd 21D61 804. Lookup must leave the job dormant. The two
// compatible requests must get send rights for the very same port.
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdio.h>
typedef struct _xpc_object_s *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern bool xpc_dictionary_get_bool(xpc_object_t, const char *);
extern void xpc_release(xpc_object_t);

int main(void) {
    int (*routine)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    mach_port_t (*extract)(xpc_object_t, const char *) = dlsym(RTLD_DEFAULT, "_xpc_dictionary_extract_mach_send");
    if (!routine || !extract) return 1;
    mach_port_t first = MACH_PORT_NULL;
    const int flags[] = {0, 0x100, 0x80, 0x200, 0};
    const int expected[] = {ESRCH, EPERM, 0, 0, ESRCH};
    for (int i = 0; i < 5; ++i) {
        xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
        xpc_dictionary_set_uint64(request, "type", 7);
        xpc_dictionary_set_uint64(request, "handle", 0);
        xpc_dictionary_set_uint64(request, "lookup-handle", 0);
        xpc_dictionary_set_uint64(request, "flags", flags[i]);
        xpc_dictionary_set_string(request, "name", "com.apple.spotlight.IndexDelegateAgent");
        int error = routine(804, request, &reply);
        if (error != expected[i]) return 10 + i;
        if (!error) {
            if (!reply || !xpc_dictionary_get_bool(reply, "non-launching")) return 20 + i;
            mach_port_t port = extract(reply, "port");
            if (!MACH_PORT_VALID(port) || (first && first != port)) return 30 + i;
            first = port;
        }
        if (reply) xpc_release(reply);
        xpc_release(request);
    }
    puts("passive endpoint verified");
    return 0;
}
