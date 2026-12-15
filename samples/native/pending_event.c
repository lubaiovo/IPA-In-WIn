// 21D61 libxpc xpc_set_event / xpc_copy_event, on an unpublished stream.
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>

extern void *xpc_dictionary_create(const char *const *, void *const *, size_t);
extern void xpc_dictionary_set_uint64(void *, const char *, uint64_t);
extern uint64_t xpc_dictionary_get_uint64(void *, const char *);
extern void xpc_release(void *);

int main(void) {
    void (*set)(const char *, const char *, void *) = dlsym(RTLD_DEFAULT, "xpc_set_event");
    void *(*copy)(const char *, const char *) = dlsym(RTLD_DEFAULT, "xpc_copy_event");
    const char *stream = "dev.ipaworkbench.pending";
    if (!set || !copy) return 1;
    void *value = xpc_dictionary_create(NULL, NULL, 0);
    for (unsigned i = 1; i <= 2; ++i) {
        xpc_dictionary_set_uint64(value, "version", i);
        set(stream, "update", value);
        set(stream, "update", value);
        void *found = copy(stream, "update");
        if (!found || xpc_dictionary_get_uint64(found, "version") != i) return 2;
        xpc_release(found);
    }
    xpc_release(value);
    set(stream, "update", NULL);
    if (copy(stream, "update")) return 3;
    puts("pending event: register, copy, replace and remove verified");
    return 0;
}
