// sys/sockio.h SIOCGIFFLAGS: compare ifreq with getifaddrs (NET_RT_IFLIST).
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq req;
    memset(&req, 'z', sizeof req);
    if (fd < 0 || ioctl(fd, SIOCGIFFLAGS, &req) != -1 || errno != ENXIO) return 1;
    if (argc == 1) {
        strcpy(req.ifr_name, "lo0");
        if (ioctl(fd, SIOCGIFFLAGS, &req) != -1 || errno != ENXIO) return 2;
        puts("ifflags offline ENXIO");
    } else {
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
            ++count;
        }
        freeifaddrs(list);
        if (!count) return 5;
        puts("ifflags match getifaddrs");
    }
    close(fd);
    return 0;
}
