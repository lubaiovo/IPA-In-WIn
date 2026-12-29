// configd's network information through the original libsystem_configuration
// (nwi_state_copy and its accessors): every listed interface must exist in
// getifaddrs with an address of the listed family, the lists must end where
// nwi_ifstate_get_next stops, and the interface names must match the lists.
// Run with --network; without it the device has no network information and
// its one interface is lo0 (xnu if_loop.c loopattach, in6_ifattach.c).
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/sockio.h>
#include <unistd.h>

typedef struct _nwi_state *nwi_state_t;
typedef struct _nwi_ifstate *nwi_ifstate_t;
extern nwi_state_t nwi_state_copy(void);
extern void nwi_state_release(nwi_state_t);
extern nwi_ifstate_t nwi_state_get_first_ifstate(nwi_state_t, int af);
extern nwi_ifstate_t nwi_ifstate_get_next(nwi_ifstate_t, int af);
extern nwi_ifstate_t nwi_state_get_ifstate(nwi_state_t, const char *name);
extern const char *nwi_ifstate_get_ifname(nwi_ifstate_t);
extern uint64_t nwi_ifstate_get_flags(nwi_ifstate_t);
extern uint32_t nwi_ifstate_get_reachability_flags(nwi_ifstate_t);
extern uint32_t nwi_state_get_reachability_flags(nwi_state_t, int af);
extern uint64_t nwi_state_get_generation(nwi_state_t);
extern unsigned int nwi_state_get_interface_names(nwi_state_t, const char **names, unsigned int count);

static int has_address(const char *name, int af) {
    struct ifaddrs *list, *item;
    int found = 0;
    if (getifaddrs(&list)) return 0;
    for (item = list; item; item = item->ifa_next)
        if (item->ifa_addr && item->ifa_addr->sa_family == af && !strcmp(item->ifa_name, name)) found = 1;
    freeifaddrs(list);
    return found;
}

// if.c::ifconf emits variable-length ifreqs, never a partial record.
static int check_ifconf(int online) {
    _Static_assert(sizeof(struct ifconf) == 12 && sizeof(struct ifreq) == 32, "Darwin ifconf");
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    char buffer[32768];
    memset(buffer, 0xef, sizeof buffer);
    struct ifconf conf = {.ifc_len = sizeof(struct ifreq), .ifc_buf = buffer};
    if (ioctl(fd, SIOCGIFCONF, &conf) || conf.ifc_len || (unsigned char)buffer[0] != 0xef) return 0;
    conf.ifc_len = sizeof buffer - 1;
    if (ioctl(fd, SIOCGIFCONF, &conf) || close(fd) || conf.ifc_len < 0 || conf.ifc_len >= sizeof buffer ||
        conf.ifc_buf != buffer || (unsigned char)buffer[conf.ifc_len] != 0xef) return 0;
    int links = 0, ipv4 = 0;
    for (int offset = 0; offset < conf.ifc_len;) {
        struct ifreq item;
        if (conf.ifc_len - offset < sizeof item) return 0;
        memcpy(&item, buffer + offset, sizeof item);
        int length = _SIZEOF_ADDR_IFREQ(item);
        if (length > conf.ifc_len - offset || !memchr(item.ifr_name, 0, IFNAMSIZ)) return 0;
        int family = item.ifr_addr.sa_family;
        if (family == AF_LINK) ++links;
        else if (!has_address(item.ifr_name, family)) return 0;
        if (family == AF_INET) ++ipv4;
        offset += length;
    }
    return online ? links && ipv4 : links == 1 && ipv4 == 1;
}

// Apps read the first entry of getifaddrs without a check: it is never empty.
static int check_loopback(int online) {
    struct ifaddrs *list = NULL, *item;
    if (getifaddrs(&list) || !list) return 0;
    int link = 0, v4 = 0, v6 = 0, local = 0, others = 0;
    for (item = list; item; item = item->ifa_next) {
        if (strcmp(item->ifa_name, "lo0")) { ++others; continue; }
        const struct sockaddr *a = item->ifa_addr, *mask = item->ifa_netmask;
        if ((item->ifa_flags & 0xffff) != (IFF_UP | IFF_LOOPBACK | IFF_RUNNING | IFF_MULTICAST)) return 0;
        if (a->sa_family == AF_LINK) {
            const struct if_data *data = item->ifa_data;
            link += data && data->ifi_type == 24 && data->ifi_mtu == 16384;
        } else if (a->sa_family == AF_INET) {
            v4 += ((const struct sockaddr_in *)a)->sin_addr.s_addr == htonl(INADDR_LOOPBACK) &&
                  ((const struct sockaddr_in *)mask)->sin_addr.s_addr == htonl(0xff000000);
        } else if (a->sa_family == AF_INET6) {
            const struct in6_addr *in6 = &((const struct sockaddr_in6 *)a)->sin6_addr;
            v6 += IN6_IS_ADDR_LOOPBACK(in6);
            local += IN6_IS_ADDR_LINKLOCAL(in6);
        }
    }
    freeifaddrs(list);
    char name[IF_NAMESIZE];
    const unsigned index = if_nametoindex("lo0");
    if (!index || !if_indextoname(index, name) || strcmp(name, "lo0")) return 0;
    return link == 1 && v4 == 1 && v6 == 1 && (online ? others > 0 : local == 1 && !others);
}

int main(void) {
    nwi_state_t state = nwi_state_copy();
    if (!check_ifconf(state != NULL)) return 2;
    if (!check_loopback(state != NULL)) return 3;
    if (!state) {
        printf("no network information\n");
        return 1;
    }
    int failures = 0, listed = 0;
    for (int f = 0; f < 2; ++f) {
        const int af = f ? AF_INET6 : AF_INET;
        const uint64_t family_flag = f ? 2 : 1;  // NWI_IFSTATE_FLAGS_HAS_IPV6 / HAS_IPV4
        int count = 0;
        for (nwi_ifstate_t i = nwi_state_get_first_ifstate(state, af); i; i = nwi_ifstate_get_next(i, af)) {
            const char *name = nwi_ifstate_get_ifname(i);
            const uint64_t flags = nwi_ifstate_get_flags(i);
            const int ok = has_address(name, af) && (flags & family_flag) && nwi_ifstate_get_reachability_flags(i) == 2 &&
                           nwi_state_get_ifstate(state, name) != NULL;
            failures += !ok;
            ++count;
            if (count > 64) { printf("unterminated list\n"); return 1; }
        }
        const uint32_t reach = nwi_state_get_reachability_flags(state, af);
        if (reach != (count ? 2u : 0u)) ++failures;
        if (af == AF_INET && !count) ++failures;  // the host's default route
        listed += count;
        printf("family %d: %d interface%s%s\n", af, count, count == 1 ? "" : "s", reach ? ", reachable" : "");
    }
    const char *names[32];
    const unsigned int n = nwi_state_get_interface_names(state, names, 32);
    for (unsigned int k = 0; k < n; ++k)
        if (!nwi_state_get_ifstate(state, names[k])) ++failures;
    if (!n || (int)n > listed) ++failures;
    printf("interface names %u, generation %s, failures %d\n", n, nwi_state_get_generation(state) ? "set" : "zero", failures);
    nwi_state_release(state);
    return failures != 0;
}
