// XNU 10002.81.5 kern/host.c host_statistics[_64]_from_user and
// bsd/kern/kern_mib.c sysctl_hw_generic. Measure unrelated port traffic
// while sampling actual pages through the 32/64-bit and sysctl paths.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"vm stats line=%d %s\n",__LINE__,#x); exit(1); } } while (0)
static atomic_int ready, go;
static uint32_t resident, usermem;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

static void *sample(void *arg) {
    const int mode = (int)(uintptr_t)arg;
    mach_port_t host = mach_host_self();
    ++ready;
    while (!go) usleep(50);
    for (int i=0; i<12; ++i) {
        if (mode == 0) {
            vm_statistics_data_t v;
            mach_msg_type_number_t n = HOST_VM_INFO_COUNT;
            CHECK(!host_statistics(host, HOST_VM_INFO, (host_info_t)&v, &n));
            CHECK(n == HOST_VM_INFO_COUNT && v.wire_count && v.active_count >= resident-1);
        } else if (mode == 1) {
            vm_statistics64_data_t v;
            mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
            CHECK(!host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&v, &n));
            CHECK(n == HOST_VM_INFO64_COUNT && v.wire_count && v.active_count >= resident-1);
            CHECK(v.internal_page_count + v.external_page_count == v.active_count);
        } else {
            uint32_t value;
            size_t size = sizeof(value);
            int mib[2] = {CTL_HW, HW_USERMEM};
            CHECK(!sysctl(mib, 2, &value, &size, NULL, 0) && size == 4 && value == usermem);
            size = sizeof(value);
            CHECK(!sysctlbyname("kern.memorystatus_level", &value, &size, NULL, 0));
            CHECK(size == 4 && value < 100);
        }
    }
    CHECK(!mach_port_deallocate(mach_task_self(),host));
    return NULL;
}

int main(void) {
    const size_t page = getpagesize(), size = 64U << 20;
    resident = (uint32_t)(size/page);
    volatile unsigned char *p = mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    CHECK(p != MAP_FAILED);
    for (size_t i=0; i<size; i+=page) p[i]=0x6b;
    uint32_t before;
    size_t len=sizeof(before);
    CHECK(!sysctlbyname("hw.usermem", &before, &len, NULL, 0) && len==4);
    CHECK(!mlock((void*)p, page));
    usermem = before-(uint32_t)page;
    mach_port_t task = mach_task_self(), port;
    CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&port));
    CHECK(!mach_port_insert_right(task,port,port,MACH_MSG_TYPE_MAKE_SEND));
    pthread_t workers[3];
    for (uintptr_t i=0; i<3; ++i) CHECK(!pthread_create(&workers[i],NULL,sample,(void*)i));
    while (ready!=3) usleep(50);
    uint64_t start=now(), longest=0;
    go=1;
    for (unsigned batch=0; batch<1000; ++batch) {
        const uint64_t a=now();
        for (unsigned i=0; i<100; ++i) CHECK(!mach_port_mod_refs(task,port,MACH_PORT_RIGHT_SEND,0));
        uint64_t elapsed=now()-a;
        if (elapsed>longest) longest=elapsed;
    }
    uint64_t end=now();
    for (int i=0; i<3; ++i) CHECK(!pthread_join(workers[i],NULL));
    uint64_t all=now();
    CHECK(!munlock((void*)p,page));
    uint32_t after;
    len=sizeof(after);
    CHECK(!sysctlbyname("hw.usermem",&after,&len,NULL,0) && after==before);
    for (size_t i=0; i<size; i+=page) CHECK(p[i]==0x6b);
    CHECK(!munmap((void*)p,size));
    mach_port_urefs_t refs;
    CHECK(!mach_port_get_refs(task,port,MACH_PORT_RIGHT_SEND,&refs) && refs==1);
    CHECK(!mach_port_destroy(task,port));
    printf("vm stats 48 queries ipc=100000 verified elapsed_us=%llu longest100_us=%llu total_us=%llu\n",
           (end-start)/1000,longest/1000,(all-start)/1000);
    return 0;
}
