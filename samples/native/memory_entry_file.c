// xnu-10002.81.5 vm_user.c mach_make_memory_entry_internal, vm_map_enter_mem_object_helper.
#include <mach/mach.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/mman.h>
#include <unistd.h>
extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *, memory_object_offset_t,
                                               vm_prot_t, mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
extern kern_return_t mach_vm_remap(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_t, mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);
extern int proc_pidinfo(int, int, uint64_t, void *, int);
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"file entry line %d: %s\n",__LINE__,#x); return 1; } } while (0)
#define BYTE(x) (*(volatile unsigned char *)(x))
int main(void) {
    const mach_port_t task = mach_task_self();
    const size_t p = getpagesize();
    const int rw = VM_PROT_DEFAULT, data = 0x100000, share = 0x400000, mask = 0x40;
    char name[] = "/var/tmp/vnode-entry-XXXXXX";
    int fd = mkstemp(name);
    CHECK(fd >= 0 && !ftruncate(fd,4*p));
    volatile unsigned char *s = mmap(NULL,3*p,rw,MAP_SHARED,fd,p);
    CHECK(s != MAP_FAILED);
    s[p+19] = 31;
    mach_port_t entry = 0;
    memory_object_size_t n = p;
    CHECK(!mach_make_memory_entry_64(task,&n,(uintptr_t)s+p+19,share|data|mask|rw,&entry,0));
    CHECK(n == 2*p-19);
    mach_vm_address_t a = 0, b = 0;
    CHECK(!mach_vm_map(task,&a,n,0,VM_FLAGS_ANYWHERE|data,entry,0,FALSE,rw,rw,VM_INHERIT_NONE));
    CHECK(a%p == 19 && BYTE(a) == 31);
    CHECK(!mach_vm_map(task,&b,n,0,VM_FLAGS_ANYWHERE|data,entry,0,TRUE,rw,rw,VM_INHERIT_NONE));
    BYTE(a) = 32;
    unsigned char c = 0;
    CHECK(s[p+19] == 32 && pread(fd,&c,1,2*p+19) == 1 && c == 32 && BYTE(b) == 31);
    BYTE(b) = 99;
    s[p+19] = 33;
    CHECK(BYTE(a) == 33 && BYTE(b) == 99);
    CHECK(pwrite(fd,"A",1,3*p+19) == 1 && BYTE(a+p) == 'A' && s[2*p+19] == 'A');
    CHECK(!mach_port_deallocate(task,entry) && !munmap((void *)(b-19),2*p));
    mach_vm_address_t remapped = (uintptr_t)mmap(NULL,2*p,rw,MAP_ANON|MAP_PRIVATE,-1,0);
    vm_prot_t cur, max;
    CHECK(!mach_vm_remap(task,&remapped,p,0,VM_FLAGS_OVERWRITE,task,a,FALSE,&cur,&max,VM_INHERIT_SHARE));
    CHECK(cur == rw && max == rw && BYTE(remapped) == 33);
    BYTE(remapped) = 34;
    CHECK(BYTE(a) == 34 && s[p+19] == 34);
    BYTE(a) = 33;
    CHECK(BYTE(remapped) == 33 && !munmap((void *)(remapped-19),2*p));
    CHECK(!mprotect((void *)s,3*p,PROT_READ));
    n = 3*p;
    CHECK(mach_make_memory_entry_64(task,&n,(uintptr_t)s,rw,&entry,0) == KERN_PROTECTION_FAILURE);
    n = 3*p;
    CHECK(!mach_make_memory_entry_64(task,&n,(uintptr_t)s,mask|rw,&entry,0) && n == 3*p);
    CHECK(!munmap((void *)s,3*p));
    b = 0;
    CHECK(mach_vm_map(task,&b,p,0,VM_FLAGS_ANYWHERE,entry,p,FALSE,rw,rw,VM_INHERIT_NONE) == KERN_INVALID_RIGHT);
    CHECK(!mach_vm_map(task,&b,p,0,VM_FLAGS_ANYWHERE,entry,p,FALSE,VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE));
    CHECK(!mach_port_deallocate(task,entry) && BYTE(b+19) == 33);
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    vm_address_t at = b; vm_size_t extent = 0; mach_port_t object = 0;
    CHECK(!vm_region_64(task,&at,&extent,VM_REGION_BASIC_INFO_64,(vm_region_info_t)&info,&count,&object));
    CHECK(info.offset == 2*p && info.inheritance == VM_INHERIT_NONE);
    // bsd/sys/proc_info{,_private}.h PROC_PIDREGIONPATH, struct proc_regionpath.
    struct { uint64_t addr, length; char path[MAXPATHLEN]; } path;
    CHECK(proc_pidinfo(getpid(),31,b,&path,sizeof path) == sizeof path);
    CHECK(path.addr == b && path.length == p && strstr(path.path,name));
    BYTE(a) = 54;
    CHECK(BYTE(b+19) == 54);
    volatile unsigned char *priv = mmap(NULL,p,rw,MAP_PRIVATE,fd,2*p);
    CHECK(priv != MAP_FAILED && priv[19] == 54);
    priv[19] = 71;
    n = p;
    CHECK(!mach_make_memory_entry_64(task,&n,(uintptr_t)priv,rw,&entry,0));
    mach_vm_address_t child = 0;
    CHECK(!mach_vm_map(task,&child,p,0,VM_FLAGS_ANYWHERE,entry,0,FALSE,rw,rw,VM_INHERIT_NONE));
    CHECK(BYTE(child+19) == 71);
    BYTE(child+19) = 72;
    CHECK(priv[19] == 72 && BYTE(a) == 54 && pread(fd,&c,1,2*p+19) == 1 && c == 54);
    priv[19] = 73;
    CHECK(!mach_port_deallocate(task,entry) && !munmap((void *)priv,p) && BYTE(child+19) == 73);
    CHECK(!ftruncate(fd,p) && !ftruncate(fd,4*p) && !BYTE(a) && !BYTE(b+19) && BYTE(child+19) == 73);
    CHECK(!close(fd) && !unlink(name));
    BYTE(a) = 56;
    CHECK(BYTE(b+19) == 56 && !munmap((void *)(a-19),2*p) && !munmap((void *)b,p) && !munmap((void *)child,p));
    puts("file entry: vnode aliases, offsets, rights, truncation, private shadows and lifetime verified");
    return 0;
}
