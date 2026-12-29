// xnu-10002.81.5 osfmk/kern/ipc_tt.c mach_ports_register and osfmk/ipc/ipc_kmsg.c
// ipc_kmsg_copyin_ool_ports_descriptor: registering copies the send rights of the caller. 21D61 libxpc
// _xpc_atfork_prepare registers the bootstrap port before every fork, also before one that the sandbox denies.
#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <unistd.h>

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static mach_port_urefs_t refs(mach_port_t name, mach_port_right_t right) {
    mach_port_urefs_t count = 0;
    return mach_port_get_refs(mach_task_self(), name, right, &count) ? 0 : count;
}

static int look_up(void) {
    mach_port_t port = MACH_PORT_NULL;
    const kern_return_t kr = bootstrap_look_up(bootstrap_port, "com.apple.cfprefsd.daemon", &port);
    if (!kr) mach_port_deallocate(mach_task_self(), port);
    return kr == KERN_SUCCESS;
}

int main(void) {
    const mach_port_urefs_t before = refs(bootstrap_port, MACH_PORT_RIGHT_SEND);
    CHECK(before && look_up());
    for (int i = 0; i < 20; ++i) CHECK(fork() == -1 && errno == EPERM);
    CHECK(refs(bootstrap_port, MACH_PORT_RIGHT_SEND) == before);
    CHECK(look_up());

    mach_port_t port;
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND));
    mach_port_t two[2] = {port, MACH_PORT_NULL};
    for (int i = 0; i < 3; ++i) CHECK(!mach_ports_register(mach_task_self(), two, 2));
    CHECK(refs(port, MACH_PORT_RIGHT_SEND) == 1);

    mach_port_array_t list = 0;
    mach_msg_type_number_t count = 0;
    CHECK(!mach_ports_lookup(mach_task_self(), &list, &count) && count == 3);
    CHECK(list[0] == port && !list[1] && !list[2] && refs(port, MACH_PORT_RIGHT_SEND) == 2);
    CHECK(!mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, -2));

    // The registration holds a send right of its own: there are senders until it is replaced.
    mach_port_status_t status;
    mach_msg_type_number_t size = MACH_PORT_RECEIVE_STATUS_COUNT;
    CHECK(!mach_port_get_attributes(mach_task_self(), port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&status, &size));
    CHECK(status.mps_srights);
    CHECK(!mach_ports_register(mach_task_self(), 0, 0));
    size = MACH_PORT_RECEIVE_STATUS_COUNT;
    CHECK(!mach_port_get_attributes(mach_task_self(), port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&status, &size));
    CHECK(!status.mps_srights);

    mach_port_t bad[1] = {0x12345};
    CHECK(mach_ports_register(mach_task_self(), bad, 1) != KERN_SUCCESS);
    printf("fork ports passed\n");
    return 0;
}
