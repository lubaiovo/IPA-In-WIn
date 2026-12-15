// XNU 10002.81.5 arm64/sleh.c handle_svc/handle_mach_*_time_trap:
// signed w16 selects -3/-4; only x0 is replaced, including on arm64.
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct snapshot {
    uint64_t before[30], after[30], value, flags_before, flags_after, sp_before, sp_after;
    uint64_t padding, vectors_before[64], vectors_after[64];
};
#define PAIRS(base) \
    "stp x1,x2,[x0,#" base "+0]\n" "stp x3,x4,[x0,#" base "+16]\n" \
    "stp x5,x6,[x0,#" base "+32]\n" "stp x7,x8,[x0,#" base "+48]\n" \
    "stp x9,x10,[x0,#" base "+64]\n" "stp x11,x12,[x0,#" base "+80]\n" \
    "stp x13,x14,[x0,#" base "+96]\n" "stp x15,x16,[x0,#" base "+112]\n" \
    "stp x17,x18,[x0,#" base "+128]\n" "stp x19,x20,[x0,#" base "+144]\n" \
    "stp x21,x22,[x0,#" base "+160]\n" "stp x23,x24,[x0,#" base "+176]\n" \
    "stp x25,x26,[x0,#" base "+192]\n" "stp x27,x28,[x0,#" base "+208]\n" \
    "stp x29,x30,[x0,#" base "+224]\n"
#define VECTOR(n, base) "str q" #n ",[x0,#" base "+16*" #n "]\n"
#define VECTORS(base) \
    VECTOR(0,base) VECTOR(1,base) VECTOR(2,base) VECTOR(3,base) \
    VECTOR(4,base) VECTOR(5,base) VECTOR(6,base) VECTOR(7,base) \
    VECTOR(8,base) VECTOR(9,base) VECTOR(10,base) VECTOR(11,base) \
    VECTOR(12,base) VECTOR(13,base) VECTOR(14,base) VECTOR(15,base) \
    VECTOR(16,base) VECTOR(17,base) VECTOR(18,base) VECTOR(19,base) \
    VECTOR(20,base) VECTOR(21,base) VECTOR(22,base) VECTOR(23,base) \
    VECTOR(24,base) VECTOR(25,base) VECTOR(26,base) VECTOR(27,base) \
    VECTOR(28,base) VECTOR(29,base) VECTOR(30,base) VECTOR(31,base)

__attribute__((naked,noinline)) static void trap(uint64_t number, struct snapshot *out, uint64_t flags) {
    __asm volatile(
        "sub sp,sp,#128\n"
        "stp x19,x20,[sp,#0]\n stp x21,x22,[sp,#16]\n stp x23,x24,[sp,#32]\n"
        "stp x25,x26,[sp,#48]\n stp x27,x28,[sp,#64]\n stp x29,x30,[sp,#80]\n"
        "str x1,[sp,#96]\n msr nzcv,x2\n mov x16,x0\n mov x0,x1\n"
        "mov x1,#0x1111\n mov x2,#0x2222\n mov x3,#0x3333\n mov x4,#0x4444\n"
        "mov x5,#0x5555\n mov x6,#0x6666\n mov x7,#0x7777\n mov x8,#0x8888\n"
        "mov x9,#0x9999\n mov x10,#0xaaaa\n mov x11,#0xbbbb\n mov x12,#0xcccc\n"
        "mov x13,#0xdddd\n mov x14,#0xeeee\n mov x15,#0xffff\n mov x17,#0x1717\n"
        "mov x19,#0x1919\n mov x20,#0x2020\n mov x21,#0x2121\n mov x22,#0x2222\n"
        "mov x23,#0x2323\n mov x24,#0x2424\n mov x25,#0x2525\n mov x26,#0x2626\n"
        "mov x27,#0x2727\n mov x28,#0x2828\n"
        PAIRS("0") VECTORS("528")
        "mov x1,sp\n str x1,[x0,#504]\n ldr x1,[x0,#0]\n"
        "mrs x0,nzcv\n str x0,[sp,#120]\n mov x0,#0\n svc #0x80\n"
        "str x0,[sp,#112]\n mrs x0,nzcv\n str x0,[sp,#104]\n ldr x0,[sp,#96]\n"
        PAIRS("240") VECTORS("1040")
        "ldr x1,[sp,#112]\n str x1,[x0,#480]\n ldr x1,[sp,#120]\n str x1,[x0,#488]\n"
        "ldr x1,[sp,#104]\n str x1,[x0,#496]\n mov x1,sp\n str x1,[x0,#512]\n"
        "ldp x19,x20,[sp,#0]\n ldp x21,x22,[sp,#16]\n ldp x23,x24,[sp,#32]\n"
        "ldp x25,x26,[sp,#48]\n ldp x27,x28,[sp,#64]\n ldp x29,x30,[sp,#80]\n"
        "add sp,sp,#128\n ret\n");
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t shared_last[2];
static unsigned transfers;
static void *worker(void *unused) {
    (void)unused;
    const uint64_t upper[] = {0, 0xffffffff00000000ULL, 0x1234567800000000ULL, 0x8000000000000000ULL};
    uint64_t last[2] = {0,0};
    struct snapshot s;
    for (unsigned i=0;i<8;++i) for (unsigned k=0;k<2;++k) {
        for (unsigned u=0;u<4;++u) for (unsigned f=0;f<16;++f) {
            uint64_t lo = k ? mach_continuous_time() : mach_absolute_time();
            uint64_t number = upper[u] | (uint32_t)(k ? -4 : -3);
            trap(number, &s, (uint64_t)f<<28);
            uint64_t hi = k ? mach_continuous_time() : mach_absolute_time();
            if (s.value < lo || s.value > hi || s.value < last[k] ||
                s.flags_before != (uint64_t)f<<28 || s.flags_after != s.flags_before ||
                s.sp_before != s.sp_after || s.before[15] != number ||
                memcmp(s.before,s.after,sizeof s.before) ||
                memcmp(s.vectors_before,s.vectors_after,sizeof s.vectors_before)) {
                fprintf(stderr,"time trap mismatch kind=%u upper=%u flags=%u lo=%llu value=%llu hi=%llu\n",
                        k,u,f,lo,s.value,hi);
                return (void*)1;
            }
            last[k] = s.value;
        }
        // A mutex handoff makes the cross-thread time ordering observable.
        pthread_mutex_lock(&lock);
        trap((uint32_t)(k ? -4 : -3), &s, 0x60000000);
        if (s.value < shared_last[k]) { pthread_mutex_unlock(&lock); return (void*)2; }
        shared_last[k] = s.value;
        ++transfers;
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

struct call_result { uint64_t value, flags, selector; };
static struct call_result call(uint64_t number, uint64_t value, uint64_t arg3) {
    register uint64_t x0 __asm("x0") = value;
    register uint64_t x3 __asm("x3") = arg3;
    register uint64_t x16 __asm("x16") = number;
    uint64_t flags;
    __asm volatile("mov %0,#0x60000000\n msr nzcv,%0\n svc #0x80\n mrs %0,nzcv"
        : "=&r"(flags), "+r"(x0), "+r"(x3), "+r"(x16) : : "memory", "cc");
    return (struct call_result){x0,flags,x16};
}

int main(int argc, char **argv) {
    if (argc > 1) {
        if (!strcmp(argv[1],"selectors")) {
            const uint64_t upper[] = {0,0xffffffff00000000ULL,0x1234567800000000ULL,0x8000000000000000ULL};
            uint64_t pid = getpid();
            uint64_t tsd = call(0x80000000,0,3).value;
            for (unsigned i=0;i<4;++i) {
                // syscalls.master getpid/close; machine_routines.c platform_syscall 3.
                struct call_result r = call(upper[i]|20,0,0);
                if (r.value != pid || (r.flags & (1u<<29)) || r.selector != (upper[i]|20)) return 7;
                r = call(upper[i]|6,UINT64_MAX,0);
                if (r.value != 9 || !(r.flags & (1u<<29))) return 8;
                r = call(upper[i]|0x80000000,0,3);
                if (r.value != tsd || r.flags != 0x60000000 || r.selector != (upper[i]|0x80000000)) return 9;
            }
            puts("signed w16: BSD results/errors and ARM platform with all upper halves verified"); return 0;
        }
        struct snapshot s;
        // Also exercise an ordinary Mach entry with dirty x16.
        uint64_t number = strtoull(argv[1],0,0);
        if ((int32_t)number == -29) {
            mach_port_t expected = mach_host_self();
            trap(number,&s,0);
            if (s.value != expected) return 4;
            mach_port_deallocate(mach_task_self(),expected);
            mach_port_deallocate(mach_task_self(),(mach_port_t)s.value);
            puts("dirty w16 host trap verified"); return 0;
        }
        trap(number,&s,0);
        fprintf(stderr,"unexpected return %llu\n",s.value); return 5;
    }
    pthread_t threads[4];
    for (unsigned i=0;i<4;++i) if (pthread_create(&threads[i],0,worker,0)) return 2;
    for (unsigned i=0;i<4;++i) { void *r; if (pthread_join(threads[i],&r) || r) return 3; }
    if (transfers != 64) return 6;
    puts("time traps: 64-bit clocks, brackets, monotonic handoffs, registers, NZCV, dirty w16 and four threads verified");
    return 0;
}
