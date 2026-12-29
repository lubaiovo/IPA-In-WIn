// proc_pidinfo of another process (xnu-10002.81.5 proc_info.c proc_pidinfo,
// CHECK_SAME_USER): the scene host's pid comes from an XPC reply of its
// RunningBoard service; PROC_PIDTBSDINFO and PROC_PIDT_SHORTBSDINFO must name
// its executable, and a pid that no process has is ESRCH.
// Run as the client App of SceneHost.app.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef void* xpc_object_t;
xpc_object_t xpc_connection_create_mach_service(const char* name, dispatch_queue_t queue, uint64_t flags);
void xpc_connection_set_event_handler(xpc_object_t connection, void (^handler)(xpc_object_t));
void xpc_connection_resume(xpc_object_t connection);
xpc_object_t xpc_dictionary_create(const char* const* keys, const xpc_object_t* values, size_t count);
xpc_object_t xpc_connection_send_message_with_reply_sync(xpc_object_t connection, xpc_object_t message);
pid_t xpc_connection_get_pid(xpc_object_t connection);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void* buffer, int size);

struct bsdinfo {  // struct proc_bsdinfo
    uint32_t flags, status, xstatus, pid, ppid, uid, gid, ruid, rgid, svuid, svgid, reserved;
    char comm[16], name[32];
    uint32_t nfiles, pgid, jobc, tdev, tpgid;
    int32_t nice;
    uint64_t sec, usec;
};
struct shortinfo {  // struct proc_bsdshortinfo
    uint32_t pid, ppid, pgid, status;
    char comm[16];
    uint32_t flags, uid, gid, ruid, rgid, svuid, svgid, reserved;
};

int main(void) {
    xpc_object_t connection = xpc_connection_create_mach_service("com.apple.runningboard", NULL, 0);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) { (void)event; });
    xpc_connection_resume(connection);
    xpc_connection_send_message_with_reply_sync(connection, xpc_dictionary_create(NULL, NULL, 0));
    const pid_t host = xpc_connection_get_pid(connection);
    if (host <= 0 || host == getpid()) {
        printf("no peer pid (%d)\n", host);
        return 1;
    }
    struct bsdinfo full;
    struct shortinfo brief;
    const int full_size = proc_pidinfo(host, 3, 0, &full, sizeof full);
    const int brief_size = proc_pidinfo(host, 13, 0, &brief, sizeof brief);
    const int ok_full = full_size == (int)sizeof full && full.pid == (uint32_t)host && !strcmp(full.comm, "SceneHost") &&
                        !strcmp(full.name, "SceneHost") && full.uid == getuid() && full.nfiles >= 25 && full.sec > 0;
    const int ok_brief = brief_size == (int)sizeof brief && brief.pid == (uint32_t)host && !strcmp(brief.comm, "SceneHost");
    // Another task leads its own process group, which can be signalled.
    const int ok_group = getpgid(host) == host && full.pgid == (uint32_t)host && brief.pgid == (uint32_t)host && !kill(-host, 0) &&
                         !kill(-host, SIGWINCH) && !kill(host, 0);
    errno = 0;
    const int missing = proc_pidinfo(99999, 3, 0, &full, sizeof full);
    const int missing_errno = errno;
    printf("peer %s %s, missing %d errno %d\n", ok_full ? "bsdinfo ok" : "bsdinfo wrong", ok_brief ? "shortinfo ok" : "shortinfo wrong",
           missing, missing_errno);
    if (!ok_group) puts("process group wrong");
    return ok_full && ok_brief && ok_group && missing <= 0 && missing_errno == ESRCH ? 0 : 1;
}
