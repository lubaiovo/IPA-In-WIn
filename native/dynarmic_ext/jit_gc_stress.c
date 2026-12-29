// SPDX-License-Identifier: MIT
//
// Guest stress fixture for the shared x64 backend. Run with a small IPA_JIT_CACHE_MB.
// Each writer owns one instruction, but a third thread executes both while they change.
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

extern kern_return_t mach_vm_remap(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_t, mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *,
                                   vm_inherit_t);
#define CHECK(x) do { if (!(x)) { printf("failed at line %d\n", __LINE__); return 1; } } while (0)

enum { rounds = 200000, stride = 32 };
static uint32_t *rx, *rw;
static atomic_uint progress[2], signals, stop, ready, failed;
static int channel[2];

static int run(unsigned i) { return ((int (*)(void))(rx + i * stride))(); }

static void patch(unsigned i, unsigned value) {
    atomic_store_explicit((_Atomic uint32_t *)(rw + i * stride), 0x52800000u | (value << 5), memory_order_release);
    sys_icache_invalidate(rx + i * stride, 4);
}

static void *writer(void *arg) {
    unsigned i = (unsigned)(uintptr_t)arg;
    for (unsigned n = 1; n <= rounds; ++n) {
        unsigned value = (i << 15) | (n & 32767);
        patch(i, value);
        if (run(i) != (int)value) atomic_store(&failed, 1);
        atomic_store(&progress[i], n);
    }
    return NULL;
}

static void handler(int sig) {
    if (sig != SIGUSR1 || run(2) != 12345) atomic_store(&failed, 1);
    atomic_fetch_add(&signals, 1);
}

// Leave guest CALL continuations below the RunCode frame during the read.
__attribute__((noinline)) static unsigned wait_at_depth(unsigned depth) {
    if (depth) {
        unsigned result = wait_at_depth(depth - 1);
        asm volatile("" : "+r"(result)); // Keep the recursive calls at -O2.
        return 1 + result;
    }
    char byte;
    atomic_fetch_add(&ready, 1);
    return read(channel[0], &byte, 1) == 1 && byte == 'x';
}

// The inactive FPCR table must also forget its code pointers on rollover.
static void *waiter(void *arg) {
    (void)arg;
    uint64_t saved;
    asm volatile("mrs %0, fpcr" : "=r"(saved));
    asm volatile("msr fpcr, %0" :: "r"(saved ^ (1ull << 22)) : "memory");
    if (run(4) != 19) atomic_store(&failed, 1);
    asm volatile("msr fpcr, %0" :: "r"(saved) : "memory");
    if (run(2) != 12345) atomic_store(&failed, 1);
    if (wait_at_depth(900) != 901 || run(2) != 12345) atomic_store(&failed, 1);
    asm volatile("msr fpcr, %0" :: "r"(saved ^ (1ull << 22)) : "memory");
    if (run(4) != 23) atomic_store(&failed, 1);
    asm volatile("msr fpcr, %0" :: "r"(saved) : "memory");
    return NULL;
}

static void *reader(void *arg) {
    (void)arg;
    register uint64_t marker asm("x19") = UINT64_C(0x55123456abfe88ff);
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&stop)) {
        asm volatile("" : "+r"(marker));
        if ((unsigned)run(0) >= 32768 || (unsigned)run(1) >> 15 != 1 || run(2) != 12345)
            atomic_store(&failed, 1);
    }
    if (marker != UINT64_C(0x55123456abfe88ff)) atomic_store(&failed, 1);
    return NULL;
}

int main(void) {
    const size_t bytes = 16384;
    rx = mmap(NULL, (size_t)64 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(rx != MAP_FAILED);
    for (unsigned i = 0; i < 3; ++i) {
        rx[i * stride + 1] = 0x14000000u | ((3 - i) * stride - 1); // B to shared RET
    }
    rx[3 * stride] = 0xd65f03c0u;
    rx[4 * stride + 1] = 0xd65f03c0u;
    mach_vm_address_t alias = 0;
    vm_prot_t current, maximum;
    CHECK(!mach_vm_remap(mach_task_self(), &alias, bytes, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                         (mach_vm_address_t)rx, FALSE, &current, &maximum, VM_INHERIT_NONE));
    rw = (uint32_t *)alias;
    CHECK(!mprotect(rx, bytes, PROT_READ | PROT_EXEC));
    patch(0, 0);
    patch(1, 32768);
    patch(2, 12345);
    patch(4, 19);
    CHECK(signal(SIGUSR1, handler) != SIG_ERR);
    pthread_t t, a, b, blocked;
    CHECK(!pipe(channel));
    CHECK(!pthread_create(&blocked, NULL, waiter, NULL));
    CHECK(!pthread_create(&t, NULL, reader, NULL));
    while (atomic_load(&ready) != 2) usleep(100);
    thread_t port = pthread_mach_thread_np(t);
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CHECK(!pthread_create(&a, NULL, writer, NULL));
    CHECK(!pthread_create(&b, NULL, writer, (void *)1));
    for (unsigned n = 0; n < 20; ++n) {
        while (atomic_load(&progress[0]) + atomic_load(&progress[1]) < n * (rounds / 10) + 5000) usleep(500);
        CHECK(!thread_suspend(port));
        CHECK(!pthread_kill(t, SIGUSR1));
        while (atomic_load(&progress[0]) + atomic_load(&progress[1]) < (n + 1) * (rounds / 10)) usleep(500);
        CHECK(atomic_load(&signals) == n);
        CHECK(!thread_resume(port));
        while (atomic_load(&signals) == n) usleep(100);
    }
    CHECK(!pthread_join(a, NULL) && !pthread_join(b, NULL));
    atomic_store(&stop, 1);
    patch(4, 23);
    CHECK(write(channel[1], "x", 1) == 1 && !pthread_join(blocked, NULL));
    CHECK(!close(channel[0]) && !close(channel[1]));
    CHECK(!pthread_join(t, NULL));
    CHECK(!atomic_load(&failed) && atomic_load(&signals) == 20);
    printf("verified %u rewrites, %u held signals, %.3f s\n", 2 * rounds, atomic_load(&signals),
           (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9);
    return 0;
}
