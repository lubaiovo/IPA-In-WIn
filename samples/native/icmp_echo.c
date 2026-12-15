// Unprivileged ICMP datagram socket (xnu-10002.81.5 netinet/ip_icmp.c
// icmp_dgram_usrreqs): echo to the loopback address, the reply arrives with
// its IP header as rip_input queues it, plus the send-side checks.
#include <errno.h>
#include <netinet/in.h>
#include <netinet/in_systm.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static uint16_t checksum(const void *data, size_t size) {
    const uint8_t *p = data;
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < size; i += 2) sum += (uint32_t)(p[i] | p[i + 1] << 8);
    if (size & 1) sum += p[size - 1];
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

int main(void) {
    const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (s < 0) { printf("socket errno=%d\n", errno); return 1; }
    int ttl = 0;
    socklen_t length = sizeof ttl;
    if (getsockopt(s, IPPROTO_IP, IP_TTL, &ttl, &length) || ttl != 64) return 2;

    struct sockaddr_in to = {.sin_len = sizeof to, .sin_family = AF_INET};
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // icmp_dgram_ok: a redirect may not be sent; ICMP_MINLEN is 8 bytes.
    uint8_t redirect[8] = {ICMP_REDIRECT};
    if (sendto(s, redirect, sizeof redirect, 0, (struct sockaddr *)&to, sizeof to) != -1 || errno != EPERM) return 3;
    if (sendto(s, redirect, 4, 0, (struct sockaddr *)&to, sizeof to) != -1 || errno != EINVAL) return 4;

    uint8_t request[8 + 16];
    struct icmp *echo = (struct icmp *)request;
    memset(request, 0, sizeof request);
    echo->icmp_type = ICMP_ECHO;
    echo->icmp_id = htons(0x1234);
    echo->icmp_seq = htons(7);
    memcpy(request + 8, "ipa-runner ping!", 16);
    echo->icmp_cksum = checksum(request, sizeof request);
    if (sendto(s, request, sizeof request, 0, (struct sockaddr *)&to, sizeof to) != (ssize_t)sizeof request) return 5;

    struct pollfd wait = {.fd = s, .events = POLLIN};
    if (poll(&wait, 1, 5000) != 1 || !(wait.revents & POLLIN)) return 6;
    uint8_t packet[256];
    struct sockaddr_in from;
    socklen_t from_length = sizeof from;
    const ssize_t received = recvfrom(s, packet, sizeof packet, 0, (struct sockaddr *)&from, &from_length);
    if (received < (ssize_t)(20 + sizeof request)) return 7;
    const struct ip *ip = (const struct ip *)packet;
    const size_t header = (size_t)ip->ip_hl << 2;
    const struct icmp *reply = (const struct icmp *)(packet + header);
    const size_t icmp_length = (size_t)received - header;
    // ip_input leaves ip_len in host order without the header length.
    if (ip->ip_v != 4 || header != 20 || ip->ip_p != IPPROTO_ICMP || ip->ip_len != icmp_length) return 8;
    if (reply->icmp_type != ICMP_ECHOREPLY || reply->icmp_code != 0 || ntohs(reply->icmp_id) != 0x1234 ||
        ntohs(reply->icmp_seq) != 7 || checksum(reply, icmp_length) != 0 ||
        icmp_length != sizeof request || memcmp((const uint8_t *)reply + 8, request + 8, 16)) return 9;
    if (from.sin_family != AF_INET || from.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) return 10;
    close(s);
    printf("icmp echo reply from loopback id=0x1234 seq=7 bytes=%zd, redirect EPERM, short EINVAL\n", received);
    return 0;
}
