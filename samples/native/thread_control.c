// XNU 10002.81.5 ipc_tt.c ipc_thread_terminate, ipc_right.c
// ipc_right_destroy/copyout. Tests movable sends, not pinned self ports.
#include <mach/mach.h>
#include <mach/notify.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"thread control line=%d %s\n",__LINE__,#x); return 1; } } while (0)
static atomic_uint gate;
static mach_port_t q, notify, fresh;

static void *worker(void *unused) {
    atomic_store(&gate,1);
    while (atomic_load(&gate)==1) usleep(500);
    fresh = mach_thread_self();
    atomic_store(&gate,3);
    while (atomic_load(&gate)==3) usleep(500);
    return NULL;
}

static int queue_right(mach_port_t name, unsigned disp) {
    mach_msg_header_t h = { .msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,disp),
        .msgh_size=sizeof h, .msgh_remote_port=q, .msgh_local_port=name, .msgh_id=8120 };
    return mach_msg(&h,MACH_SEND_MSG|MACH_SEND_TIMEOUT,sizeof h,0,0,1000,0);
}

static mach_port_t take_right(void) {
    union { mach_msg_header_t h; uint32_t words[32]; } m = {0};
    if (mach_msg(&m.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof m,q,1000,0) ||
        m.h.msgh_id!=8120 || m.h.msgh_local_port!=q ||
        MACH_MSGH_BITS_REMOTE(m.h.msgh_bits)!=MACH_MSG_TYPE_PORT_SEND) return 0;
    return m.h.msgh_remote_port;
}

static int watch(mach_port_t name) {
    mach_port_t old;
    return !mach_port_request_notification(mach_task_self(),name,MACH_NOTIFY_DEAD_NAME,1,
        notify,MACH_MSG_TYPE_MAKE_SEND_ONCE,&old) && !old;
}
static int notified(int id, mach_port_t name) {
    union { mach_msg_header_t h; uint32_t words[32]; } m = {0};
    int r = mach_msg(&m.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof m,notify,id?3000:0,0);
    if (!id) return r==MACH_RCV_TIMED_OUT;
    return !r && m.h.msgh_id==id && m.h.msgh_size==36 && m.words[8]==name;
}
static int refs(mach_port_t name, unsigned n) {
    mach_port_urefs_t r;
    return !mach_port_get_refs(mach_task_self(),name,MACH_PORT_RIGHT_SEND,&r) && r==n;
}
static uint64_t identity(mach_port_t name) {
    thread_identifier_info_data_t info;
    mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
    if (thread_info(name,THREAD_IDENTIFIER_INFO,(thread_info_t)&info,&n)) return 0;
    return info.thread_id;
}

int main(void) {
    mach_port_t task = mach_task_self();
    mach_port_type_t type;
    mach_port_urefs_t dead;
    pthread_t t;
    CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&q));
    CHECK(!mach_port_insert_right(task,q,q,MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&notify));
    CHECK(!pthread_create(&t,NULL,worker,NULL));
    while (atomic_load(&gate)!=1) usleep(500);
    mach_port_t first = pthread_mach_thread_np(t);
    uint64_t id = identity(first);
    CHECK(id && watch(first));
    CHECK(!mach_port_mod_refs(task,first,MACH_PORT_RIGHT_SEND,2));
    CHECK(!queue_right(first,MACH_MSG_TYPE_COPY_SEND));
    CHECK(!mach_port_destroy(task,first));
    CHECK(mach_port_type(task,first,&type)==KERN_INVALID_NAME);
    CHECK(notified(MACH_NOTIFY_PORT_DELETED,first));
    atomic_store(&gate,2);
    while (atomic_load(&gate)!=3) usleep(500);
    CHECK(fresh!=first && identity(fresh)==id && refs(fresh,1));
    CHECK(take_right()==fresh && refs(fresh,2));
    CHECK(!queue_right(fresh,MACH_MSG_TYPE_COPY_SEND));
    CHECK(!mach_port_mod_refs(task,fresh,MACH_PORT_RIGHT_SEND,-2));
    CHECK(mach_port_type(task,fresh,&type)==KERN_INVALID_NAME);
    thread_act_array_t threads;
    mach_msg_type_number_t count;
    CHECK(!task_threads(task,&threads,&count));
    mach_port_t again = 0;
    for (unsigned i=0; i<count; ++i) {
        if (identity(threads[i])==id) { CHECK(!again); again=threads[i]; }
        else CHECK(!mach_port_deallocate(task,threads[i]));
    }
    CHECK(!vm_deallocate(task,(vm_address_t)threads,count*sizeof *threads));
    CHECK(again && again!=fresh && take_right()==again && refs(again,2));
    CHECK(!mach_port_deallocate(task,again) && refs(again,1));
    CHECK(!queue_right(again,MACH_MSG_TYPE_MOVE_SEND));
    CHECK(mach_port_type(task,again,&type)==KERN_INVALID_NAME);
    mach_port_t last = take_right();
    CHECK(last!=again && identity(last)==id && refs(last,1));
    CHECK(watch(last) && notified(0,0));
    atomic_store(&gate,4);
    CHECK(notified(MACH_NOTIFY_DEAD_NAME,last) && notified(0,0));
    CHECK(!mach_port_type(task,last,&type) && type==MACH_PORT_TYPE_DEAD_NAME);
    CHECK(!mach_port_get_refs(task,last,MACH_PORT_RIGHT_DEAD_NAME,&dead) && dead==2);
    CHECK(!mach_port_destroy(task,last) && !mach_port_destroy(task,q) && !mach_port_destroy(task,notify));
    puts("thread control: destroy, self, task_threads, move, deleted=1 dead=1 refs=2");
    fflush(stdout);
    // libpthread cached the original name before deliberate revocation.
    _exit(0);
}
