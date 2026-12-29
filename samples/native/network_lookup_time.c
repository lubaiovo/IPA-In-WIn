// getaddrinfo on names of the public network, for each family: what it answers and how long it takes.
// libinfo's mdns module waits for one answer of every record type it asked for. A name that is an alias of a name
// without IPv6 addresses gets that answer only if the aliases are followed by "no such record" (mDNSCore gives it).
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>

int main(int argc, char **argv) {
    static const int families[] = {AF_UNSPEC, AF_INET, AF_INET6};
    for (int i = 1; i < argc; ++i) for (int f = 0; f < 3; ++f) {
        struct addrinfo hints = {.ai_family = families[f], .ai_socktype = SOCK_STREAM}, *list = NULL;
        const unsigned long long from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const int error = getaddrinfo(argv[i], "443", &hints, &list);
        const unsigned long long ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / 1000000;
        int v4 = 0, v6 = 0;
        for (struct addrinfo *p = list; p; p = p->ai_next) p->ai_family == AF_INET ? ++v4 : ++v6;
        if (list) freeaddrinfo(list);
        printf("%s family=%d error=%d v4=%d v6=%d ms=%llu\n", argv[i], families[f], error, v4, v6, ms);
    }
    return 0;
}
