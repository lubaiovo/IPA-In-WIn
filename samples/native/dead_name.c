// xnu-10002.81.5 mach_port.c mach_port_request_notification and ipc_right_request_alloc.
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>

int main(void) {
    mach_port_t task = mach_task_self(), target, notify, old;
    mach_port_type_t type;
    mach_port_urefs_t refs;
    union { mach_msg_header_t h; unsigned words[24]; } msg = {0};
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &target) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &notify) ||
        mach_port_insert_right(task, target, target, MACH_MSG_TYPE_MAKE_SEND)) return 1;
    for (int i = 0; i < 2; ++i) {
        if (mach_port_request_notification(task, target, MACH_NOTIFY_DEAD_NAME, 1,
            notify, MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) || old || mach_port_type(task, target, &type) ||
            type != (MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_DNREQUEST)) return 2;
        if (mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), notify, 0, 0) != MACH_RCV_TIMED_OUT) return 3;
        // A null notify takes the MIG path, not the fast trap.
        if (!i && (mach_port_request_notification(task, target, MACH_NOTIFY_DEAD_NAME, 0,
            MACH_PORT_NULL, MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) || mach_port_type(task, old, &type) ||
            type != MACH_PORT_TYPE_SEND_ONCE || mach_port_deallocate(task, old) ||
            mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), notify, 0, 0) ||
            msg.h.msgh_id != MACH_NOTIFY_SEND_ONCE)) return 4;
    }
    if (mach_port_mod_refs(task, target, MACH_PORT_RIGHT_RECEIVE, -1) ||
        mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), notify, 0, 0) ||
        msg.h.msgh_id != MACH_NOTIFY_DEAD_NAME || msg.h.msgh_size != 36 || msg.words[8] != target ||
        mach_port_get_refs(task, target, MACH_PORT_RIGHT_DEAD_NAME, &refs) || refs != 2 ||
        mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), notify, 0, 0) != MACH_RCV_TIMED_OUT) return 5;
    puts("dead name: cancel, rearm, one notification, two refs");
    return 0;
}
