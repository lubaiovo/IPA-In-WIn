// XNU-10002.81.5 bsd/net/necp_client.c necp_client_parse_parameters:
// PROHIBIT_INTERFACE (100) and REQUIRE_IF_TYPE (111) only remove interfaces
// from path selection. On a device without a routable interface (offline),
// a path that is unsatisfied without them stays unsatisfied with them.
// Build as an ordinary system sample; run without --network.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int necp_open(int flags);
extern int necp_client_action(int fd, uint32_t action, void *id, size_t id_len,
                              void *buffer, size_t buffer_size);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "NECP offline restriction line %d errno=%d\n", __LINE__, errno); return 1; \
} } while (0)

enum { Add = 1, Remove = 2, CopyParameters = 3, CopyResult = 4 };
enum { ProhibitInterface = 100, RequireInterfaceType = 111, RemoteEndpoint = 201 };
struct bytes { uint8_t data[1024]; size_t size; };

static int append(struct bytes *b, uint8_t type, const void *value, uint32_t length) {
    CHECK(length <= sizeof b->data - 5 && b->size <= sizeof b->data - 5 - length);
    b->data[b->size++] = type;
    memcpy(b->data + b->size, &length, 4); b->size += 4;
    if (length) memcpy(b->data + b->size, value, length);
    b->size += length;
    return 0;
}

// The result without the client UUID (type 1), which differs per client.
static int path(int fd, const struct bytes *parameters, struct bytes *out) {
    uint8_t id[16];
    struct bytes result = {0};
    CHECK(necp_client_action(fd, Add, id, sizeof id, (void *)parameters->data, parameters->size) == 0);
    CHECK(necp_client_action(fd, CopyParameters, id, sizeof id, result.data, sizeof result.data) == (int)parameters->size);
    CHECK(!memcmp(parameters->data, result.data, parameters->size));
    int n = necp_client_action(fd, CopyResult, id, sizeof id, result.data, sizeof result.data);
    CHECK(n > 0 && n <= (int)sizeof result.data);
    out->size = 0;
    int satisfied = -1;
    for (size_t at = 0; at < (size_t)n;) {
        CHECK((size_t)n - at >= 5);
        uint32_t length;
        memcpy(&length, result.data + at + 1, 4);
        CHECK(length <= (size_t)n - at - 5);
        const uint8_t type = result.data[at];
        if (type == 7) {
            uint32_t flags;
            CHECK(length == 4);
            memcpy(&flags, result.data + at + 5, 4);
            satisfied = (flags & 0x20) != 0; // NECP_CLIENT_RESULT_FLAG_SATISFIED
        }
        if (type != 1) CHECK(append(out, type, result.data + at + 5, length) == 0);
        at += 5 + length;
    }
    CHECK(satisfied == 0);
    CHECK(necp_client_action(fd, Remove, id, sizeof id, NULL, 0) == 0);
    return 0;
}

int main(void) {
    int fd = necp_open(0);
    CHECK(fd >= 0);
    // necp_client_endpoint is the 28-byte sockaddr union: 192.0.2.1:443.
    const uint8_t endpoint[28] = {16, 2, 1, 187, 192, 0, 2, 1};
    struct bytes plain = {0}, restricted = {0}, base = {0}, actual = {0};
    CHECK(append(&plain, RemoteEndpoint, endpoint, sizeof endpoint) == 0);
    restricted = plain;
    CHECK(append(&restricted, ProhibitInterface, "en0", 4) == 0);
    CHECK(append(&restricted, ProhibitInterface, "pdp_ip0", 8) == 0);
    const uint8_t wifi = 2; // IFRTYPE_FUNCTIONAL_WIFI_INFRA
    CHECK(append(&restricted, RequireInterfaceType, &wifi, 1) == 0);
    CHECK(path(fd, &plain, &base) == 0);
    CHECK(path(fd, &restricted, &actual) == 0);
    CHECK(actual.size == base.size && !memcmp(actual.data, base.data, base.size));
    // necp.h FLAGS: MULTIPATH | ONLY_PRIMARY_REQUIRES_TYPE | FALLBACK_TRAFFIC.
    // Preserve the TLVs and never create a route for the remote endpoint.
    const uint32_t flags = 0x1 | 0x100 | 0x2000;
    CHECK(append(&restricted, 250, &flags, sizeof flags) == 0);
    CHECK(path(fd, &restricted, &actual) == 0);
    CHECK(actual.size == base.size && !memcmp(actual.data, base.data, base.size));
    printf("NECP offline interface restrictions accepted; path unsatisfied as without them\n");
    return 0;
}
