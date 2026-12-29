// sys/sockio.h SIOCGIFFLAGS / SIOCGIFMTU: compare ifreq with getifaddrs (NET_RT_IFLIST).
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>

#ifdef CHECK_MTU
// XNU 10002.81.5 net/if_private.h, sys/sockio.h. Each of these
// requests overwrites one 32-bit member, leaving the rest of ifreq intact.
static const unsigned long properties[] = {
    _IOWR('i', 157, struct ifreq), _IOWR('i', 204, struct ifreq),
    _IOWR('i', 173, struct ifreq), _IOWR('i', 160, struct ifreq)
};
static int check_properties(int fd, const struct ifreq *base, const struct if_data *data) {
    for (unsigned i = 0; i < sizeof properties / sizeof properties[0]; ++i) {
        // Windows may have no NLM cost policy for a disconnected adapter.
        // Loopback has no cost under any host metering configuration.
        if (data && i == 3 && !(base->ifr_flags & IFF_LOOPBACK)) continue;
        struct ifreq req = *base;
        memset(&req.ifr_ifru, 0x5a, sizeof req.ifr_ifru);
        struct ifreq expected = req;
        int rc = ioctl(fd, properties[i], &req);
        if (!data) {
            if (rc != -1 || errno != ENXIO) return 10 + i;
            continue;
        }
        unsigned type = data->ifi_type == 24 ? 1 : data->ifi_type == 6 ? 2 : data->ifi_type == 71 ? 3 : 0;
        expected.ifr_mtu = i == 2 ? type : 0;
        if (rc || memcmp(&req, &expected, sizeof req)) return 14 + i;
    }
    return 0;
}
#endif

int main(int argc, char **argv) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq req;
    memset(&req, 'z', sizeof req);
    if (fd < 0 || ioctl(fd, SIOCGIFFLAGS, &req) != -1 || errno != ENXIO) return 1;
#ifdef CHECK_MTU
    if (ioctl(fd, SIOCGIFMTU, &req) != -1 || errno != ENXIO) return 6;
#endif
    if (argc == 1) {
        strcpy(req.ifr_name, "en0"); // only lo0 is attached without a network
        if (ioctl(fd, SIOCGIFFLAGS, &req) != -1 || errno != ENXIO) return 2;
#ifdef CHECK_MTU
        if (ioctl(fd, SIOCGIFMTU, &req) != -1 || errno != ENXIO) return 7;
        int error = check_properties(fd, &req, NULL);
        if (error) return error;
#endif
        puts("ifflags offline ENXIO");
    }
    {
        struct ifaddrs *list;
        if (getifaddrs(&list) || !list) return 3;
        int count = 0;
        for (struct ifaddrs *a = list; a; a = a->ifa_next) {
            if (!a->ifa_name || !a->ifa_addr || a->ifa_addr->sa_family != AF_LINK) continue;
            memset(&req, 'z', sizeof req);
            strlcpy(req.ifr_name, a->ifa_name, sizeof req.ifr_name);
            struct ifreq expected = req;
            expected.ifr_name[IFNAMSIZ-1] = 0;
            expected.ifr_flags = a->ifa_flags;
            if (ioctl(fd, SIOCGIFFLAGS, &req) || memcmp(&req, &expected, sizeof req)) return 4;
            printf("%s %04x\n", req.ifr_name, (unsigned short)req.ifr_flags);
#ifdef CHECK_MTU
            if (!a->ifa_data) return 8;
            int error = check_properties(fd, &req, a->ifa_data);
            if (error) return error;
            expected.ifr_mtu = ((const struct if_data *)a->ifa_data)->ifi_mtu;
            if (ioctl(fd, SIOCGIFMTU, &req) || memcmp(&req, &expected, sizeof req)) return 9;
            printf("mtu %u\n", (unsigned)req.ifr_mtu);
#endif
            ++count;
        }
        freeifaddrs(list);
        if (!count || (argc == 1 && count != 1)) return 5;
        puts("ifflags match getifaddrs");
    }
    close(fd);
    return 0;
}
