// 21D61 libxpc _libxpc_initializer: XPC_FLAGS=19 (hex) enables activity
// tracking. An outstanding transaction must defer exit until the last end.
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
    int (*track)(pid_t, uint32_t) = dlsym(RTLD_DEFAULT, "proc_track_dirty");
    int (*clear)(pid_t, uint32_t) = dlsym(RTLD_DEFAULT, "proc_clear_dirty");
    int (*dirty)(pid_t, uint32_t *) = dlsym(RTLD_DEFAULT, "proc_get_dirty");
    void (*begin)(void) = dlsym(RTLD_DEFAULT, "xpc_transaction_begin");
    void (*end)(void) = dlsym(RTLD_DEFAULT, "xpc_transaction_end");
    void (*exit_clean)(void) = dlsym(RTLD_DEFAULT, "xpc_transaction_exit_clean");
    if (!track || !clear || !dirty || !begin || !end || !exit_clean) return 1;
    // XNU bsd/sys/proc_info.h: TRACKED | ALLOWS_IDLE_EXIT, then IS_DIRTY.
    uint32_t flags;
    if (dirty(getpid(), &flags) || flags != 3) return 2;
    // kern_memorystatus.c: DEFER and DEFER_ALWAYS conflict. A subsequent
    // TRACK | LAUNCH_IN_PROGRESS preserves idle exit, as does clearing it.
    if (track(getpid(), 1 | 2 | 4 | 16) != EINVAL || track(getpid(), 1 | 8) ||
        dirty(getpid(), &flags) || flags != 11 || clear(getpid(), 4 | 8) ||
        dirty(getpid(), &flags) || flags != 3) return 5;
    begin();
    begin();
    exit_clean();
    end();
    if (dirty(getpid(), &flags) || flags != 7) return 3;
    puts("exit deferred to last transaction");
    fflush(stdout);
    end();
    return 4;
}
