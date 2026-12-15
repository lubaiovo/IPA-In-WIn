// xnu-10002.81.5 mach/port.h, ipc/mach_port.c and ipc/ipc_mqueue.c.
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static mach_port_t port, control;

static mach_msg_header_t message(mach_port_t to, int id) {
    return (mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
        .msgh_size=sizeof(mach_msg_header_t), .msgh_remote_port=to, .msgh_id=id};
}

static mach_msg_return_t send(mach_msg_header_t *m, unsigned timeout) {
    return mach_msg(m, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(*m), 0, 0, timeout, 0);
}

static int read_id(mach_port_t from) {
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } m = {0};
    if (mach_msg(&m.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(m), from, 5000, 0)) return -1;
    return m.h.msgh_local_port == from ? m.h.msgh_id : -1;
}

static kern_return_t set_limit(mach_port_t to, unsigned limit, unsigned count) {
    mach_port_limits_t limits = {.mpl_qlimit=limit};
    return mach_port_set_attributes(mach_task_self(), to, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits, count);
}

static int get_limit(mach_port_t to) {
    mach_port_limits_t limits;
    mach_msg_type_number_t count = MACH_PORT_LIMITS_INFO_COUNT;
    if (mach_port_get_attributes(mach_task_self(), to, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits, &count) ||
        count != MACH_PORT_LIMITS_INFO_COUNT) return -1;
    return limits.mpl_qlimit;
}

static void *producer(void *context) {
    int id = (int)(intptr_t)context;
    mach_msg_header_t started = message(control, id), m = message(port, id);
    if (send(&m, 10) != MACH_SEND_TIMED_OUT || MACH_MSGH_BITS_REMOTE(m.msgh_bits) != MACH_MSG_TYPE_MOVE_SEND)
        return (void*)1;
    if (send(&started, 0) || send(&m, 5000)) return (void*)2;
    return NULL;
}

int main(void) {
    mach_port_t task = mach_task_self();
    mach_port_options_t opts = {.flags=MPO_QLIMIT};
    opts.mpl.mpl_qlimit = 2;
    if (mach_port_construct(task, &opts, 0, &port) || get_limit(port) != 2 ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &control) || get_limit(control) != MACH_PORT_QLIMIT_DEFAULT)
        return 1;
    if (set_limit(port, MACH_PORT_QLIMIT_MAX + 1, 1) != KERN_INVALID_VALUE ||
        set_limit(port, 1, 0) != KERN_FAILURE || set_limit(MACH_PORT_NULL, 1, 1) != KERN_INVALID_RIGHT ||
        set_limit(0x12345678, 1, 1) != KERN_INVALID_NAME || get_limit(port) != 2) return 2;
    mach_msg_header_t m = message(port, 10);
    if (send(&m, 0)) return 3;
    m.msgh_id = 11;
    if (send(&m, 0) || set_limit(port, 1, 1) || get_limit(port) != 1) return 4;
    m.msgh_id = 12;
    if (send(&m, 0) != MACH_SEND_TIMED_OUT || MACH_MSGH_BITS_REMOTE(m.msgh_bits) != MACH_MSG_TYPE_MOVE_SEND ||
        m.msgh_remote_port != port || read_id(port) != 10 || send(&m, 0) != MACH_SEND_TIMED_OUT) return 5;
    if (read_id(port) != 11 || send(&m, 0) || read_id(port) != 12 || set_limit(port, 0, 1)) return 6;
    // ipc_mqueue_send_locked admits send-once traffic above the ordinary limit.
    m = message(port, 13);
    m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND_ONCE, 0);
    if (send(&m, 0) || read_id(port) != 13) return 7;
    // A reply right copied out of the header has its own send-once name.
    // Use it while the receiver's queue limit is still zero.
    m = message(control, 19);
    m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    m.msgh_local_port = port;
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } request = {0};
    if (send(&m, 0) || mach_msg(&request.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
        sizeof(request), control, 1000, 0) || request.h.msgh_remote_port == port ||
        MACH_MSGH_BITS_REMOTE(request.h.msgh_bits) != MACH_MSG_TYPE_MOVE_SEND_ONCE) return 10;
    m = message(request.h.msgh_remote_port, 20);
    m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    if (send(&m, 0) || read_id(port) != 20 || send(&m, 0) != MACH_SEND_INVALID_DEST) return 11;
    pthread_t t;
    void *status;
    if (pthread_create(&t, NULL, producer, (void*)14) || read_id(control) != 14 ||
        set_limit(port, 1, 1) || pthread_join(t, &status) || status) return 8;
    if (pthread_create(&t, NULL, producer, (void*)15) || read_id(control) != 15 ||
        read_id(port) != 14 || pthread_join(t, &status) || status || read_id(port) != 15) return 9;
    // mach_msg.c mach_msg_trap_send: a complex message that times out on a
    // full queue comes back through ipc_kmsg_copyout_pseudo. The made send
    // right gets the receive right's name, the memory a new mapping.
    m = message(port, 16);
    if (send(&m, 0)) return 12;
    static char text[] = "pseudo copyout";
    struct {
        mach_msg_header_t h;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t right;
        mach_msg_ool_descriptor_t memory;
    } complex = {
        .h = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
              .msgh_size = sizeof(complex), .msgh_remote_port = port, .msgh_id = 17},
        .body = {.msgh_descriptor_count = 2},
        .right = {.name = control, .disposition = MACH_MSG_TYPE_MAKE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        .memory = {.address = text, .size = sizeof(text), .copy = MACH_MSG_VIRTUAL_COPY, .type = MACH_MSG_OOL_DESCRIPTOR},
    };
    mach_port_urefs_t refs = 0;
    if (mach_msg(&complex.h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(complex), 0, 0, 0, 0) != MACH_SEND_TIMED_OUT ||
        !(complex.h.msgh_bits & MACH_MSGH_BITS_COMPLEX) || complex.h.msgh_remote_port != port ||
        complex.right.name != control || complex.right.disposition != MACH_MSG_TYPE_PORT_SEND ||
        !complex.memory.address || complex.memory.address == text || complex.memory.size != sizeof(text) ||
        strcmp(complex.memory.address, text) ||
        mach_port_get_refs(task, control, MACH_PORT_RIGHT_SEND, &refs) || refs != 1) {
        printf("pseudo copyout: bits %#x right %#x/%u memory %p refs %u\n", complex.h.msgh_bits, complex.right.name,
               complex.right.disposition, complex.memory.address, refs);
        return 13;
    }
    if (read_id(port) != 16 || vm_deallocate(task, (vm_address_t)complex.memory.address, sizeof(text))) return 14;
    puts("qlimit default=5 construct=2 reduced=1 send-once=13 delivered=14,15 pseudo-copyout=17");
    return 0;
}
