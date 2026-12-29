// Reuse the independent libxpc wire helpers, not any application code.
#define main foundation_sample_main
#include "foundation.m"
#undef main
#include <signal.h>
#ifdef OBSERVE_SERVICE_EXIT
#include <sys/event.h>
extern int csops(pid_t, unsigned, void *, size_t);

// RunningBoardServices 21D61, -[RBSConnection subscribeToProcessDeath:handler:]
// (0x196e7d0a8), RBSProcessExitContext.status and RBSProcessExitStatus.
@interface NSObject (ExitObserver)
+ (id)sharedInstance;
+ (id)identifierWithPid:(pid_t)pid;
- (void)subscribeToProcessDeath:(id)identifier handler:(void (^)(id, NSError *))handler;
@end
@protocol ExitStatus
- (BOOL)isSignal;
- (uint64_t)code;
@end
@protocol ExitContext
- (id<ExitStatus>)status;
@end

#endif
extern int proc_pidpath(pid_t, void *, uint32_t);

static pid_t first_instance(pid_t after) {
    // The independent guest domain allocates service pids in launch order.
    // proc_pidpath can also find an exited job in the launch history.
    char path[4096];
    for (int i=0; i<100; ++i) {
        for (pid_t pid=after+1; pid<=getpid()+32; ++pid)
            if ((!kill(pid,0) || errno!=ESRCH) && proc_pidpath(pid,path,sizeof path)>0 &&
                !strcmp(strrchr(path,'/') ?: "", "/com.apple.WebKit.WebContent")) return pid;
        usleep(10000);
    }
    return -1;
}

static bool instance_matches(pid_t pid, const unsigned char *expected) {
    int (*call)(int,xpc_object_t,xpc_object_t *)=dlsym(RTLD_DEFAULT,"_xpc_service_routine");
    const unsigned char *(*get)(xpc_object_t,const char *)=dlsym(RTLD_DEFAULT,"xpc_dictionary_get_uuid");
    if (pid<=0 || !call || !get) return false;
    xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
    xpc_dictionary_set_int64(req,"pid",pid);
    int result=call(720,req,&reply);
    const unsigned char *uuid=reply ? get(reply,"instance") : NULL;
    bool match=!result && uuid && !memcmp(uuid,expected,16);
    if(reply)xpc_release(reply);
    xpc_release(req);
    return match;
}

static int signal_job(const char *name) {
    int (*call)(int,xpc_object_t,xpc_object_t *) = dlsym(RTLD_DEFAULT,"_xpc_domain_routine");
    xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
    xpc_dictionary_set_uint64(req,"type",5);
    xpc_dictionary_set_uint64(req,"handle",getpid());
    xpc_dictionary_set_string(req,"name",name);
    xpc_dictionary_set_int64(req,"signal",9);
    int result=call(812,req,&reply);
    if(reply)xpc_release(reply);
    xpc_release(req);
    return result;
}

static bool is_dead(mach_port_t port) {
    mach_port_type_t type=0;
    return mach_port_type(mach_task_self(),port,&type)==KERN_SUCCESS &&
           (type & MACH_PORT_TYPE_DEAD_NAME);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if(check_process_domain(false))return 1;
        int (*call)(int,xpc_object_t,xpc_object_t *)=dlsym(RTLD_DEFAULT,"_xpc_domain_routine");
        xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
        xpc_object_t paths=xpc_dictionary_create(NULL,NULL,0);
        xpc_dictionary_set_uint64(req,"type",5);
        xpc_dictionary_set_uint64(req,"handle",getpid());
        xpc_dictionary_set_uint64(paths,"/System/Library/Frameworks/WebKit.framework/WebKit",2);
        xpc_dictionary_set_value(req,"paths",paths);
        xpc_release(paths);
        int error=call(800,req,&reply);
        if(reply)xpc_release(reply);
        xpc_release(req);
        if(error)return 2;

        unsigned char uuid[16]={0xab};
        mach_port_t first=0,again=0,sibling=0;
        if(domain_request(false,"com.apple.WebKit.WebContent",4,5,getpid(),&first,uuid))return 3;
        if(domain_request(false,"com.apple.WebKit.WebContent",4,5,getpid(),&again,uuid))return 4;
        uuid[0]=0xcd;
        if(domain_request(false,"com.apple.WebKit.WebContent",4,5,getpid(),&sibling,uuid))return 5;
        if(first!=again || first==sibling || is_dead(first) || is_dead(sibling))return 6;
        const char *name="com.apple.WebKit.WebContent";
        if(web_bootstrap(name))return 16;
#ifdef OBSERVE_SERVICE_EXIT
        if (!dlopen("/System/Library/PrivateFrameworks/RunningBoardServices.framework/RunningBoardServices",RTLD_NOW))
            return 24;
        id connection=[NSClassFromString(@"RBSConnection") sharedInstance];
        if (![NSClassFromString(@"RBSProcessHandle") performSelector:@selector(currentProcess)]) return 30;
#endif
        uuid[0]=0xab;
        if(connect_instance(name,uuid))return 17;
#ifdef OBSERVE_SERVICE_EXIT
        pid_t pid=first_instance(getpid());
        if (pid<0) return 20;
        uint32_t own=0, system=0;
        if (csops(0,0,&own,sizeof own) || csops(pid,0,&system,sizeof system)) return 21;
        printf("observer=%08x service=%08x pid=%d\n",own,system,pid);
        if ((own & 0x04000000) || (system & 0x0c000001)!=0x04000001) return 22;
        int queue=kqueue();
        struct kevent event;
        EV_SET(&event,pid,EVFILT_PROC,EV_ADD,NOTE_EXIT|NOTE_EXITSTATUS,0,NULL);
        if (queue<0 || kevent(queue,&event,1,NULL,0,NULL)) return 23;
        id identifier=[NSClassFromString(@"RBSProcessIdentifier") identifierWithPid:pid];
        if (!connection || !identifier) return 25;
        dispatch_semaphore_t delivered=dispatch_semaphore_create(0);
        __block unsigned mask=0;
        for (unsigned i=0; i<2; ++i) {
            [connection subscribeToProcessDeath:identifier handler:^(id<ExitContext> context,NSError *error) {
                id<ExitStatus> status=[context status];
                printf("exit handler %u signal=%d code=%llu error=%ld\n",
                       i,[status isSignal],[status code],(long)error.code);
                if (!error && [status isSignal] && [status code]==SIGKILL)
                    __atomic_fetch_or(&mask,1u<<i,__ATOMIC_RELEASE);
                dispatch_semaphore_signal(delivered);
            }];
        }
#endif
        uuid[0]=0xcd;
        if(connect_instance(name,uuid))return 18;
        // Unknown UUIDs must not fall back to another instance of the template.
        if(signal_job("com.apple.WebKit.WebContent.EF000000-0000-0000-0000-000000000000")!=113)return 7;
        if(is_dead(first)||is_dead(sibling))return 8;
        // Uppercase UUID hex is accepted; service name remains case-sensitive.
        if(signal_job("com.apple.WebKit.WebContent.AB000000-0000-0000-0000-000000000000"))return 9;
#ifdef OBSERVE_SERVICE_EXIT
        struct timespec timeout={5,0}, immediate={0};
        if (kevent(queue,NULL,0,&event,1,&timeout)!=1) return 26;
        printf("proc exit pid=%lu flags=%x fflags=%x status=%ld\n",event.ident,event.flags,event.fflags,event.data);
        if (event.ident!=pid || event.filter!=EVFILT_PROC || event.data!=SIGKILL ||
            (event.flags & (EV_EOF|EV_ONESHOT))!=(EV_EOF|EV_ONESHOT) ||
            event.fflags!=(NOTE_EXIT|NOTE_EXITSTATUS) || kevent(queue,NULL,0,&event,1,&immediate)!=0) return 27;
        close(queue);
        for (int i=0; i<2; ++i)
            if (dispatch_semaphore_wait(delivered,dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC))) return 28;
        if (__atomic_load_n(&mask,__ATOMIC_ACQUIRE)!=3) return 29;
#endif
        for(int i=0;i<5000 && !is_dead(first);++i)usleep(1000);
        if(!is_dead(first)||!is_dead(again)||is_dead(sibling))return 10;
        mach_port_urefs_t refs=0;
        if(mach_port_get_refs(mach_task_self(),first,MACH_PORT_RIGHT_DEAD_NAME,&refs)||refs!=2)return 11;
        if(signal_job("com.apple.WebKit.WebContent.ab000000-0000-0000-0000-000000000000")!=ESRCH)return 12;
        if (argc == 2 && !strcmp(argv[1], "reopen")) {
            // A new lookup reuses the UUID but cannot revive the dead name.
            mach_port_t fresh=0, reused=0;
            uuid[0]=0xab;
            if (domain_request(false,name,4,5,getpid(),&fresh,uuid) || !MACH_PORT_VALID(fresh) ||
                domain_request(false,name,4,5,getpid(),&reused,uuid) || reused!=fresh ||
                fresh==first || fresh==sibling || !is_dead(first) || is_dead(sibling)) return 31;
            pid_t peer=first_instance(getpid());
            if (peer<=0 || connect_instance(name,uuid) || !instance_matches(first_instance(peer),uuid) ||
                signal_job("com.apple.WebKit.WebContent.ab000000-0000-0000-0000-000000000000")) return 32;
            for(int i=0;i<5000 && !is_dead(fresh);++i)usleep(1000);
            if(!is_dead(fresh)||is_dead(sibling))return 33;
            mach_port_deallocate(mach_task_self(),fresh);
            mach_port_deallocate(mach_task_self(),reused);
            puts("service UUID reopened");
        }
        if(signal_job("com.apple.WebKit.WebContent.cd000000-0000-0000-0000-000000000000"))return 13;
        for(int i=0;i<5000 && !is_dead(sibling);++i)usleep(1000);
        if(!is_dead(sibling))return 14;
        if(mach_port_deallocate(mach_task_self(),first)||mach_port_deallocate(mach_task_self(),again)||
           mach_port_deallocate(mach_task_self(),sibling))return 15;
        puts("service SIGKILL: exact UUID, sibling survival, dead-name refs and ESRCH verified");
        return 0;
    }
}
