// xnu-10002.81.5 osfmk/mach/task.defs and kern/task_ident.c, MIG 3458.
// Self conversion returns the pinned control port or the task name right.
#include <mach/mach.h>
#include <mach/mig_errors.h>
#include <mach/ndr.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "task token port line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

static mach_port_urefs_t refs(mach_port_t name) {
    mach_port_urefs_t count = 0;
    if (mach_port_get_refs(mach_task_self(), name, MACH_PORT_RIGHT_SEND, &count))
        return 0;
    return count;
}

int main(void) {
    const mach_port_t self = mach_task_self();
    mach_port_t token = MACH_PORT_NULL, name = MACH_PORT_NULL, port = MACH_PORT_NULL;
    CHECK(!task_create_identity_token(self, &token) && refs(token) == 1);
    CHECK(!task_get_special_port(self, TASK_NAME_PORT, &name) && name && name != self);
    CHECK(task_identity_token_get_task_port(token, TASK_FLAVOR_MAX + 1, &port) == KERN_INVALID_ARGUMENT);
    CHECK(task_identity_token_get_task_port(self, TASK_FLAVOR_CONTROL, &port) == KERN_INVALID_ARGUMENT);
    const mach_port_urefs_t controls = refs(self), names = refs(name);
    CHECK(controls && names);
    for (int i = 0; i < 2; ++i) {
        CHECK(!task_identity_token_get_task_port(token, TASK_FLAVOR_CONTROL, &port));
        CHECK(port == self && refs(self) == controls + 1);
        CHECK(!mach_port_deallocate(self, port) && refs(self) == controls);
        CHECK(!task_identity_token_get_task_port(token, TASK_FLAVOR_NAME, &port));
        CHECK(port == name && refs(name) == names + 1);
        CHECK(!mach_port_deallocate(self, port) && refs(name) == names && refs(token) == 1);
    }

    // A malformed request has no descriptor in the error reply.
    union {
        struct { mach_msg_header_t h; NDR_record_t ndr; uint32_t flavor; } request;
        mig_reply_error_t error;
        unsigned char storage[256];
    } msg = {0};
    mach_port_t reply = MACH_PORT_NULL;
    CHECK(!mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &reply));
    msg.request.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    msg.request.h.msgh_remote_port = token;
    msg.request.h.msgh_local_port = reply;
    msg.request.h.msgh_id = 3458;
    CHECK(!mach_msg(&msg.request.h, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                    sizeof(mach_msg_header_t), sizeof(msg), reply, 1000, MACH_PORT_NULL));
    CHECK(msg.error.Head.msgh_id == 3558 && msg.error.RetCode == MIG_BAD_ARGUMENTS);
    // The final token right can move into the request. Discard the reply
    // without ever copying its task right into the receiving IPC space.
    msg.request.h = (mach_msg_header_t){
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_remote_port = token, .msgh_local_port = reply, .msgh_id = 3458
    };
    msg.request.ndr = NDR_record;
    msg.request.flavor = TASK_FLAVOR_NAME;
    CHECK(!mach_msg(&msg.request.h, MACH_SEND_MSG, sizeof(msg.request), 0, 0, 0, 0));
    CHECK(!refs(token) && refs(name) == names);
    CHECK(!mach_port_mod_refs(self, reply, MACH_PORT_RIGHT_RECEIVE, -1));
    CHECK(refs(name) == names && !mach_port_deallocate(self, name));
    puts("task token port ok");
    return 0;
}
