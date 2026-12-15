// xnu-10002.81.5 bsd/net/necp_client.c necp_client_add_flow with a statistics
// request: necp_arena_initialize maps the per-descriptor stats arena, and
// necp_client_stats_bufreq hands out one necp_all_stats (152 bytes) per flow
// registration for TCP/UDP/QUIC version 1. Its errors are ignored and leave
// the request unchanged. The buffer is limited to 4 * 60 bytes.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int necp_open(int flags);
extern int necp_client_action(int fd, uint32_t action, void *id, size_t id_len, void *buffer, size_t buffer_size);

enum { Add = 1, Remove = 2, AddFlow = 17, RemoveFlow = 18 };

struct flow_stats { uint32_t type, version, size; uint64_t addr; };
struct add_flow {
    uint8_t agent[16], registration[16];
    uint16_t flags, count;
    struct flow_stats stats;
} __attribute__((packed));

static int add(int fd, uint8_t client[16], uint32_t type, uint32_t size, struct add_flow *out) {
    memset(out, 0, sizeof *out);
    out->count = 1;
    out->stats.type = type;
    out->stats.version = 1;
    out->stats.size = size;
    out->stats.addr = 0x1234;
    return necp_client_action(fd, AddFlow, client, 16, out, sizeof *out) == 0 ? 0 : errno;
}

int main(void) {
    int fd = necp_open(0);
    uint8_t client[16], parameters[9] = {250, 4, 0, 0, 0, 0, 0, 0, 0}; // NECP_CLIENT_PARAMETER_FLAGS = 0
    if (fd < 0 || necp_client_action(fd, Add, client, 16, parameters, sizeof parameters)) {
        printf("necp setup errno=%d\n", errno);
        return 1;
    }
    struct add_flow tcp, udp, bad, again;
    const int e1 = add(fd, client, 1, 152, &tcp);
    const int e2 = add(fd, client, 2, 152, &udp);
    const int e3 = add(fd, client, 1, 100, &bad);
    const uint32_t *header = (const uint32_t *)(uintptr_t)tcp.stats.addr;
    const int mapped = tcp.stats.addr && tcp.stats.addr != 0x1234 && header[0] == 1 && header[1] == 1 && header[2] == 0;
    ((volatile uint8_t *)(uintptr_t)tcp.stats.addr)[151] = 7; // the ustats object is writable
    const int distinct = udp.stats.addr && udp.stats.addr != tcp.stats.addr &&
                         ((const uint32_t *)(uintptr_t)udp.stats.addr)[0] == 2;
    const int registration = tcp.registration[9] & 1; // flow bit of the registration id
    uint64_t freed = tcp.stats.addr;
    const int removed = necp_client_action(fd, RemoveFlow, tcp.registration, 16, NULL, 0);
    const int e4 = add(fd, client, 3, 152, &again);
    uint8_t large[241] = {0};
    const int e5 = necp_client_action(fd, AddFlow, client, 16, large, sizeof large) == 0 ? 0 : errno;
    printf("necp flow stats add=%d/%d/%d mapped=%d distinct=%d registration=%d bad_addr=%#llx removed=%d reuse=%d/%d large=%d\n",
           e1, e2, e3, mapped, distinct, registration, (unsigned long long)bad.stats.addr, removed, e4,
           again.stats.addr == freed, e5);
    necp_client_action(fd, Remove, client, 16, NULL, 0);
    close(fd);
    return 0;
}
