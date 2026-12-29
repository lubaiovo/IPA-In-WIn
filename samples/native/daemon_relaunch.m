// launchd keeps a LaunchDaemon's MachServices while the job is not running
// and starts the job again when a request arrives on one of them
// (launchd.plist(5), MachServices). Kill the preferences daemon through
// launchd (routine 812, as xpc_connection_kill does), then ask it for a
// preferences domain this process has never read: only a new cfprefsd can
// answer that.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <mach/mach.h>
#include <errno.h>
#include <signal.h>
#include <notify.h>
#include <pthread.h>
#include <string.h>

extern int proc_pidpath(pid_t, void *, uint32_t);

// The local iOS SDK exports libxpc through libSystem but omits xpc/xpc.h.
typedef struct _xpc_object_s *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *);
extern void xpc_release(xpc_object_t);

static int signal_job(const char *name, int64_t signal) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return -1;
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_uint64(request, "type", 5);
    xpc_dictionary_set_uint64(request, "handle", getpid());
    xpc_dictionary_set_string(request, "name", name);
    xpc_dictionary_set_int64(request, "signal", signal);
    int result = call(812, request, &reply);
    if (reply) xpc_release(reply);
    xpc_release(request);
    return result;
}

// Find the actual job in this test domain, including after a relaunch.
static pid_t wait_for_job(const char *program, pid_t after) {
    char path[4096];
    for (int i = 0; i < 1600; ++i) {
        for (pid_t pid = after + 1; pid <= getpid() + 32; ++pid)
            if (proc_pidpath(pid, path, sizeof path) > 0 && !strcmp(strrchr(path, '/') ?: "", program)) return pid;
        usleep(10000);
    }
    return -1;
}

static int lookup(const char *name, int routine, unsigned flags, mach_port_t *port) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    mach_port_t (*extract)(xpc_object_t, const char *) = dlsym(RTLD_DEFAULT, "_xpc_dictionary_extract_mach_send");
    if (!call || !extract) return -1;
    xpc_object_t req = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_uint64(req, "type", 7);
    xpc_dictionary_set_uint64(req, "handle", 0);
    if (routine == 804) xpc_dictionary_set_uint64(req, "lookup-handle", 0);
    xpc_dictionary_set_uint64(req, "flags", flags);
    xpc_dictionary_set_string(req, "name", name);
    int result = call(routine, req, &reply);
    *port = reply ? extract(reply, "port") : MACH_PORT_NULL;
    if (reply) xpc_release(reply);
    xpc_release(req);
    return result;
}

static int instance(pid_t pid) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_service_routine");
    if (!call) return -1;
    xpc_object_t req = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_int64(req, "pid", pid);
    int result = call(720, req, &reply);
    if (!result && (!reply || xpc_dictionary_get_value(reply, "instance"))) result = -2;
    if (reply) xpc_release(reply);
    xpc_release(req);
    return result;
}

// Once Intents has requested the vocabulary endpoint, notifyd publishes
// the matching events in assistantd's LaunchEvents dictionary.
static int assistant_event(void) {
    int token;
    mach_port_t port = 0;
    if (notify_register_check("dev.ipaworkbench.events", &token)) return 19;
    if (lookup("com.apple.siri.vocabularyupdates", 804, 0, &port) || !MACH_PORT_VALID(port)) return 20;
    mach_port_deallocate(mach_task_self(), port);
    sleep(3);
    if (notify_post("com.apple.voicetrigger.EarlyDetect")) return 21;
    sleep(6);
    uint64_t state = 0;
    if (notify_set_state(token, 419) || notify_get_state(token, &state) || state != 419) return 22;
    notify_cancel(token);
    puts("publisher still running after EarlyDetect");
    return 0;
}

struct request {
    pthread_mutex_t *gate;
    mach_port_t port;
    int result;
};

static void *query(void *arg) {
    struct request *r = arg;
    pthread_mutex_lock(r->gate);
    pthread_mutex_unlock(r->gate);
    r->result = lookup("com.apple.cfprefsd.daemon", 804, 0, &r->port);
    return NULL;
}

static int concurrent(void) {
    pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
    struct request a = {&gate}, b = {&gate};
    pthread_t thread;
    pthread_mutex_lock(&gate);
    if (pthread_create(&thread, NULL, query, &a)) return 23;
    pthread_mutex_unlock(&gate);
    query(&b);
    pthread_join(thread, NULL);
    pthread_mutex_destroy(&gate);
    if (a.result || b.result || !MACH_PORT_VALID(a.port) || a.port != b.port) return 24;
    mach_port_deallocate(mach_task_self(), a.port);
    mach_port_deallocate(mach_task_self(), b.port);
    puts("daemon concurrent verified");
    return 0;
}

static int exercise(const char *mode) {
    if (!strcmp(mode, "owner")) {
        const char *name = "com.apple.coremedia.mediaparserd.formatreader.xpc";
        mach_port_t port = 0;
        if (lookup(name, 804, 0x180, &port) != EPERM || port) return 30;
        char path[4096];
        for (pid_t p = getpid() + 1; p <= getpid() + 32; ++p)
            if (proc_pidpath(p, path, sizeof path) > 0 && !strcmp(strrchr(path, '/') ?: "", "/mediaparserd")) return 31;
        if (lookup(name, 804, 0, &port) || !MACH_PORT_VALID(port)) return 32;
        mach_port_deallocate(mach_task_self(), port);
        puts("daemon owner verified");
        return 0;
    }
    if (!strcmp(mode, "assistant")) return assistant_event();
    if (!strcmp(mode, "concurrent")) return concurrent();
    const bool parser = !strcmp(mode, "throttle");
    const char *name = parser ? "com.apple.coremedia.mediaparserd.formatreader.xpc" : "com.apple.cfprefsd.daemon";
    mach_port_t first = 0, other = 0;
    if (lookup(name, 804, 0, &first) || !MACH_PORT_VALID(first)) return 3;
    if (!strcmp(mode, "bootstrap")) {
        if (lookup(name, 207, 0x200, &other) || other != first) return 4;
    } else if (!strcmp(mode, "attribute")) {
        if (lookup(name, 804, 0x80, &other) != ESRCH || other) return 5;
        if (lookup(name, 804, 0x280, &other) || other != first) return 6;
    } else {
        const char *program = parser ? "/mediaparserd" : "/cfprefsd";
        pid_t pid = wait_for_job(program, getpid());
        if (pid <= 0) return 7;
        if (!strcmp(mode, "instance")) {
            if (instance(pid) || instance(getpid() + 10000) != 113) return 8;
        } else if (!strcmp(mode, "signal")) {
            if (signal_job(name, SIGTERM)) return 9;
            if (wait_for_job(program, pid) <= pid) return 10;
        } else if (parser) {
            for (int i = 0; i < 2; ++i) {
                if (signal_job(name, SIGKILL)) return 11;
                pid = wait_for_job(program, pid);
                if (pid <= 0) return 12;
            }
        } else return 13;
    }
    if (other) mach_port_deallocate(mach_task_self(), other);
    mach_port_deallocate(mach_task_self(), first);
    printf("daemon %s verified\n", mode);
    return 0;
}

int main(int argc, char **argv) {
    // In a two-task test the first requester exits normally. The second
    // task must still get a replacement for a system job on this device.
    const char *service = "com.apple.coremedia.mediaparserd.formatreader.xpc";
    if (argc == 2 && !strcmp(argv[1], "first-client")) {
        mach_port_t port = 0;
        if (lookup(service, 804, 0, &port) || !MACH_PORT_VALID(port)) return 14;
        puts("first client finished");
        return 0;
    }
#ifdef SECOND_CLIENT
    pid_t pid = wait_for_job("/mediaparserd", getpid());
    if (pid <= 0) return 15;
    // The runner creates the server immediately before this client.
    for (int i = 0; i < 500 && !kill(getpid() - 1, 0); ++i) usleep(10000);
    if (!kill(getpid() - 1, 0) || errno != ESRCH) return 16;
    // A crash also needs the exit transition after the first client leaves.
    if (signal_job(service, getenv("SECOND_CRASH") ? SIGABRT : SIGKILL)) return 17;
    if (wait_for_job("/mediaparserd", pid) <= pid) return 18;
    puts("second client recovered");
    return 0;
#endif
    if (argc == 2) return exercise(argv[1]);
    @autoreleasepool {
        NSUserDefaults *first = [[NSUserDefaults alloc] initWithSuiteName:@"com.example.relaunch.first"];
        [first setInteger:7 forKey:@"value"];
        [first synchronize];
        printf("first domain written: %ld\n", (long)[first integerForKey:@"value"]);
        int killed = signal_job("com.apple.cfprefsd.daemon", 9);
        printf("cfprefsd killed: %d\n", killed);
        if (killed) return 2;
        // A second kill finds no live process (21D61 launchd returns ESRCH
        // for a job without a PID) until the job is started again.
        for (int i = 0; i < 2000 && signal_job("com.apple.cfprefsd.daemon", 9) != 3; ++i) usleep(1000);
        NSUserDefaults *fresh = [[NSUserDefaults alloc] initWithSuiteName:@"com.example.relaunch.fresh"];
        id missing = [fresh objectForKey:@"value"];
        [fresh setInteger:9 forKey:@"value"];
        [fresh synchronize];
        printf("fresh domain after relaunch: %s then %ld\n", missing ? "set" : "empty", (long)[fresh integerForKey:@"value"]);
    }
    return 0;
}
