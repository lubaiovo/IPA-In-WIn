// XNU 10002.81.5 ipc/mach_kernelrpc.c, kern/ipc_tt.c and vm/vm_user.c.
// Exercise traps directly so libsystem's MIG fallback cannot mask errors.
#include <mach/mach.h>
#include <mach/vm_purgable.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <sys/mman.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"vm ipc line=%d %s\n",__LINE__,#x); return 1; } } while (0)
static mach_port_t task, port;
static uint64_t page;
static unsigned rounds;
static int access_mode;
static atomic_uint ready, go;
static uint64_t trap(int number, uint64_t name, uint64_t arg, uint64_t size, uint64_t flags) {
    register uint64_t x0 __asm("x0")=name, x1 __asm("x1")=arg, x2 __asm("x2")=size;
    register uint64_t x3 __asm("x3")=number==-15 || number==-14 ? 0 : flags, x4 __asm("x4")=flags;
    register uint64_t x5 __asm("x5")=VM_PROT_READ|VM_PROT_WRITE, x16 __asm("x16")=number;
    __asm volatile("svc #0x80" : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),"+r"(x4),"+r"(x5)
                   : "r"(x16) : "cc","memory");
    return x0;
}
// mach/mach_vm.defs. Exercise the actual wire protocol including MIG
// rejection, independently of whether libsystem chooses a trap first.
static int vm_rpc(int id, mach_port_t target, uint64_t *address, uint64_t size,
                  int arg, int *state, int adjust, int expected) {
    union { mach_msg_header_t h; uint64_t words[16]; } m={0};
    mach_port_t reply;
    CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&reply));
    m.h.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m.h.msgh_remote_port=target;
    m.h.msgh_local_port=reply;
    m.h.msgh_id=id;
    m.h.msgh_size=(id==4800?52:id==4802?56:48)+adjust;
    m.words[3]=UINT64_C(1)<<32;
    m.words[4]=*address;
    m.words[5]=id==4818 ? ((uint64_t)(uint32_t)*state<<32)|(uint32_t)arg : size;
    m.words[6]=id==4802 ? (uint64_t)(uint32_t)arg<<32 : (uint32_t)arg;
    CHECK(!mach_msg(&m.h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,m.h.msgh_size,0,0,5000,0));
    memset(&m,0,sizeof(m));
    CHECK(!mach_msg(&m.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof(m),reply,5000,0));
    CHECK(m.h.msgh_id==id+100 && m.h.msgh_local_port==reply && !(m.h.msgh_bits&MACH_MSGH_BITS_COMPLEX));
    CHECK(m.h.msgh_size==36+(!expected ? (id==4800?8:id==4818?4:0) : 0));
    CHECK((int32_t)m.words[4]==expected);
    if (!expected && id==4800) memcpy(address,(char *)&m+36,8);
    if (!expected && id==4818) memcpy(state,(char *)&m+36,4);
    CHECK(!mach_port_destroy(task,reply));
    return 0;
}
static int check_rpc(void) {
    uint64_t a=0;
    int state=-1;
    mach_port_t host=mach_host_self();
    CHECK(!vm_rpc(4800,task,&a,page*2,VM_FLAGS_ANYWHERE|VM_FLAGS_PURGABLE,NULL,0,0) && a);
    volatile uint64_t *p=(uint64_t *)a;
    CHECK(!*p);
    *p=0x12345678;
    int ids[]={4801,4800,4802,4818};
    for (int i=0; i<4; ++i) {
        CHECK(!vm_rpc(ids[i],host,&a,512,0,&state,0,KERN_INVALID_ARGUMENT));
        CHECK(!vm_rpc(ids[i],task,&a,page,0,&state,-4,-304));
        CHECK(!vm_rpc(ids[i],task,&a,page,0,&state,4,-304));
        CHECK(*p==0x12345678);
    }
    // The regular API also has to follow the failed trap with MIG.
    CHECK(vm_deallocate(host,a,512)==KERN_INVALID_ARGUMENT && *p==0x12345678);
    CHECK(!vm_rpc(4802,task,&a,page,VM_PROT_READ,NULL,0,0));
    state=VM_PURGABLE_VOLATILE;
    CHECK(!vm_rpc(4818,task,&a,0,VM_PURGABLE_SET_STATE,&state,0,KERN_PROTECTION_FAILURE));
    CHECK(!vm_rpc(4802,task,&a,page,VM_PROT_DEFAULT,NULL,0,0));
    CHECK(!vm_rpc(4818,task,&a,0,VM_PURGABLE_SET_STATE,&state,0,0) && state==VM_PURGABLE_NONVOLATILE);
    CHECK(!vm_rpc(4818,task,&a,0,VM_PURGABLE_GET_STATE,&state,0,0) && state==VM_PURGABLE_VOLATILE);
    CHECK(!vm_rpc(4801,task,&a,0,0,NULL,0,0) && *p==0x12345678);
    CHECK(!vm_rpc(4801,task,&a,512,0,NULL,0,0));
    CHECK(!vm_rpc(4802,task,&a,page,VM_PROT_READ,NULL,0,KERN_INVALID_ADDRESS));
    CHECK(trap(-11,task,a+page,VM_PURGABLE_GET_STATE,(uintptr_t)&state)==0);
    CHECK(!trap(-12,task,a+page,page,0));
    puts("vm MIG: request sizes, wrong host right, original bytes, state and clipped deallocation verified");
    return 0;
}

static int check_access(void) {
    uint64_t address=0;
    int state=-1;
    CHECK(trap(-14,port,UINT64_MAX,2,8)==MACH_SEND_INVALID_DEST);
    CHECK(trap(-11,port,0,VM_PURGABLE_GET_STATE,0)==MACH_SEND_INVALID_DEST);
    CHECK(trap(-14,task,UINT64_MAX,0,VM_PROT_NONE)==KERN_SUCCESS);
    CHECK(trap(-14,task,UINT64_MAX,2,VM_PROT_NONE)==KERN_INVALID_ARGUMENT);
    CHECK(trap(-14,task,0,0,8)==KERN_INVALID_ARGUMENT);
    CHECK(trap(-11,task,0,VM_PURGABLE_GET_STATE,0)==KERN_MEMORY_ERROR);
    CHECK(!trap(-10,task,(uintptr_t)&address,page*3,VM_FLAGS_ANYWHERE|VM_FLAGS_PURGABLE));
    volatile uint64_t *p=(uint64_t *)address;
    p[0]=42;
    CHECK(!trap(-14,task,address+1,0,VM_PROT_NONE));
    CHECK(p[0]==42);
    CHECK(!trap(-14,task,address+1,1,VM_PROT_READ));
    CHECK(!trap(-11,task,address+1,VM_PURGABLE_GET_STATE,(uintptr_t)&state));
    CHECK(state==VM_PURGABLE_NONVOLATILE);
    state=VM_PURGABLE_VOLATILE;
    CHECK(trap(-11,task,address,VM_PURGABLE_SET_STATE,(uintptr_t)&state)==KERN_PROTECTION_FAILURE);
    CHECK(!vm_protect(task,address+page,page,TRUE,VM_PROT_READ));
    CHECK(mprotect((void *)address,2*page,PROT_WRITE)==-1 && errno==EACCES);
    CHECK(trap(-14,task,address,page*2,VM_PROT_DEFAULT)==KERN_PROTECTION_FAILURE);
    // Failed multi-entry changes cannot make the first entry writable.
    CHECK(trap(-11,task,address,VM_PURGABLE_SET_STATE,(uintptr_t)&state)==KERN_PROTECTION_FAILURE);
    CHECK(!trap(-12,task,address+page,page,0));
    CHECK(mprotect((void *)address,3*page,PROT_WRITE)==-1 && errno==ENOMEM);
    CHECK(trap(-14,task,address,3*page,VM_PROT_DEFAULT)==KERN_INVALID_ADDRESS);
    CHECK(trap(-11,task,address,VM_PURGABLE_SET_STATE,(uintptr_t)&state)==KERN_PROTECTION_FAILURE);
    CHECK(!trap(-14,task,address,page,VM_PROT_DEFAULT));
    CHECK(!trap(-11,task,address,VM_PURGABLE_SET_STATE,(uintptr_t)&state) && state==VM_PURGABLE_NONVOLATILE);
    CHECK(!trap(-11,task,address+2*page,VM_PURGABLE_GET_STATE,(uintptr_t)&state) && state==VM_PURGABLE_VOLATILE);
    CHECK(!trap(-12,task,address,3*page,0));
    mach_port_urefs_t refs;
    CHECK(!mach_port_get_refs(task,task,MACH_PORT_RIGHT_SEND,&refs) && refs && refs<1000);
    for (unsigned i=0; i<refs; ++i) CHECK(!mach_port_deallocate(task,task));
    CHECK(trap(-14,task,0,0,0)==MACH_SEND_INVALID_DEST);
    CHECK(trap(-11,task,address,VM_PURGABLE_GET_STATE,(uintptr_t)&state)==MACH_SEND_INVALID_DEST);
    puts("vm access: target, invalid bits, zero, overflow, read-only, max, gap, shared state and revoke verified");
    fflush(stdout);
    _exit(0);
}
static int check_errors(void) {
    uint64_t address = 0;
    for (int i=-10; i>=-15; --i) {
        if (i!=-10 && i!=-12 && i!=-15) continue;
        CHECK(trap(i,port,0,0,0)==MACH_SEND_INVALID_DEST);
        CHECK(trap(i,0,0,0,0)==MACH_SEND_INVALID_DEST);
    }
    CHECK(trap(-10,task,1,page,VM_FLAGS_ANYWHERE)==KERN_MEMORY_ERROR);
    CHECK(trap(-15,task,1,0,VM_FLAGS_ANYWHERE)==KERN_MEMORY_ERROR);
    CHECK(trap(-12,task,UINT64_MAX,0,0)==KERN_SUCCESS);
    CHECK(trap(-12,task,UINT64_MAX,2,0)==KERN_INVALID_ARGUMENT);
    CHECK(!trap(-10,task,(uintptr_t)&address,2*page,VM_FLAGS_ANYWHERE));
    CHECK(!trap(-12,task,address+page,page,0));
    uint64_t *slot=(uint64_t *)address;
    *slot=address+page;
    CHECK(!vm_protect(task,address,page,FALSE,VM_PROT_READ));
    CHECK(trap(-15,task,address,page,VM_FLAGS_FIXED)==KERN_MEMORY_ERROR);
    // Failed copyout follows map insertion. Touch the actual new page.
    volatile uint64_t *p=(uint64_t *)(address+page);
    CHECK(!*p);
    *p=391;
    CHECK(*p==391 && *slot==address+page);
    CHECK(!trap(-12,task,address,2*page,0));
    CHECK(!mach_port_destroy(task,port));
    // A previously validated but revoked name must miss. The runner
    // issues movable task sends; pinned task policies are not exercised.
    mach_port_urefs_t refs;
    CHECK(!mach_port_get_refs(task,task,MACH_PORT_RIGHT_SEND,&refs) && refs>0 && refs<1000);
    for (unsigned i=0; i<refs; ++i) CHECK(!mach_port_deallocate(task,task));
    CHECK(trap(-12,task,0,0,0)==MACH_SEND_INVALID_DEST);
    CHECK(trap(-10,task,(uintptr_t)&address,page,VM_FLAGS_ANYWHERE)==MACH_SEND_INVALID_DEST);
    CHECK(trap(-15,task,(uintptr_t)&address,page,VM_FLAGS_ANYWHERE)==MACH_SEND_INVALID_DEST);
    mach_port_t again=(mach_port_t)trap(-28,0,0,0,0);
    CHECK(MACH_PORT_VALID(again) && !trap(-12,again,0,0,0));
    puts("vm traps: invalid task, copyin, copyout retained, zero, overflow, revoked, reacquired");
    fflush(stdout);
    _exit(0);
}
static int allocate(unsigned id) {
    if (access_mode) {
        uint64_t addr=0;
        CHECK(!trap(-10,task,(uintptr_t)&addr,page,VM_FLAGS_ANYWHERE|VM_FLAGS_PURGABLE));
        volatile uint64_t *p=(uint64_t *)addr;
        *p=id;
        for (unsigned i=0; i<rounds; ++i) {
            if (access_mode==1) {
                int state=-1;
                CHECK(!trap(-11,task,addr,VM_PURGABLE_GET_STATE,(uintptr_t)&state));
                CHECK(state==VM_PURGABLE_NONVOLATILE && *p==id);
            } else {
                CHECK(!trap(-14,task,addr,page,VM_PROT_READ) && *p==id+i);
                CHECK(!trap(-14,task,addr,page,VM_PROT_DEFAULT));
                *p=id+i+1;
            }
        }
        CHECK(!trap(-12,task,addr,page,0));
        return 0;
    }
    for (unsigned i=0; i<rounds; ++i) {
        uint64_t addr=0;
        CHECK(!trap(i%2?-10:-15,task,(uintptr_t)&addr,page,VM_FLAGS_ANYWHERE));
        CHECK(addr && !(addr & (page-1)));
        volatile uint64_t *p=(uint64_t *)addr;
        CHECK(!p[0] && !p[page/8-1]);
        uint64_t marker = ((uint64_t)id<<32) | (i+1);
        p[0]=marker;
        p[page/8-1]=~marker;
        CHECK(p[0]==marker && p[page/8-1]==~marker);
        CHECK(!trap(-12,task,addr+1,page-2,0));
    }
    return 0;
}
static void *worker(void *context) {
    ++ready;
    while (!atomic_load(&go)) usleep(100);
    return (void *)(uintptr_t)allocate((uintptr_t)context);
}
int main(int argc, char **argv) {
    page=vm_page_size;
    task=mach_task_self();
    CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&port));
    CHECK(!mach_port_insert_right(task,port,port,MACH_MSG_TYPE_MAKE_SEND));
    if (argc==1) return check_errors();
    if (!strcmp(argv[1],"access")) return check_access();
    if (!strcmp(argv[1],"rpc")) return check_rpc();
    unsigned n=atoi(argv[1]);
    rounds=argc>2 ? atoi(argv[2]) : 1000;
    const int no_copyout=argc>3 && !strcmp(argv[3],"refs");
    if (argc>4) access_mode=!strcmp(argv[4],"get") ? 1 : !strcmp(argv[4],"protect") ? 2 : 0;
    CHECK(n<=8 && rounds>0 && rounds<=100000);
    pthread_t workers[8];
    for (unsigned i=0; i<n; ++i) CHECK(!pthread_create(workers+i,NULL,worker,(void *)(uintptr_t)(i+1)));
    while (atomic_load(&ready)!=n) usleep(100);
    uint64_t a=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    atomic_store(&go,1);
    for (unsigned i=0; i<rounds*10; ++i) {
        if (no_copyout) {
            CHECK(!mach_port_mod_refs(task,port,MACH_PORT_RIGHT_SEND,0));
            continue;
        }
        mach_port_type_t type;
        CHECK(!mach_port_type(task,port,&type) && type==(MACH_PORT_TYPE_RECEIVE|MACH_PORT_TYPE_SEND));
    }
    uint64_t b=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (unsigned i=0; i<n; ++i) {
        void *status;
        CHECK(!pthread_join(workers[i],&status) && !status);
    }
    uint64_t c=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    mach_port_urefs_t refs;
    CHECK(!mach_port_get_refs(task,port,MACH_PORT_RIGHT_SEND,&refs) && refs==1);
    CHECK(!mach_port_destroy(task,port));
    if (access_mode) printf("vm access %s rounds=%u ipc=%u verified elapsed_us=%llu total_us=%llu\n",
           argv[4],n*rounds,rounds*10,(b-a)/1000,(c-a)/1000);
    else printf("vm pages=%u ipc=%u verified elapsed_us=%llu total_us=%llu\n",
           n*rounds,rounds*10,(b-a)/1000,(c-a)/1000);
    return 0;
}
