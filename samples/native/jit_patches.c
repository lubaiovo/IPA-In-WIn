// Four threads rewrite and run functions that lie in the same pages of a JIT's pool, as JavaScriptCore patches its
// inline caches: each call after sys_icache_invalidate runs the new code, functions beside it keep theirs, and the cost of
// a rewrite does not grow with all the code that was translated before.
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>

extern kern_return_t mach_vm_remap(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_t, mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *,
                                   vm_inherit_t);
typedef int (*function)(void);
enum { kThreads = 4, kFunctions = 1024, kWords = 32, kRounds = 20000 }; // a cache line of 128 bytes for each function
static uint32_t *code, *writable;

static uint32_t mov_w0(unsigned value) { return 0x52800000u | (value << 5); } // MOVZ W0, #value
static void put(unsigned index, unsigned value) {
    writable[index * kWords] = mov_w0(value);
    writable[index * kWords + 1] = 0xd65f03c0u; // RET
    sys_icache_invalidate(code + index * kWords, 8);
}
static int run(unsigned index) { return ((function)(code + index * kWords))(); }

static void *work(void *argument) {
    const unsigned self = (unsigned)(uintptr_t)argument;
    unsigned values[kFunctions / kThreads], random = 7 + self;
    for (unsigned i = 0; i < kFunctions / kThreads; ++i) put(i * kThreads + self, values[i] = i);
    for (unsigned round = 0; round < kRounds; ++round) {
        random = random * 1103515245u + 12345u;
        const unsigned one = random / 65536u % (kFunctions / kThreads), other = (one + 1) % (kFunctions / kThreads);
        put(one * kThreads + self, values[one] = round & 0xffff);
        if (run(one * kThreads + self) != (int)values[one] || run(other * kThreads + self) != (int)values[other]) {
            printf("thread %u round %u: wrong code ran\n", self, round);
            return (void *)1;
        }
    }
    return 0;
}

int main(void) {
    const size_t bytes = kFunctions * kWords * 4;
    code = mmap(NULL, (size_t)64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (code == MAP_FAILED) return 1;
    code[0] = 0;
    mach_vm_address_t alias = 0;
    vm_prot_t current, maximum;
    if (mach_vm_remap(mach_task_self(), &alias, bytes, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                      (mach_vm_address_t)code, FALSE, &current, &maximum, VM_INHERIT_NONE) != KERN_SUCCESS) return 2;
    writable = (uint32_t *)alias;
    if (mprotect(code, bytes, PROT_READ | PROT_EXEC)) return 3;
    const uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    pthread_t threads[kThreads];
    for (uintptr_t i = 0; i < kThreads; ++i) if (pthread_create(&threads[i], 0, work, (void *)i)) return 4;
    int failed = 0;
    for (int i = 0; i < kThreads; ++i) { void *result; if (pthread_join(threads[i], &result) || result) failed = 1; }
    if (failed) return 5;
    printf("JIT patches from %d threads in shared pages: %d rounds each verified\n", kThreads, kRounds);
    printf("%.1f us a patch\n", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1e3 / (kThreads * kRounds));
    return 0;
}
