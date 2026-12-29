// xnu-10002.81.5 vm/vm_user.c::mach_memory_entry_ownership and
// vm/vm_object.c::vm_object_ownership_change: a task that may transfer memory
// ownership moves an object it made to another task's ledgers. WebKit's GPU
// process does this with the memory it shares with a page's process.
// Build twice, give the server com.apple.private.memory.ownership_transfer and
// run it with --client-app CLIENT -- serve.
#include <mach/mach.h>
#include <mach/vm_statistics.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t task_create_identity_token(task_t, mach_port_t *);
extern kern_return_t mach_memory_entry_ownership(mach_port_t, mach_port_t, int, int);
extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *, memory_object_offset_t, vm_prot_t,
                                               mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "memory entry ownership pid=%d line %d: %s\n", getpid(), __LINE__, #x); return 1; \
} } while (0)

enum { AllocatePurgable = 2, ShareReadWrite = 0x400003, Pages = 3 };
enum { Keep = -1, None = 0, Network = 2, Media = 3, NoFootprint = 1, NoFootprintForDebug = 2 };
static char service[] = "dev.ipaworkbench.memory-entry-ownership";

struct token_message { mach_msg_header_t header; mach_msg_body_t body; mach_msg_port_descriptor_t token; };
struct step_message { mach_msg_header_t header; int step; };
struct ledgers { int64_t purgeable, network, media, media_hidden; };

static int read_ledgers(struct ledgers *out) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    CHECK(task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS &&
          count >= TASK_VM_INFO_REV3_COUNT);
    *out = (struct ledgers){info.ledger_purgeable_nonvolatile, info.ledger_tag_network_nonvolatile,
                            info.ledger_tag_media_footprint, info.ledger_tag_media_nofootprint};
    return 0;
}

// What this task is charged with beyond `base`.
static int charged(const struct ledgers *base, int64_t purgeable, int64_t network, int64_t media, int64_t hidden) {
    struct ledgers now;
    if (read_ledgers(&now)) return 0;
    const int64_t got[] = {now.purgeable - base->purgeable, now.network - base->network,
                           now.media - base->media, now.media_hidden - base->media_hidden};
    const int64_t want[] = {purgeable, network, media, hidden};
    if (!memcmp(got, want, sizeof got)) return 1;
    fprintf(stderr, "pid %d charged %lld %lld %lld %lld, expected %lld %lld %lld %lld\n", getpid(), got[0], got[1],
            got[2], got[3], want[0], want[1], want[2], want[3]);
    return 0;
}

static int make_object(mach_vm_address_t *address, mach_port_t *entry) {
    memory_object_size_t span = Pages * vm_page_size;
    CHECK(mach_vm_allocate(mach_task_self(), address, span, VM_FLAGS_ANYWHERE | AllocatePurgable) == KERN_SUCCESS);
    memset((void *)*address, 0x5a, span);
    CHECK(mach_make_memory_entry_64(mach_task_self(), &span, *address, ShareReadWrite, entry, MACH_PORT_NULL) ==
          KERN_SUCCESS && span == Pages * vm_page_size);
    return 0;
}

static int listen(mach_port_t *port) {
    CHECK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, port) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(mach_task_self(), *port, *port, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    return 0;
}

static int send_step(mach_port_t to, int step) {
    struct step_message message = {.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof message, .msgh_remote_port = to, .msgh_id = 9100}, .step = step};
    CHECK(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof message, 0, 0, 5000, 0) == MACH_MSG_SUCCESS);
    return 0;
}

static int wait_step(mach_port_t from, int step) {
    struct { struct step_message message; mach_msg_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof received, from, 20000, 0) ==
          MACH_MSG_SUCCESS);
    CHECK(received.message.header.msgh_id == 9100 && received.message.step == step);
    return 0;
}

static int serve(mach_port_t bootstrap) {
    const int64_t span = Pages * vm_page_size;
    mach_port_t local, entry, mine;
    CHECK(!listen(&local) && bootstrap_register(bootstrap, service, local) == KERN_SUCCESS);
    struct { struct token_message message; mach_msg_trailer_t trailer; } hello = {0};
    CHECK(mach_msg(&hello.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof hello, local, 20000, 0) ==
          MACH_MSG_SUCCESS);
    const mach_port_t client = hello.message.header.msgh_remote_port, theirs = hello.message.token.name;
    CHECK(task_create_identity_token(mach_task_self(), &mine) == KERN_SUCCESS);
    struct ledgers base;
    CHECK(!read_ledgers(&base));
    mach_vm_address_t address = 0;
    CHECK(!make_object(&address, &entry) && charged(&base, span, 0, 0, 0));
    const struct { mach_port_t owner; int tag, flags; } moves[] = {
        {theirs, Media, 0}, {theirs, Keep, NoFootprint}, {MACH_PORT_NULL, Keep, NoFootprintForDebug},
        {theirs, Network, 0}, {theirs, None, 0}};
    for (int step = 0; step < 5; ++step) {
        CHECK(mach_memory_entry_ownership(entry, moves[step].owner, moves[step].tag, moves[step].flags) == KERN_SUCCESS);
        CHECK(charged(&base, 0, 0, 0, 0)); // the maker still maps it, and is not charged for it
        CHECK(!send_step(client, step) && !wait_step(local, step));
    }
    // The data did not move, and the maker can take the object back.
    CHECK(((unsigned char *)address)[vm_page_size + 5] == 0x5a);
    CHECK(mach_memory_entry_ownership(entry, mine, Media, 0) == KERN_SUCCESS && charged(&base, 0, 0, span, 0));
    CHECK(!send_step(client, 5) && !wait_step(local, 5));
    printf("memory entry ownership server: moved to the client and back\n");
    fflush(stdout);
    CHECK(!send_step(client, 6)); // the host ends this task when the client is done
    return 0;
}

static int call(mach_port_t bootstrap) {
    const int64_t span = Pages * vm_page_size;
    mach_port_t local, remote = MACH_PORT_NULL, mine, entry;
    int status = 1102; // BOOTSTRAP_UNKNOWN_SERVICE
    for (int attempt = 0; attempt < 1000 && status == 1102; ++attempt)
        if ((status = bootstrap_look_up(bootstrap, service, &remote)) == 1102) usleep(10000);
    CHECK(status == KERN_SUCCESS && !listen(&local));
    CHECK(task_create_identity_token(mach_task_self(), &mine) == KERN_SUCCESS);
    // Without the entitlement: its own memory only, and never out of the footprint.
    struct ledgers first;
    mach_vm_address_t address = 0;
    CHECK(!read_ledgers(&first) && !make_object(&address, &entry));
    CHECK(mach_memory_entry_ownership(entry, mine, Media, 0) == KERN_SUCCESS && charged(&first, 0, 0, span, 0));
    CHECK(mach_memory_entry_ownership(entry, mine, Media, NoFootprint) == KERN_NO_ACCESS);
    CHECK(mach_memory_entry_ownership(entry, mine, Network, 0) == KERN_NO_ACCESS);
    CHECK(charged(&first, 0, 0, span, 0));
    struct ledgers base;
    CHECK(!read_ledgers(&base));
    struct token_message hello = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof hello, .msgh_remote_port = remote, .msgh_local_port = local, .msgh_id = 9099},
        .body = {.msgh_descriptor_count = 1},
        .token = {.name = mine, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}};
    CHECK(mach_msg(&hello.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof hello, 0, 0, 5000, 0) == MACH_MSG_SUCCESS);
    const int64_t want[6][4] = {{0, 0, span, 0}, {0, 0, 0, span}, {0, 0, 0, span}, {0, span, 0, 0}, {span, 0, 0, 0}, {0}};
    for (int step = 0; step < 6; ++step) {
        CHECK(!wait_step(local, step));
        CHECK(charged(&base, want[step][0], want[step][1], want[step][2], want[step][3]));
        CHECK(!send_step(remote, step));
    }
    CHECK(!wait_step(local, 6));
    printf("memory entry ownership client: charged for the server's memory until it was taken back\n");
    return 0;
}

int main(int argc, char **argv) {
    mach_port_t bootstrap = MACH_PORT_NULL;
    CHECK(task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &bootstrap) == KERN_SUCCESS);
    return argc > 1 && !strcmp(argv[1], "serve") ? serve(bootstrap) : call(bootstrap);
}
