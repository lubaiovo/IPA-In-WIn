// XNU-10002.81.5 bsd/net/necp.h: NECP_CLIENT_PARAMETER_BOUND_INTERFACE is 9, the name of an interface. A path that is bound
// to one uses only its routes and is reported as scoped to it (necp_client.c necp_update_client_result); a name that no
// interface has is ignored (necp_client_parse_parameters). lo0 needs no route (necp.c necp_is_loopback).
// Network.framework asks this for the NAT64 prefixes of an interface (nw_nat64_copy_prefixes_async).
// A local address (LOCAL_ADDRESS 12, LOCAL_ENDPOINT 200) scopes the path to the interface that has it; without one there is
// no path (necp_find_matching_interface_index). Players that fetch from other viewers bind their connections like that.
// Build as an ordinary system sample; run with and without --network.
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int necp_open(int flags);
extern int necp_client_action(int fd, uint32_t action, void *id, size_t id_len, void *buffer, size_t buffer_size);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "NECP bound interface line %d errno=%d\n", __LINE__, errno); return 1; } } while (0)

enum { Add = 1, Remove = 2, CopyResult = 4, BoundInterface = 9, LocalAddress = 12, LocalEndpoint = 200 };
enum { Satisfied = 0x20, Local = 1, Scoped = 12 };
struct path { uint32_t flags, policy, scope, routed, interface; };

// `size` 0: no parameter for the interface. The other one is ALL_INTERFACES, which clients do not have.
static int path_from(int fd, const char *name, uint32_t size, uint8_t type, const struct in_addr *local, struct path *out) {
    uint8_t id[16], parameters[128] = {8, 1}, result[1024];
    size_t length = 6;
    if (size) {
        parameters[length] = BoundInterface;
        memcpy(parameters + length + 1, &size, 4);
        memcpy(parameters + length + 5, name, size);
        length += 5 + size;
    }
    if (local) { // the 28 bytes of a sockaddr union, after a prefix length in the packed LOCAL_ADDRESS
        const uint32_t bytes = type == LocalAddress ? 29 : 28;
        const struct sockaddr_in address = {.sin_len = sizeof address, .sin_family = AF_INET, .sin_port = htons(4096), .sin_addr = *local};
        parameters[length] = type;
        memcpy(parameters + length + 1, &bytes, 4);
        memcpy(parameters + length + 5 + (type == LocalAddress), &address, sizeof address);
        length += 5 + bytes;
    }
    CHECK(necp_client_action(fd, Add, id, sizeof id, parameters, length) == 0);
    const int n = necp_client_action(fd, CopyResult, id, sizeof id, result, sizeof result);
    CHECK(n > 0);
    memset(out, 0, sizeof *out);
    for (size_t at = 0; at + 5 <= (size_t)n;) {
        uint32_t bytes;
        memcpy(&bytes, result + at + 1, 4);
        CHECK(bytes <= (size_t)n - at - 5);
        const uint8_t *value = result + at + 5;
        switch (result[at]) {
        case 7: memcpy(&out->flags, value, 4); break;
        case 2: memcpy(&out->policy, value, 4); break;
        case 3: memcpy(&out->scope, value, 4); break;
        case 5: memcpy(&out->routed, value, 4); break;
        case 8: memcpy(&out->interface, value + 4, 4); break; // after the generation
        }
        at += 5 + bytes;
    }
    CHECK(necp_client_action(fd, Remove, id, sizeof id, NULL, 0) == 0);
    return 0;
}

static int path(int fd, const char *name, uint32_t size, struct path *out) { return path_from(fd, name, size, 0, NULL, out); }

int main(void) {
    const int fd = necp_open(0);
    CHECK(fd >= 0);
    struct path plain, bound, loopback;
    CHECK(path(fd, NULL, 0, &plain) == 0);
    CHECK(path(fd, "none9", 6, &bound) == 0);
    CHECK(!memcmp(&bound, &plain, sizeof plain));
    CHECK(path(fd, "lo0", 3, &bound) == 0); // without its end the name is "lo"
    CHECK(!memcmp(&bound, &plain, sizeof plain));
    CHECK(path(fd, "lo0", 4, &loopback) == 0);
    const uint32_t lo0 = if_nametoindex("lo0");
    CHECK(loopback.flags == (Satisfied | Local | 2) && loopback.policy == Scoped);
    CHECK(loopback.scope == lo0 && loopback.routed == lo0 && loopback.interface == lo0);
    char name[IFNAMSIZ] = "";
    if (plain.flags & Satisfied) { // the default route, then the same path scoped to its interface
        CHECK(plain.policy == 0 && !plain.scope && if_indextoname(plain.routed, name));
        CHECK(path(fd, name, (uint32_t)strlen(name) + 1, &bound) == 0);
        CHECK(bound.flags == plain.flags && bound.policy == Scoped);
        CHECK(bound.scope == plain.routed && bound.routed == plain.routed && bound.interface == plain.routed);
    }
    struct in_addr own = {htonl(INADDR_LOOPBACK)}, foreign = {htonl(0xc0000201)}, any = {0}; // 192.0.2.1 is documentation
    const uint8_t types[] = {LocalAddress, LocalEndpoint};
    for (int i = 0; i < 2; ++i) {
        struct path local;
        CHECK(path_from(fd, NULL, 0, types[i], &any, &local) == 0 && !memcmp(&local, &plain, sizeof plain));
        CHECK(path_from(fd, NULL, 0, types[i], &own, &local) == 0 && !memcmp(&local, &loopback, sizeof loopback));
        CHECK(path_from(fd, NULL, 0, types[i], &foreign, &local) == 0);
        CHECK(!(local.flags & Satisfied) && !local.policy && !local.routed && !local.interface);
        if (!*name) continue;
        CHECK(path_from(fd, name, (uint32_t)strlen(name) + 1, types[i], &foreign, &local) == 0);
        CHECK(!(local.flags & Satisfied) && !local.routed);
        struct ifaddrs *all, *each;
        CHECK(getifaddrs(&all) == 0);
        for (each = all; each; each = each->ifa_next)
            if (each->ifa_addr && each->ifa_addr->sa_family == AF_INET && !strcmp(each->ifa_name, name)) break;
        CHECK(each);
        const struct in_addr mine = ((const struct sockaddr_in *)each->ifa_addr)->sin_addr;
        freeifaddrs(all);
        CHECK(path_from(fd, NULL, 0, types[i], &mine, &local) == 0 && !memcmp(&local, &bound, sizeof bound));
        CHECK(path_from(fd, name, (uint32_t)strlen(name) + 1, types[i], &mine, &local) == 0 && !memcmp(&local, &bound, sizeof bound));
    }
    printf("NECP bound interface: lo0 local, unknown names ignored, %s\n", *name ? "default route scoped" : "no other route");
    return 0;
}
