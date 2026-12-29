// XNU 10002.81.5 host.c vm_stats, kern_mib.c HW_USERMEM. A task exits
// with resident, wired pages while another task samples the system.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
static char service[] = "dev.ipaworkbench.vm-sampler";
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"sampler pid=%d line=%d %s\n",getpid(),__LINE__,#x); return 1; } } while (0)

static int vm(mach_port_t host, vm_statistics64_data_t *out) {
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    return host_statistics64(host, HOST_VM_INFO64, (host_info64_t)out, &count)
        || count != HOST_VM_INFO64_COUNT;
}

int main(int argc, char **argv) {
    const size_t page=getpagesize(), pages=8192, wires=8;
    mach_port_t task=mach_task_self(), bootstrap, port=0;
    CHECK(!task_get_bootstrap_port(task,&bootstrap));
    if (argc==2 && !strcmp(argv[1],"serve")) {
        volatile unsigned char *p=mmap(NULL,pages*page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
        CHECK(p!=MAP_FAILED);
        for (unsigned i=0;i<pages;++i) p[i*page]=(unsigned char)i;
        CHECK(!mlock((void*)p,wires*page));
        CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&port));
        CHECK(!mach_port_insert_right(task,port,port,MACH_MSG_TYPE_MAKE_SEND));
        CHECK(!bootstrap_register(bootstrap,service,port));
        struct { mach_msg_header_t h; mach_msg_trailer_t trailer; } msg={0};
        CHECK(!mach_msg(&msg.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof(msg),port,10000,0));
        CHECK(msg.h.msgh_id==8121 && msg.h.msgh_size==sizeof(msg.h));
        for (unsigned i=0;i<pages;++i) CHECK(p[i*page]==(unsigned char)i);
        puts("sampler exiting with 8192 resident pages, 8 wired");
        return 0;
    }
    for (unsigned i=0;;++i) {
        int kr=bootstrap_look_up(bootstrap,service,&port);
        if (!kr && MACH_PORT_VALID(port)) break;
        CHECK(kr==1102 && i<1000);
        usleep(5000);
    }
    mach_port_t host=mach_host_self();
    vm_statistics64_data_t before, after;
    CHECK(!vm(host,&before));
    CHECK(before.wire_count>=wires && before.active_count>=pages-wires && before.zero_fill_count>=pages);
    uint32_t live, released;
    size_t len=4;
    CHECK(!sysctlbyname("hw.usermem",&live,&len,NULL,0) && len==4);
    mach_msg_header_t h={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0),
        .msgh_size=sizeof(h),.msgh_remote_port=port,.msgh_id=8121};
    CHECK(!mach_msg(&h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof(h),0,0,1000,0));
    unsigned scans=0;
    do {
        CHECK(++scans<=500);
        len=4;
        CHECK(!sysctlbyname("hw.usermem",&released,&len,NULL,0) && len==4);
        if (released==live) usleep(500);
    } while (released==live);
    CHECK(released-live==wires*page);
    // host.c rate_limit_host_statistics caches each revision for one second.
    sleep(2);
    CHECK(!vm(host,&after));
    CHECK(before.wire_count-after.wire_count==wires);
    CHECK(before.active_count>=after.active_count+pages/2);
    CHECK(after.zero_fill_count>=before.zero_fill_count && after.zero_fill_count-before.zero_fill_count<pages/2);
    printf("sampler retired once scans=%u active=%u/%u wire=%u/%u fills=%llu/%llu\n",scans,
           before.active_count,after.active_count,before.wire_count,after.wire_count,
           before.zero_fill_count,after.zero_fill_count);
    return 0;
}
