// xnu-10002.81.5 osfmk/kern/task.c task_footprint_exceeded and bsd/kern/kern_memorystatus_notify.c
// memorystatus_warn_process: a task above 80 percent of its memory limit is told once, and again only after it was
// below that. The iPhone16,2 limit is 3376 MB.
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static atomic_int told;
static atomic_ulong what;

static int wait_for(int count, double seconds) {
    for (int i = 0; i < seconds * 50 && atomic_load(&told) < count; ++i) usleep(20000);
    return atomic_load(&told);
}

int main(void) {
    const size_t size = 2720ul << 20;
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
        DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL, dispatch_get_global_queue(0, 0));
    dispatch_source_set_event_handler(source, ^{
        atomic_store(&what, dispatch_source_get_data(source));
        atomic_fetch_add(&told, 1);
    });
    dispatch_resume(source);
    if (wait_for(1, 2.5)) return printf("told while small\n"), 1;
    for (int round = 1; round <= 2; ++round) {
        char *memory = mmap(0, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (memory == MAP_FAILED) return printf("mmap\n"), 1;
        if (wait_for(round, 1.5) != round - 1) return printf("told of untouched memory\n"), 1;
        for (size_t at = 0; at < size; at += 1 << 14) memory[at] = 1;
        if (wait_for(round, 4) != round) return printf("round %d: not told\n", round), 1;
        if (atomic_load(&what) != DISPATCH_MEMORYPRESSURE_CRITICAL) return printf("told %#lx\n", atomic_load(&what)), 1;
        if (wait_for(round + 1, 2.5) != round) return printf("round %d: told twice\n", round), 1;
        munmap(memory, size);
        usleep(2500000);
    }
    printf("memory warning passed\n");
    return 0;
}
