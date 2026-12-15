// xnu-10002.81.5 vm_map.c vm_map_remap_extract / vm_map_remap_range_allocate.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
extern kern_return_t mach_vm_remap(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_t, mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t, vm_prot_t, vm_prot_t, vm_inherit_t);
extern kern_return_t mach_vm_protect(mach_port_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"shared overwrite line %d: %s\n",__LINE__,#x); return 1; } } while (0)
#define BYTE(x) (*(volatile unsigned char *)(x))
#define REMAP(to,from,n,mask,flags) mach_vm_remap(task,&(to),n,mask,flags,task,from,FALSE,&cur,&max,VM_INHERIT_NONE)
extern int first(void), second(void);
__asm__(".text\n.p2align 14\n.globl _first\n_first: mov w0,#35\nret\n"
        ".p2align 14\n.globl _second\n_second: mov w0,#81\nret\n");
static atomic_int started, done;
static void *reader(void *arg) {
    do {
        unsigned char v = BYTE(arg);
        atomic_store(&started,1);
        if (v != 42 && v != 43) return (void *)1;
    } while (!atomic_load(&done));
    return NULL;
}
int main(void) {
    mach_port_t task = mach_task_self();
    size_t p = getpagesize();
    int cur, max, over = VM_FLAGS_OVERWRITE, rw = VM_PROT_DEFAULT;
    mach_vm_address_t s = (uintptr_t)mmap(NULL,4*p,rw,MAP_ANON|MAP_PRIVATE,-1,0);
    mach_vm_address_t d = (uintptr_t)mmap(NULL,5*p,rw,MAP_ANON|MAP_PRIVATE,-1,0);
    CHECK(s != (uintptr_t)MAP_FAILED && d != (uintptr_t)MAP_FAILED);
    BYTE(s) = 42; BYTE(s+p) = 43; BYTE(s+2*p) = 44;
    BYTE(d) = 10; BYTE(d+p) = 11; BYTE(d+4*p) = 14;
    CHECK(!mach_vm_protect(task,s+2*p,p,TRUE,VM_PROT_READ));
    CHECK(!munmap((void *)(d+2*p),p) && !mprotect((void *)(d+3*p),p,PROT_READ));
    mach_vm_address_t t = d+p+7;
    CHECK(!REMAP(t,s+17,2*p,0,over));
    CHECK(t == d+p+17 && cur == VM_PROT_READ && max == VM_PROT_READ);
    t -= 17;
    CHECK(BYTE(d) == 10 && BYTE(d+4*p) == 14 && BYTE(t) == 42 && BYTE(t+p) == 43 && BYTE(t+2*p) == 44);
    BYTE(t+p+19) = 98; BYTE(s+20) = 99;
    CHECK(BYTE(s+p+19) == 98 && BYTE(t+20) == 99);
    CHECK(mach_vm_protect(task,t+2*p,p,FALSE,rw) == KERN_PROTECTION_FAILURE);
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    vm_address_t at = t; vm_size_t extent = 0; mach_port_t object = 0;
    CHECK(!vm_region_64(task,&at,&extent,VM_REGION_BASIC_INFO_64,(vm_region_info_t)&info,&count,&object));
    CHECK(at == t && info.inheritance == VM_INHERIT_NONE && info.protection == rw && info.shared);
    CHECK(REMAP(t,s+p,p,0,VM_FLAGS_FIXED) == KERN_NO_SPACE && BYTE(t) == 42);
    CHECK(REMAP(t,s+p,p,~(mach_vm_offset_t)0,over) == KERN_NO_SPACE && BYTE(t) == 42);
    CHECK(REMAP(t,~(mach_vm_address_t)0,p,0,over) == KERN_INVALID_ARGUMENT && BYTE(t) == 42);
    CHECK(!munmap((void *)(s+3*p),p));
    CHECK(REMAP(t,s,4*p,0,over) == KERN_INVALID_ADDRESS && BYTE(t) == 42);
    mach_vm_address_t other = t;
    CHECK(!REMAP(other,t,2*p,4*p-1,VM_FLAGS_ANYWHERE|over));
    CHECK(other != t && !(other%(4*p)) && BYTE(other) == 42 && BYTE(other+p) == 43);
    pthread_t thread;
    CHECK(!pthread_create(&thread,NULL,reader,(void *)t));
    while (!atomic_load(&started)) sched_yield();
    for (int i=0; i<32; ++i) CHECK(!REMAP(t,s+(i%2)*p,p,0,over));
    atomic_store(&done,1);
    void *result;
    CHECK(!pthread_join(thread,&result) && !result && BYTE(t) == 43 && BYTE(other) == 42);
    // Extract before deleting even if the target overlaps the source.
    mach_vm_address_t overlap = s+p;
    CHECK(!REMAP(overlap,s,2*p,0,over) && BYTE(s+p) == 42 && BYTE(s+2*p) == 43);
    CHECK(!munmap((void *)s,3*p));
    BYTE(other+p) = 61;
    CHECK(BYTE(t) == 61 && BYTE(t+p) == 61 && BYTE(t+2*p) == 44);
    CHECK(!munmap((void *)d,5*p));
    CHECK(BYTE(other) == 42 && BYTE(other+p) == 61);
    mach_vm_address_t code = 0;
    CHECK(!REMAP(code,(uintptr_t)first,p,0,VM_FLAGS_ANYWHERE) && (cur & VM_PROT_EXECUTE));
    int (*volatile call)(void) = (void *)code;
    CHECK(call() == 35);
    CHECK(!REMAP(code,(uintptr_t)second,p,0,over) && call() == 81);
    CHECK(!munmap((void *)code,p));
    // Find an immutable child of the shared region, not an app-specific VA.
    at = (uintptr_t)&puts;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t sub;
    count = VM_REGION_SUBMAP_INFO_COUNT_64;
    CHECK(!vm_region_recurse_64(task,&at,&extent,&depth,(vm_region_recurse_info_t)&sub,&count) && sub.is_submap);
    const vm_address_t end = at+extent;
    for (;;) {
        depth = 1;
        count = VM_REGION_SUBMAP_INFO_COUNT_64;
        CHECK(at < end && !vm_region_recurse_64(task,&at,&extent,&depth,(vm_region_recurse_info_t)&sub,&count));
        if (sub.max_protection == VM_PROT_READ) break;
        at += extent;
    }
    mach_vm_address_t immutable = at;
    CHECK(REMAP(immutable,other,p,0,over) == KERN_PROTECTION_FAILURE);
    // vm_map_remap disposes its zap list: even on KERN_NO_SPACE the
    // ordinary neighbour is gone and the permanent page survives at 0/0.
    mach_vm_address_t mixed = (uintptr_t)mmap(NULL,2*p,rw,MAP_ANON|MAP_PRIVATE,-1,0);
    mach_vm_address_t perm = mixed+p;
    CHECK(!mach_vm_map(task,&perm,p,0,over|VM_FLAGS_PERMANENT,0,0,FALSE,rw,rw,VM_INHERIT_DEFAULT));
    CHECK(REMAP(mixed,other,2*p,0,over) == KERN_NO_SPACE);
    CHECK(!mach_vm_map(task,&mixed,p,0,VM_FLAGS_FIXED,0,0,FALSE,rw,rw,VM_INHERIT_DEFAULT));
    CHECK(mach_vm_protect(task,perm,p,FALSE,VM_PROT_READ) == KERN_PROTECTION_FAILURE);
    CHECK(!munmap((void *)other,2*p));
    puts("shared overwrite: holes, offsets, limits, inheritance, overlap, threads, lifetime and code verified");
    return 0;
}
