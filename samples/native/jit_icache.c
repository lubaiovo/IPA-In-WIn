// Code rewritten through a writable alias runs only after the executable lines
// are invalidated, as a JIT does it: JavaScriptCore writes through a
// mach_vm_remap alias and calls sys_icache_invalidate (IC IVAU on each line).
// This measures the CPU side only; the runner does not model code-signing
// validation of these anonymous pages (real iOS needs the JIT entitlement).
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

// mach/mach_vm.h is not available to iOS sources.
extern kern_return_t mach_vm_remap(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_t, mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *,
                                   vm_inherit_t);

typedef int (*function)(void);

static uint32_t mov_w0(unsigned value) { return 0x52800000u | (value << 5); }  // MOVZ W0, #value
static const uint32_t ret = 0xd65f03c0u;

int main(void) {
    const size_t page = (size_t)getpagesize();
    // A large reservation like JavaScriptCore's executable pool; its code is at the start.
    const size_t pool = (size_t)256 << 20;
    uint32_t *code = mmap(NULL, pool, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (code == MAP_FAILED) return 1;
    // Two functions on different cache lines, and a loop that stays translated.
    code[0] = mov_w0(1);
    code[1] = ret;
    code[64] = mov_w0(10);
    code[65] = ret;
    mach_vm_address_t alias = 0;
    vm_prot_t current, maximum;
    if (mach_vm_remap(mach_task_self(), &alias, page, 0, VM_FLAGS_ANYWHERE, mach_task_self(),
                      (mach_vm_address_t)code, FALSE, &current, &maximum, VM_INHERIT_NONE) != KERN_SUCCESS) return 2;
    if (mprotect(code, page, PROT_READ | PROT_EXEC)) return 3;
    const function first = (function)code, second = (function)(code + 64);
    int sum = 0;
    for (int i = 0; i < 1000; ++i) sum += first() + second();
    if (sum != 11000) return 4;
    uint32_t *writable = (uint32_t *)alias;
    unsigned changed = 0;
    for (unsigned round = 2; round < 50; ++round) {
        writable[0] = mov_w0(round);
        sys_icache_invalidate(code, 8);
        if (first() != (int)round) {
            printf("round %u: old code ran (%d)\n", round, first());
            return 5;
        }
        if (second() != 10) return 6;  // an untouched line keeps its translation
        ++changed;
    }
    // A rewrite that spans both functions, flushed as one range.
    writable[0] = mov_w0(7);
    writable[64] = mov_w0(70);
    sys_icache_invalidate(code, 65 * 4);
    if (first() != 7 || second() != 70) return 7;
    printf("JIT alias rewrites visible after icache invalidation: %u rounds\n", changed);
    return 0;
}
