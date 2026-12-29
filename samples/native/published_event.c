// 21D61: let the real notifyd fetch a new matching subscription, then
// replace and remove it via libxpc routines 400/401. Topics are local
// to this guest kernel and the sample; no device or network involved.
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <notify.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef void *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, xpc_object_t const *, size_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern const char *xpc_dictionary_get_string(xpc_object_t, const char *);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *);
extern void xpc_dictionary_set_value(xpc_object_t, const char *, xpc_object_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern uint64_t xpc_dictionary_get_uint64(xpc_object_t, const char *);
extern void xpc_release(xpc_object_t);

// Same guest launchd routine as daemon_relaunch.m. Exercise a real
// publisher replacement while the subscriber and its token stay alive.
static int restart_publisher(void) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return 1;
    xpc_object_t req = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_uint64(req, "type", 5);
    xpc_dictionary_set_uint64(req, "handle", getpid());
    xpc_dictionary_set_string(req, "name", "com.apple.system.notification_center");
    xpc_dictionary_set_int64(req, "signal", 9);
    int error = call(812, req, &reply);
    if (reply) xpc_release(reply);
    xpc_release(req);
    if (error) return error;
    // The guest launchd job observes its usual throttle interval. Don't
    // post the test event until a new registration has been answered.
    usleep(250000);
    int fresh = -1;
    error = notify_register_check("dev.ipaworkbench.fresh", &fresh);
    if (error) return error;
    int changed = 0;
    if (notify_check(fresh, &changed) || !changed) return 2;
    return notify_cancel(fresh);
}

// Register the same descriptor through the routine that returns its
// token. The subscribing task is not the publisher, even with that token.
static uint64_t check_scope(const char *stream, const char *name, xpc_object_t desc) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return 0;
    xpc_object_t req = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_string(req, "stream", stream);
    xpc_dictionary_set_string(req, "name", name);
    xpc_dictionary_set_value(req, "descriptor", desc);
    int error = call(400, req, &reply);
    uint64_t token = reply ? xpc_dictionary_get_uint64(reply, "token") : 0;
    if (reply) xpc_release(reply);
    xpc_release(req);
    if (error || !token) return 0;
    for (int i = 0; i < 2; ++i) {
        req = xpc_dictionary_create(NULL, NULL, 0);
        reply = NULL;
        if (!i) {
            xpc_dictionary_set_string(req, "stream", stream);
            xpc_dictionary_set_uint64(req, "token", token);
        } else {
            xpc_dictionary_set_uint64(req, "type", 7);
            xpc_dictionary_set_uint64(req, "handle", 0);
            xpc_dictionary_set_uint64(req, "lookup-handle", token);
            xpc_dictionary_set_uint64(req, "flags", 16);
            xpc_dictionary_set_string(req, "name", stream);
        }
        error = call(i ? 804 : 402, req, &reply);
        int exposed = reply && xpc_dictionary_get_value(reply, i ? "port" : "name");
        if (reply) xpc_release(reply);
        xpc_release(req);
        if (error != ESRCH || exposed) return 0;
    }
    return token;
}

int main(int argc, char **argv) {
    void (*set)(const char *, const char *, xpc_object_t) = dlsym(RTLD_DEFAULT, "xpc_set_event");
    xpc_object_t (*copy)(const char *, const char *) = dlsym(RTLD_DEFAULT, "xpc_copy_event");
    const char *stream = "com.apple.notifyd.matching";
    const char *name = "dev.ipaworkbench.subscription";
    const int restart = argc > 1 && !strcmp(argv[1], "restart");
    const int fire = restart || (argc > 1 && !strcmp(argv[1], "fire"));
    dispatch_semaphore_t received = dispatch_semaphore_create(0);
    if (fire) {
        void (*listen)(const char *, dispatch_queue_t, void (^)(xpc_object_t)) =
            dlsym(RTLD_DEFAULT, "xpc_set_event_stream_handler");
        if (!listen) return 6;
        listen(stream, dispatch_get_global_queue(0, 0), ^(xpc_object_t event) {
            const char *event_name = xpc_dictionary_get_string(event, "XPCEventName");
            if (event_name && !strcmp(event_name, name)) dispatch_semaphore_signal(received);
        });
    }
    int notify_token = -1;
    if (!set || !copy || notify_register_check(name, &notify_token)) return 1;
    if (copy(stream, name)) return 2;
    uint64_t previous = 0;
    for (int i = 0; i < 2; ++i) {
        const char *topic = i ? "dev.ipaworkbench.two" : "dev.ipaworkbench.one";
        xpc_object_t desc = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_string(desc, "Notification", topic);
        set(stream, name, desc);
        set(stream, name, desc);
        uint64_t token = check_scope(stream, name, desc);
        if (!token || token == previous) return 10;
        previous = token;
        xpc_release(desc);
        xpc_object_t current = copy(stream, name);
        const char *value = current ? xpc_dictionary_get_string(current, "Notification") : NULL;
        if (!value || strcmp(value, topic)) return 3;
        xpc_release(current);
        usleep(250000); // allow a separate publisher fetch, checked in the trace
        if (fire) {
            if (i && (notify_post("dev.ipaworkbench.one") ||
                      !dispatch_semaphore_wait(received, dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC)))) return 11;
            // assistantd has an event for this one, and is not running.
            if (!i && (notify_post("com.apple.assistant.app_vocabulary") || usleep(250000))) return 13;
            if (notify_post(topic)) return 7;
            if (dispatch_semaphore_wait(received, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC))) return 8;
            if (restart && !i) {
                int error = restart_publisher();
                printf("publisher restart registration=%d\n", error);
                fflush(stdout);
                if (error) return 12;
                usleep(250000);
                if (notify_post(topic) ||
                    dispatch_semaphore_wait(received, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC))) return 13;
                puts("subscription delivered after publisher restart");
                fflush(stdout);
            }
        }
    }
    set(stream, name, NULL);
    if (copy(stream, name)) return 4;
    usleep(250000);
    if (fire) {
        if (notify_post("dev.ipaworkbench.two") ||
            !dispatch_semaphore_wait(received, dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC))) return 9;
        puts("named subscription delivery and removal verified");
    }
    if (notify_cancel(notify_token)) return 5;
    puts("nonpublisher denied name and endpoint for both tokens");
    puts("notifyd subscriptions: add, repeat, replace and remove verified");
    return 0;
}
