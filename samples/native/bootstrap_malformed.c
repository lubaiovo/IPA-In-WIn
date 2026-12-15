// 21D61 launchd 0x1000473c4 masks the routine before xpc_receive_mach_msg.
// xpc_pipe_receive uses that decoder too (libxpc 0x1f1f4cab4; failure -> EIO).
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>
#include <string.h>

static int (*pipe_receive)(mach_port_t, void **, uint64_t);

static int receive_once(mach_port_t reply);

static int probe(mach_port_t dest, mach_port_t reply, int reference, unsigned id,
                 unsigned words, unsigned magic, unsigned version, unsigned type) {
    struct { mach_msg_header_t h; unsigned body[5]; } request = {
        .h = { .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
               .msgh_remote_port = dest, .msgh_local_port = reply,
               .msgh_id = reference ? id & 0xff000000u : id },
        .body = {magic, version, type, 4, 0}
    };
    if (mach_msg(&request.h, MACH_SEND_MSG, sizeof(request.h) + 4 * words, 0, 0, 0, 0)) return 1;
    if (reference) {
        void *object = NULL;
        if (pipe_receive(dest, &object, 0) != EIO || object) return 2;
    }
    return receive_once(reply);
}

static int receive_once(mach_port_t reply) {
    // xnu mach/notify.defs mach_notify_send_once, ipc_kmsg_copyout_header.
    const mach_msg_header_t expected = {
        .msgh_bits = MACH_MSGH_BITS(0, MACH_MSG_TYPE_PORT_SEND_ONCE), .msgh_size = sizeof(expected),
        .msgh_local_port = reply, .msgh_id = MACH_NOTIFY_SEND_ONCE
    };
    union { mach_msg_header_t h; unsigned words[32]; } message;
    if (mach_msg(&message.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), reply, 1000, 0) ||
        memcmp(&message.h, &expected, sizeof(expected))) return 3;
    if (mach_msg(&message.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), reply, 0, 0) != MACH_RCV_TIMED_OUT)
        return 4;
    return 0;
}

int main(void) {
    mach_port_t task = mach_task_self(), bootstrap, local, reply;
    pipe_receive = dlsym(RTLD_DEFAULT, "xpc_pipe_receive");
    if (!pipe_receive || task_get_bootstrap_port(task, &bootstrap) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) ||
        mach_port_insert_right(task, local, local, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply)) return 1;
    for (int reference = 1; reference >= 0; --reference) {
        mach_port_t dest = reference ? local : bootstrap;
        if (probe(dest, reply, reference, 0x400000ce, 4, 0, 5, 0xf000)) return 2;
        if (probe(dest, reply, reference, 0x400000cf, 5, 0x40585043, 6, 0xf000)) return 3;
        if (probe(dest, reply, reference, 0x10000196, 5, 0x40585043, 5, 0)) return 4;
        if (probe(dest, reply, reference, 0x40ffffff, 2, 0x40585043, 5, 0)) return 5;
        printf("%s: four single send-once notifications id=71 size=24 bits=1200\n", reference ? "libxpc" : "bootstrap");
    }
    // Valid empty dictionary, but encoded group 5 fails launchd demux
    // (0x100046ffc..47004). Move rather than make the reply right.
    mach_port_t once;
    mach_msg_type_name_t type;
    if (mach_port_extract_right(task, reply, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &type)) return 6;
    struct { mach_msg_header_t h; unsigned body[5]; } request = {
        .h = { .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MOVE_SEND_ONCE),
               .msgh_remote_port = bootstrap, .msgh_local_port = once, .msgh_id = 0x40000000 + 500 },
        .body = {0x40585043, 5, 0xf000, 4, 0}
    };
    mach_port_type_t rights;
    if (mach_msg(&request.h, MACH_SEND_MSG, sizeof(request), 0, 0, 0, 0) ||
        mach_port_type(task, once, &rights) != KERN_INVALID_NAME || receive_once(reply)) return 7;
    return 0;
}
