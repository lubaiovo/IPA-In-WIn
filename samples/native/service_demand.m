// Reproduce lookup preceding the service bootstrap. WebKit's service main
// (21D61 0x19cdcf368..3a4) enumerates ContainerEnvironmentVariables on entry.
#define main foundation_sample_main
#include "foundation.m"
#undef main
#include "service_connection.h"

int main(int argc, char **argv) {
    @autoreleasepool {
        if (check_process_domain(false)) return 1;
        int (*domain)(int,xpc_object_t,xpc_object_t *)=dlsym(RTLD_DEFAULT,"_xpc_domain_routine");
        if (!domain) return 2;
        const char *name="com.apple.WebKit.Networking";
        static const unsigned char uuid[16]={0x5a,0x1f};
        xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
        xpc_dictionary_set_uint64(req,"type",5);
        xpc_dictionary_set_uint64(req,"handle",getpid());
        xpc_object_t paths=xpc_dictionary_create(NULL,NULL,0);
        xpc_dictionary_set_uint64(paths,"/System/Library/Frameworks/WebKit.framework/WebKit",2);
        xpc_dictionary_set_value(req,"paths",paths);
        xpc_release(paths);
        if (domain(800,req,&reply)) return 3;
        if (reply) xpc_release(reply);
        xpc_release(req);
        mach_port_t first=0, second=0;
        if (domain_request(false,name,4,5,getpid(),&first,uuid) || !MACH_PORT_VALID(first)) return 4;
        puts("listener obtained before bootstrap"); fflush(stdout);
        // The send right is not a receive right. A rejected send must not
        // trigger activation, and the port must retain its service identity.
        mach_msg_header_t bad={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,MACH_MSG_TYPE_MAKE_SEND_ONCE),
                               .msgh_size=sizeof(bad), .msgh_remote_port=first, .msgh_local_port=first};
        if (mach_msg(&bad,MACH_SEND_MSG,sizeof(bad),0,0,0,0)!=MACH_SEND_INVALID_REPLY) return 5;
        mach_port_options_t opts={.flags=MPO_CONNECTION_PORT|MPO_INSERT_SEND_RIGHT,.service_port_name=first};
        mach_port_t endpoint=0;
        if (mach_port_construct(mach_task_self(),&opts,0,&endpoint) ||
            mach_port_destruct(mach_task_self(),endpoint,-1,0)) return 6;
        usleep(700000);
        if (domain_request(false,name,4,5,getpid(),&second,uuid) || first!=second) return 7;
        if (web_bootstrap(name)) return 8;
        puts("bootstrap stored before first message"); fflush(stdout);
        if (argc==2 && !strcmp(argv[1],"idle")) {
            usleep(700000);
            puts("idle listener left to domain teardown");
            return 0;
        }
        // Two connections for one UUID must share a single execution.
        dispatch_group_t group=dispatch_group_create();
        __block int other=-1;
        dispatch_group_async(group,dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT,0),^{
            other=connect_instance(name,uuid);
        });
        if (connect_instance(name,uuid)) return 9;
        if (dispatch_group_wait(group,dispatch_time(DISPATCH_TIME_NOW,6*NSEC_PER_SEC)) || other) return 10;
        dispatch_release(group);
        usleep(1000000);
        if (mach_port_deallocate(mach_task_self(),first) || mach_port_deallocate(mach_task_self(),second)) return 11;
        puts("demand submitted after delayed bootstrap");
        return 0;
    }
}
