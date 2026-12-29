// Negative test for the ulock thread converter. This runtime currently has
// movable thread names. Use a COPY_SEND header as fixture only. This does
// not test the separate pinned / immovable port policy of a device.
// XNU sys_ulock.c ulock_resolve_owner, ULF_WAKE_THREAD, and ipc_tt.c
// convert_port_to_thread_with_flavor_locked reject a foreign thread.
#include <errno.h>
#include <mach/mach.h>
#include <mach/notify.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
extern int __ulock_wake(uint32_t, void *, uint64_t);
extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
static char service[] = "dev.ipaworkbench.ulock-peer";
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"peer pid=%d line=%d %s\n",getpid(),__LINE__,#x); return 1; } } while (0)
static int send_header(mach_port_t remote, mach_port_t local, int disp, int id) {
    mach_msg_header_t h = {.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, disp),
        .msgh_size=sizeof h, .msgh_remote_port=remote, .msgh_local_port=local, .msgh_id=id};
    return mach_msg(&h, MACH_SEND_MSG|MACH_SEND_TIMEOUT, sizeof h, 0, 0, 1000, 0);
}
static int receive_header(mach_port_t q, mach_port_t *remote, int id) {
    struct { mach_msg_header_t h; mach_msg_trailer_t trailer; } m = {0};
    CHECK(!mach_msg(&m.h, MACH_RCV_MSG|MACH_RCV_TIMEOUT, 0, sizeof m, q, 5000, 0));
    CHECK(m.h.msgh_id==id && m.h.msgh_size==sizeof(m.h) && m.h.msgh_local_port==q);
    *remote = m.h.msgh_remote_port;
    return 0;
}
struct exchange { mach_port_t remote, local, finished; };
static void *offer(void *arg) {
    // Use a worker so that the two main-thread addresses coinciding does
    // not accidentally satisfy the NOT_CURRENT_THREAD check by itself.
    struct exchange *pair = arg;
    mach_port_t reply;
    mach_port_t self = pthread_mach_thread_np(pthread_self());
    if (send_header(pair->remote,self,MACH_MSG_TYPE_COPY_SEND,8102)) return (void *)1;
#ifdef PEER_RETIRE
    // ipc_right_destroy drops only our task's name. The server must see
    // the same live object until ipc_thread_terminate, with no local name.
    mach_port_type_t type;
    if (mach_port_destroy(mach_task_self(),self) ||
        mach_port_type(mach_task_self(),self,&type)!=KERN_INVALID_NAME ||
        send_header(pair->remote,pair->finished,MACH_MSG_TYPE_MAKE_SEND,8104)) return (void *)1;
#endif
    if (receive_header(pair->local,&reply,8103) || reply) return (void *)1;
    return NULL;
}
static int verify(mach_port_t peer) {
    mach_port_type_t type;
    CHECK(!mach_port_type(mach_task_self(),peer,&type) && type==MACH_PORT_TYPE_SEND);
    uint32_t word = peer & ~1u;
    int plain = __ulock_wait(0x1000002, &word, word, 2000);
    int adaptive = __ulock_wait(0x1040002, &word, word, 2000);
    int target = __ulock_wake(0x1000201, &word, peer);
    printf("peer wait=%d adaptive=%d target=%d\n",plain,adaptive,target);
    CHECK(plain==-EOWNERDEAD && adaptive==-EOWNERDEAD && target==-ESRCH);
    return 0;
}
int main(int argc, char **argv) {
    mach_port_t bootstrap, local, remote=0, peer=0;
    CHECK(!task_get_bootstrap_port(mach_task_self(), &bootstrap));
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &local));
    int result = 0;
    if (argc==2 && !strcmp(argv[1],"serve")) {
        CHECK(!mach_port_insert_right(mach_task_self(),local,local,MACH_MSG_TYPE_MAKE_SEND));
        CHECK(!bootstrap_register(bootstrap, service, local));
        CHECK(!receive_header(local, &remote, 8101) && MACH_PORT_VALID(remote));
        CHECK(!receive_header(local, &peer, 8102) && MACH_PORT_VALID(peer));
#ifdef PEER_RETIRE
        mach_port_t finished, old;
        CHECK(!receive_header(local,&finished,8104) && MACH_PORT_VALID(finished) && finished!=remote);
        CHECK(!verify(peer));
        CHECK(!mach_port_request_notification(mach_task_self(),peer,MACH_NOTIFY_DEAD_NAME,1,
            local,MACH_MSG_TYPE_MAKE_SEND_ONCE,&old) && !old);
        mach_port_type_t type;
        CHECK(!mach_port_type(mach_task_self(),peer,&type) &&
              type==(MACH_PORT_TYPE_SEND|MACH_PORT_TYPE_DNREQUEST));
        CHECK(!send_header(remote,0,0,8103));
        union { mach_msg_header_t h; uint32_t words[32]; } m = {0};
        CHECK(!mach_msg(&m.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof m,local,5000,0));
        CHECK(m.h.msgh_id==MACH_NOTIFY_DEAD_NAME && m.h.msgh_size==36 && m.words[8]==peer);
        CHECK(!mach_port_type(mach_task_self(),peer,&type) && type==MACH_PORT_TYPE_DEAD_NAME);
        mach_port_urefs_t refs;
        CHECK(!mach_port_get_refs(mach_task_self(),peer,MACH_PORT_RIGHT_DEAD_NAME,&refs) && refs==2);
        CHECK(!mach_port_destroy(mach_task_self(),peer));
        CHECK(!send_header(finished,0,0,8105));
        CHECK(!mach_port_deallocate(mach_task_self(),finished));
        puts("foreign thread survived local deletion and died on exit with two refs");
#else
        result = verify(peer);
        CHECK(!mach_port_deallocate(mach_task_self(),peer));
        CHECK(!send_header(remote,0,0,8103));
#endif
    } else {
        int status=1102;
        for (unsigned i=0; i<500 && status==1102; ++i) {
            status=bootstrap_look_up(bootstrap,service,&remote);
            if (status==1102) usleep(10000);
        }
        CHECK(!status && MACH_PORT_VALID(remote));
        CHECK(!send_header(remote,local,MACH_MSG_TYPE_MAKE_SEND,8101));
        struct exchange pair = {remote,local,MACH_PORT_NULL};
#ifdef PEER_RETIRE
        CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &pair.finished));
#endif
        pthread_t worker;
        void *error;
        CHECK(!pthread_create(&worker,NULL,offer,&pair));
#ifdef PEER_RETIRE
        // libpthread-519 pthread.c _pthread_terminate and pthread_cancelable.c
        // _pthread_join both lock _pthread_list_lock. This fixture deliberately
        // destroyed the worker's MACH_THREAD_SELF name. Concurrent contention
        // for that lock can correctly return EOWNERDEAD (XNU sys_ulock.c
        // ulock_resolve_owner). Wait on a separate port until the server has
        // verified MACH_NOTIFY_DEAD_NAME. A joinable thread remains joinable.
        mach_port_t ack;
        CHECK(!receive_header(pair.finished,&ack,8105) && !ack);
        CHECK(!mach_port_destroy(mach_task_self(),pair.finished));
#endif
        CHECK(!pthread_join(worker,&error) && !error);
        // Wait for the owner to exit so client teardown cannot race its
        // last deallocation or conceal a failure in its final checks.
        for (unsigned i=0; ; ++i) {
            mach_port_t next = MACH_PORT_NULL;
            status = bootstrap_look_up(bootstrap,service,&next);
            if (status==1102 && !next) break;
            CHECK(!status && MACH_PORT_VALID(next) && i<500);
            CHECK(!mach_port_deallocate(mach_task_self(),next));
            usleep(10000);
        }
        puts("peer acknowledged");
    }
    CHECK(!mach_port_deallocate(mach_task_self(),remote));
    CHECK(!mach_port_destroy(mach_task_self(),local));
    CHECK(!mach_port_deallocate(mach_task_self(),bootstrap));
    return result;
}
