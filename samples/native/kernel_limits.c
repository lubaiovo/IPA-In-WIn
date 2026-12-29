// Limits an app can reach, as xnu-10002.81.5 sets them:
//   descriptors  bsd/sys/syslimits.h OPEN_MAX, kern_resource.c proc_limitgetcur_nofile
//   memory       osfmk/vm/vm_map.c vm_map_enter: a search uses the whole map
//   files        the same for MAP_SHARED data files
//   local        bsd/kern/uipc_usrreq.c uipc_send: the sender's high water counts
//   udp          bsd/netinet/udp_usrreq.c udp_recvspace, udp_ctlinput
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("line %d errno %d: %s\n", __LINE__, errno, #x); return 1; } } while (0)

static int descriptors(void) {
    int most = 0;
    size_t size = sizeof most;
    CHECK(!sysctlbyname("kern.maxfilesperproc", &most, &size, NULL, 0) && most == 10240);
    struct rlimit limit;
    CHECK(!getrlimit(RLIMIT_NOFILE, &limit) && limit.rlim_cur == 256);
    limit.rlim_cur = 3000;
    CHECK(!setrlimit(RLIMIT_NOFILE, &limit));
    int last = -1;
    while (last < 1999) CHECK((last = dup(0)) >= 0);
    CHECK(fcntl(last, F_GETFD) == 0 && fcntl(0, F_DUPFD, 2500) == 2500);
    CHECK(fcntl(0, F_DUPFD, 3000) == -1 && errno == EINVAL);
    limit.rlim_cur = 20000;
    if (limit.rlim_max >= limit.rlim_cur) {
        CHECK(!setrlimit(RLIMIT_NOFILE, &limit) && fcntl(0, F_DUPFD, 10239) == 10239);
        CHECK(fcntl(0, F_DUPFD, 10240) == -1 && errno == EINVAL);
    }
    puts("descriptors: 2000 open, last 10239");
    return 0;
}

static int memory(void) {
    const size_t part = (size_t)128 << 20;
    static void *kept[256];
    unsigned count = 0, low = 0;
    for (; count < 256; ++count) {
        void *p = mmap(NULL, part, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) break;
        kept[count] = p;
        if ((uintptr_t)p < 0x180000000) ++low;
        *(volatile char *)p = 1;
    }
    CHECK(count < 256 && errno == ENOMEM && low && count * (part >> 20) >= 5632);
    // vm_allocate searches the same map: what is left, then a part given back.
    vm_address_t address = 0;
    unsigned more = 0;
    while (more < 16 && !vm_allocate(mach_task_self(), &address, part, VM_FLAGS_ANYWHERE)) ++more;
    CHECK(more < 16 && vm_allocate(mach_task_self(), &address, part, VM_FLAGS_ANYWHERE) == KERN_NO_SPACE);
    for (unsigned i = 0; i < count; ++i)
        if ((uintptr_t)kept[i] < 0x180000000) { CHECK(!munmap(kept[i], part)); address = (uintptr_t)kept[i]; break; }
    vm_address_t again = 0;
    CHECK(!vm_allocate(mach_task_self(), &again, part, VM_FLAGS_ANYWHERE) && again == address);
    printf("memory: %u MiB, %u parts below the shared region\n", count * 128, low);
    return 0;
}

// LMDB and Realm map a whole database with MAP_SHARED. A map has no part of its
// own for files (vm_map_enter): four of 640 MiB fit an ordinary app.
static int files(void) {
    const size_t part = (size_t)640 << 20;
    const char *path = "/tmp/kernel-limits";
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, (off_t)(4 * part)));
    unsigned char *maps[4];
    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    for (unsigned i = 0; i < 4; ++i) {
        maps[i] = mmap(NULL, part, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)(i * part));
        CHECK(maps[i] != MAP_FAILED);
    }
    clock_gettime(CLOCK_MONOTONIC, &after);
    unsigned char byte = 0;
    for (unsigned i = 0; i < 4; ++i) {
        maps[i][part / 2] = (unsigned char)(40 + i);
        CHECK(pread(fd, &byte, 1, (off_t)(i * part + part / 2)) == 1 && byte == 40 + i);
        byte = (unsigned char)(60 + i);
        CHECK(pwrite(fd, &byte, 1, (off_t)(i * part + part - 1)) == 1 && maps[i][part - 1] == byte);
    }
    for (unsigned i = 0; i < 4; ++i) CHECK(!munmap(maps[i], part));
    for (unsigned i = 0; i < 4; ++i)
        CHECK(pread(fd, &byte, 1, (off_t)(i * part + part / 2)) == 1 && byte == 40 + i);
    CHECK(!close(fd) && !unlink(path));
    fprintf(stderr, "mapping took %.1f ms\n", (double)(after.tv_sec - before.tv_sec) * 1e3 + (double)(after.tv_nsec - before.tv_nsec) / 1e6);
    puts("files: 2560 MiB shared and coherent");
    return 0;
}

static int local(void) {
    static char data[40000];
    int pair[2], space = 65536;
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair) && !fcntl(pair[0], F_SETFL, O_NONBLOCK));
    CHECK(!setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &space, sizeof space));
    memset(data, 7, sizeof data);
    CHECK(write(pair[0], data, sizeof data) == sizeof data);
    size_t got = 0;
    while (got < sizeof data) {
        const ssize_t n = read(pair[1], data, sizeof data);
        CHECK(n > 0 && data[0] == 7 && data[n - 1] == 7);
        got += (size_t)n;
    }
    puts("local: 40000 bytes past the reader's high water");
    return 0;
}

static int udp(void) {
    static char data[1200];
    int value = 0;
    socklen_t size = sizeof value;
    const int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0), closed = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(a >= 0 && b >= 0 && closed >= 0);
    CHECK(!getsockopt(a, SOL_SOCKET, SO_RCVBUF, &value, &size) && value == 786896);
    CHECK(!getsockopt(a, SOL_SOCKET, SO_SNDBUF, &value, &size) && value == 9216);
    struct sockaddr_in here = {.sin_len = sizeof here, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in to_b = here, dead = here;
    CHECK(!bind(a, (struct sockaddr *)&here, sizeof here) && !bind(b, (struct sockaddr *)&here, sizeof here) &&
          !bind(closed, (struct sockaddr *)&here, sizeof here));
    size = sizeof to_b;
    CHECK(!getsockname(b, (struct sockaddr *)&to_b, &size));
    size = sizeof dead;
    CHECK(!getsockname(closed, (struct sockaddr *)&dead, &size) && !close(closed));
    // An unconnected socket does not hear that one of its destinations is closed.
    struct pollfd wait = {.fd = a, .events = POLLIN};
    for (int i = 0; i < 3; ++i) CHECK(sendto(a, "x", 1, 0, (struct sockaddr *)&dead, sizeof dead) == 1);
    CHECK(poll(&wait, 1, 300) == 0 && recv(a, data, sizeof data, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(sendto(a, "x", 1, 0, (struct sockaddr *)&dead, sizeof dead) == 1);
    // A connected one does, once.
    const int c = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(c >= 0 && !connect(c, (struct sockaddr *)&dead, sizeof dead) && send(c, "x", 1, 0) == 1);
    wait.fd = c;
    CHECK(poll(&wait, 1, 2000) == 1 && recv(c, data, sizeof data, MSG_DONTWAIT) == -1 && errno == ECONNREFUSED);
    // Nobody reads while 600 KB arrive.
    for (int i = 0; i < 500; ++i) CHECK(sendto(a, data, sizeof data, 0, (struct sockaddr *)&to_b, sizeof to_b) == sizeof data);
    int kept = 0;
    wait.fd = b;
    while (poll(&wait, 1, 300) == 1) { CHECK(recv(b, data, sizeof data, 0) == sizeof data); ++kept; }
    printf("udp: closed port told to the connected socket only, kept %d of 500\n", kept);
    return kept == 500 ? 0 : 1;
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    switch (argv[1][0]) {
        case 'd': return descriptors();
        case 'm': return memory();
        case 'f': return files();
        case 'l': return local();
        case 'u': return udp();
    }
    return 2;
}
