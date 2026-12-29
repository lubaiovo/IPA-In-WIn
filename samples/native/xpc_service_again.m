// Asks an XPC service of the system, waits until it has ended by itself for want of work, and asks again: launchd starts
// it for the next message. com.apple.datamigrator answers DataMigration's questions and leaves when nobody is connected.
// Linked with Social, which brings DataMigration: launchd is told of the services of the frameworks that are there.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>

void *xpc_connection_create(const char *name, void *queue);
void xpc_connection_set_event_handler(void *connection, void (^handler)(void *));
void xpc_connection_resume(void *connection);
void xpc_connection_cancel(void *connection);

enum { kProcesses = 64 };

static bool alive(int i) { return !kill(getpid() + 1 + i, 0) || errno != ESRCH; }

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int (*disposition)(void) = dlsym(RTLD_DEFAULT, "DMGetUserDataDisposition");
    if (!disposition) { printf("SERVICE no DMGetUserDataDisposition\n"); return 1; }
    // libxpc tells launchd of those services with the first connection of this kind.
    void *first = xpc_connection_create("com.apple.datamigrator", NULL);
    xpc_connection_set_event_handler(first, ^(void *event) { (void)event; });
    xpc_connection_resume(first);
    xpc_connection_cancel(first);
    for (int ask = 1; ask <= 3; ++ask) {
        const CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
        int answer;
        @autoreleasepool { answer = disposition(); }
        printf("SERVICE ask %d answer %d in %.2f s\n", ask, answer, CFAbsoluteTimeGetCurrent() - start);
        if (ask == 3) break;
        bool seen[kProcesses];
        for (int i = 0; i < kProcesses; ++i) seen[i] = alive(i);
        int gone = -1;
        for (int wait = 0; gone < 0; ++wait) {
            if (wait == 600) { printf("SERVICE does not end\n"); return 2; }
            usleep(100000);
            for (int i = 0; i < kProcesses; ++i) if (seen[i] && !alive(i)) gone = i;
        }
        printf("SERVICE process %d gone after %.1f s\n", getpid() + 1 + gone, CFAbsoluteTimeGetCurrent() - start);
    }
    printf("SERVICE done\n");
    return 0;
}
