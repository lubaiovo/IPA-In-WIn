// Calls that applications make once in a while. xnu-10002.81.5: bsd/kern/sys_socket.c,
// uipc_socket.c, tcp_usrreq.c, kern_time.c, kern_resource.c, subr_xxx.c nosys, dev/memdev.c,
// kern_mman.c, vfs_vnops.c; osfmk/kern/thread_act.c, thread_policy.c, task_policy.c, host.c,
// task.c, clock_oldops.c, ipc_tt.c, ipc/mach_port.c, vm/vm_map.c; kern_aio.c.
#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach/clock.h>
#include <mach/mach.h>
#include <mach/task_policy.h>
#include <mach/thread_policy.h>
#include <net/if.h>
#include <netinet/icmp6.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "kernel gaps line %d: %s (errno %d)\n", __LINE__, #expr, errno); return 1; } } while (0)
#define FAILS(call, code) CHECK((errno = 0, (call) == -1) && errno == (code))

static atomic_int alarms, bad_calls, landed;
static void on_signal(int number) { atomic_fetch_add(number == SIGSYS ? &bad_calls : &alarms, 1); }
static double now(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec + t.tv_usec / 1e6; }

static int sockets(int online) {
    int tcp = socket(AF_INET, SOCK_STREAM, 0), udp = socket(AF_INET, SOCK_DGRAM, 0), pair[2], value;
    CHECK(tcp >= 0 && udp >= 0 && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    struct winsize window;
    FAILS(ioctl(tcp, TIOCGWINSZ, &window), ENXIO);
    FAILS(ioctl(pair[0], TIOCGWINSZ, &window), EOPNOTSUPP);
    CHECK(write(pair[0], "abc", 3) == 3 && !ioctl(pair[1], FIONREAD, &value) && value == 3);
    socklen_t size = sizeof value;
    CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_NREAD, &value, &size) && value == 3);
    struct ifreq request; memset(&request, 0, sizeof request); strcpy(request.ifr_name, "lo0");
    CHECK(!ioctl(udp, SIOCGIFFLAGS, &request) && (request.ifr_flags & (IFF_UP | IFF_LOOPBACK)) == (IFF_UP | IFF_LOOPBACK));
    CHECK(!ioctl(udp, SIOCGIFADDR, &request) && ((struct sockaddr_in *)&request.ifr_addr)->sin_addr.s_addr == htonl(0x7f000001));
    CHECK(!ioctl(udp, SIOCGIFMTU, &request) && request.ifr_mtu == 16384);
    strcpy(request.ifr_name, "zz9");
    FAILS(ioctl(udp, SIOCGIFFLAGS, &request), ENXIO);
    value = 1;
    FAILS(setsockopt(tcp, SOL_SOCKET, SO_ACCEPTCONN, &value, sizeof value), ENOPROTOOPT);
    FAILS(socket(AF_INET, SOCK_RAW, IPPROTO_ICMP), EPERM);
    FAILS(socket(0, SOCK_STREAM, 0), EAFNOSUPPORT);
    FAILS(send(tcp, "x", 1, 0x40000), EPERM);

    // Echo requests over IPv6 need a route; other types are not for applications.
    int icmp = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6);
    CHECK(icmp >= 0);
    struct icmp6_filter filter; ICMP6_FILTER_SETBLOCKALL(&filter); ICMP6_FILTER_SETPASS(ICMP6_ECHO_REPLY, &filter);
    CHECK(!setsockopt(icmp, IPPROTO_ICMPV6, ICMP6_FILTER, &filter, sizeof filter));
    struct sockaddr_in6 far6 = {.sin6_len = sizeof far6, .sin6_family = AF_INET6};
    far6.sin6_addr.s6_addr[0] = 0x20; far6.sin6_addr.s6_addr[1] = 1; far6.sin6_addr.s6_addr[15] = 1;
    struct icmp6_hdr echo = {.icmp6_type = ICMP6_ECHO_REQUEST};
    if (!online) FAILS(sendto(icmp, &echo, sizeof echo, 0, (struct sockaddr *)&far6, sizeof far6), EHOSTUNREACH);
    echo.icmp6_type = 135;
    FAILS(sendto(icmp, &echo, sizeof echo, 0, (struct sockaddr *)&far6, sizeof far6), EPERM);
    close(icmp);

    // MSG_WAITALL collects both halves; the timestamp comes with a datagram.
    CHECK(read(pair[1], &value, 3) == 3 && write(pair[0], "12", 2) == 2);
    char text[16];
    pthread_t thread;
    static int half; half = pair[0];
    extern void *second_half(void *);
    CHECK(!pthread_create(&thread, 0, second_half, &half));
    CHECK(recv(pair[1], text, 4, MSG_WAITALL) == 4 && !memcmp(text, "1234", 4) && !pthread_join(thread, 0));
    close(tcp); close(udp); close(pair[0]); close(pair[1]);
    return 0;
}
void *second_half(void *fd) { usleep(50000); return (void *)write(*(int *)fd, "34", 2); }

static int loopback(void) {
    struct sockaddr_in at = {.sin_len = sizeof at, .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001)};
    socklen_t size = sizeof at;
    int udp = socket(AF_INET, SOCK_DGRAM, 0), value = 1;
    CHECK(!bind(udp, (struct sockaddr *)&at, sizeof at) && !getsockname(udp, (struct sockaddr *)&at, &size));
    CHECK(!setsockopt(udp, SOL_SOCKET, SO_TIMESTAMP, &value, sizeof value));
    CHECK(sendto(udp, "t", 1, 0, (struct sockaddr *)&at, sizeof at) == 1);
    char text[16], control[128];
    struct iovec data = {text, sizeof text};
    struct msghdr m = {0, 0, &data, 1, control, sizeof control, 0};
    const double before = now();
    CHECK(recvmsg(udp, &m, 0) == 1);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m); struct timeval stamp;
    CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMP && c->cmsg_len == CMSG_LEN(sizeof stamp));
    memcpy(&stamp, CMSG_DATA(c), sizeof stamp);
    CHECK(stamp.tv_sec + stamp.tv_usec / 1e6 > before - 5 && stamp.tv_sec + stamp.tv_usec / 1e6 < before + 5);

    // connectx sends the first bytes with the connection.
    int server = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    at.sin_port = 0; size = sizeof at;
    CHECK(!bind(server, (struct sockaddr *)&at, sizeof at) && !listen(server, 1) && !getsockname(server, (struct sockaddr *)&at, &size));
    sa_endpoints_t ends = {0, 0, 0, (struct sockaddr *)&at, sizeof at};
    struct iovec first = {(void *)"hello", 5};
    size_t sent = 0; sae_connid_t connection = 0;
    CHECK(!connectx(client, &ends, SAE_ASSOCID_ANY, 0, &first, 1, &sent, &connection) && sent == 5);
    int accepted = accept(server, 0, 0);
    CHECK(accepted >= 0 && recv(accepted, text, 5, MSG_WAITALL) == 5 && !memcmp(text, "hello", 5));
    close(udp); close(server); close(client); close(accepted);
    return 0;
}

static int files(void) {
    char path[PATH_MAX]; snprintf(path, sizeof path, "%s/tmp/gaps", getenv("HOME"));
    char text[64]; memset(text, 1, sizeof text);
    int null = open("/dev/null", O_RDWR), zero = open("/dev/zero", O_RDWR), file = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(null >= 0 && zero >= 0 && file >= 0);
    CHECK(read(null, text, 8) == 0 && write(null, text, 8) == 8 && read(zero, text, 32) == 32 && !text[0] && !text[31] && text[32]);
    struct stat info; CHECK(!fstat(null, &info) && S_ISCHR(info.st_mode) && !fstat(zero, &info) && S_ISCHR(info.st_mode));
    FAILS(ioctl(file, TIOCGWINSZ, text), ENOTTY);
    CHECK(!ftruncate(file, 32768) && pwrite(file, "shared", 6, 16384) == 6);
    sync();

    // Descriptors of files are always ready: the event gives the bytes that follow.
    int queue = kqueue(); struct kevent change[2], event[2]; const struct timespec none = {0, 0};
    EV_SET(&change[0], file, EVFILT_READ, EV_ADD, 0, 0, 0); EV_SET(&change[1], file, EVFILT_WRITE, EV_ADD, 0, 0, 0);
    CHECK(lseek(file, 100, SEEK_SET) == 100 && kevent(queue, change, 2, event, 2, &none) == 2);
    CHECK(event[event[0].filter != EVFILT_READ].data == 32768 - 100);
    CHECK(lseek(file, 0, SEEK_END) == 32768);
    EV_SET(&change[1], file, EVFILT_WRITE, EV_DELETE, 0, 0, 0);
    CHECK(kevent(queue, &change[1], 1, event, 2, &none) == 0);

    // A shared view goes over pages that are there already.
    char *area = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    CHECK(area != MAP_FAILED); memset(area, 7, 65536);
    CHECK(mmap(area + 16384, 32768, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, file, 0) == area + 16384);
    CHECK(area[16383] == 7 && !area[16384] && !memcmp(area + 32768, "shared", 6) && area[49152] == 7);
    area[16384] = 9; CHECK(pread(file, text, 1, 0) == 1 && text[0] == 9 && !munmap(area, 65536));

    // A list of requests; an entry that is not valid refuses all of them.
    char word[8] = "listed", back[8] = {0}, *beyond = back;
    struct aiocb out = {.aio_fildes = file, .aio_buf = word, .aio_nbytes = 6, .aio_offset = 64, .aio_lio_opcode = LIO_WRITE};
    struct aiocb in = {.aio_fildes = file, .aio_buf = beyond, .aio_nbytes = 6, .aio_offset = 16384, .aio_lio_opcode = LIO_READ};
    struct aiocb *list[3] = {&out, 0, &in};
    CHECK(!lio_listio(LIO_WAIT, list, 3, 0) && !aio_error(&out) && aio_return(&out) == 6 && !aio_error(&in) && aio_return(&in) == 6);
    CHECK(!memcmp(back, "shared", 6) && pread(file, back, 6, 64) == 6 && !memcmp(back, "listed", 6));
    FAILS(lio_listio(7, list, 3, 0), EINVAL);
    in.aio_fildes = 999;
    FAILS(lio_listio(LIO_WAIT, list, 3, 0), EAGAIN);
    FAILS(aio_return(&out), EINVAL);
    close(null); close(zero); close(file); close(queue);
    return 0;
}

static int timers(void) {
    signal(SIGALRM, on_signal); signal(SIGVTALRM, on_signal); signal(SIGPROF, on_signal);
    struct itimerval value = {{0, 20000}, {0, 20000}}, old;
    double from = now();
    CHECK(!setitimer(ITIMER_REAL, &value, 0));
    while (atomic_load(&alarms) < 5 && now() < from + 5) usleep(1000);
    CHECK(atomic_load(&alarms) >= 5 && now() - from > 0.09 && now() - from < 3);
    memset(&value, 0, sizeof value);
    CHECK(!setitimer(ITIMER_REAL, &value, &old) && old.it_interval.tv_usec == 20000 && !old.it_value.tv_sec);
    CHECK(!getitimer(ITIMER_REAL, &old) && !old.it_value.tv_usec && !old.it_interval.tv_usec);
    value.it_value.tv_usec = 1000000; FAILS(setitimer(ITIMER_REAL, &value, 0), EINVAL);
    FAILS(getitimer(3, &old), EINVAL);
    for (int which = ITIMER_VIRTUAL; which <= ITIMER_PROF; ++which) { // only while the process computes
        atomic_store(&alarms, 0);
        value = (struct itimerval){{0, 10000}, {0, 10000}};
        CHECK(!setitimer(which, &value, 0));
        for (from = now(); atomic_load(&alarms) < 3 && now() < from + 8;) for (volatile int i = 0; i < 100000; ++i) ;
        CHECK(atomic_load(&alarms) >= 3);
        memset(&value, 0, sizeof value);
        CHECK(!setitimer(which, &value, 0));
    }
    CHECK(alarm(1) == 0 && alarm(0) == 1);
    signal(SIGSYS, on_signal);
    off_t length = 1;
    FAILS(sendfile(0, 1, 0, &length, 0, 0), ENOSYS);
    CHECK(atomic_load(&bad_calls) == 1);
    return 0;
}

static int limits(void) {
    struct rlimit limit;
    CHECK(!getrlimit(RLIMIT_CORE, &limit) && limit.rlim_cur == 0);
    limit.rlim_cur = 4096; CHECK(!setrlimit(RLIMIT_CORE, &limit) && !getrlimit(RLIMIT_CORE, &limit) && limit.rlim_cur == 4096);
    limit.rlim_cur = 9; limit.rlim_max = 8; FAILS(setrlimit(RLIMIT_CORE, &limit), EINVAL);
    CHECK(!getrlimit(RLIMIT_STACK, &limit)); ++limit.rlim_max; FAILS(setrlimit(RLIMIT_STACK, &limit), EPERM);
    CHECK(!setpriority(PRIO_DARWIN_THREAD, 0, PRIO_DARWIN_BG) || errno == EIDRM);
    CHECK(getpriority(PRIO_DARWIN_THREAD, 0) == 1 && !setpriority(PRIO_DARWIN_THREAD, 0, 0) && getpriority(PRIO_DARWIN_THREAD, 0) == 0);
    FAILS(setpriority(PRIO_DARWIN_THREAD, 5, 0), EINVAL);
    CHECK(!setpriority(PRIO_DARWIN_PROCESS, 0, 0) && getpriority(PRIO_DARWIN_PROCESS, 0) == 0);
    struct rusage used; CHECK(!getrusage(RUSAGE_SELF, &used) && used.ru_maxrss > 0 && used.ru_maxrss % getpagesize() == 0);
    FAILS(getrusage(5, &used), EINVAL);
    return 0;
}

static void arrive(void) { atomic_fetch_add(&landed, 1); pthread_exit(0); }
static void *spin(void *flag) { atomic_store((atomic_int *)flag, 1); for (;;) atomic_fetch_add((atomic_int *)flag + 1, 1); }
static void *sleeper(void *flag) { atomic_store((atomic_int *)flag, 1); for (;;) sleep(100); }
static int redirect(void *(*body)(void *)) {
    atomic_int flags[2] = {0, 0}; pthread_t thread;
    const int before = atomic_load(&landed);
    CHECK(!pthread_create(&thread, 0, body, flags));
    while (!atomic_load(&flags[0])) usleep(1000);
    usleep(20000);
    const thread_act_t port = pthread_mach_thread_np(thread);
    arm_thread_state64_t state; mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    CHECK(!thread_suspend(port) && !thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, &count) && count == ARM_THREAD_STATE64_COUNT);
    CHECK(thread_set_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, count - 1) == KERN_INVALID_ARGUMENT);
    CHECK(thread_set_state(port, 99, (thread_state_t)&state, count) == KERN_INVALID_ARGUMENT);
    arm_thread_state64_set_pc_fptr(state, (void *)arrive);
    CHECK(!thread_set_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, count));
    arm_neon_state64_t vectors; count = ARM_NEON_STATE64_COUNT;
    CHECK(!thread_get_state(port, ARM_NEON_STATE64, (thread_state_t)&vectors, &count));
    CHECK(!thread_set_state(port, ARM_NEON_STATE64, (thread_state_t)&vectors, count));
    CHECK(!thread_abort(port) && !thread_resume(port) && !pthread_join(thread, 0) && atomic_load(&landed) == before + 1);
    return 0;
}

static int mach(void) {
    const mach_port_t self = mach_task_self(), thread = mach_thread_self(), host = mach_host_self();
    CHECK(!redirect(spin) && !redirect(sleeper));
    integer_t words[1024]; mach_msg_type_number_t count;

    struct task_qos_policy tiers = {LATENCY_QOS_TIER_1, THROUGHPUT_QOS_TIER_1};
    CHECK(!task_policy_set(self, TASK_BASE_QOS_POLICY, (task_policy_t)&tiers, TASK_QOS_POLICY_COUNT));
    tiers.task_latency_qos_tier = 5;
    CHECK(task_policy_set(self, TASK_BASE_QOS_POLICY, (task_policy_t)&tiers, TASK_QOS_POLICY_COUNT) == KERN_INVALID_ARGUMENT);
    thread_latency_qos_policy_data_t latency = {LATENCY_QOS_TIER_3}; boolean_t standard = 0;
    CHECK(!thread_policy_set(thread, THREAD_LATENCY_QOS_POLICY, (thread_policy_t)&latency, 1));
    latency.thread_latency_qos_tier = 0; count = 1;
    CHECK(!thread_policy_get(thread, THREAD_LATENCY_QOS_POLICY, (thread_policy_t)&latency, &count, &standard) &&
          latency.thread_latency_qos_tier == LATENCY_QOS_TIER_3);
    latency.thread_latency_qos_tier = 7;
    CHECK(thread_policy_set(thread, THREAD_LATENCY_QOS_POLICY, (thread_policy_t)&latency, 1) == KERN_INVALID_ARGUMENT);

    host_load_info_data_t load; count = HOST_LOAD_INFO_COUNT;
    CHECK(!host_statistics(host, HOST_LOAD_INFO, (host_info_t)&load, &count) && count == HOST_LOAD_INFO_COUNT && load.mach_factor[0] > 0);
    count = 1; CHECK(host_statistics(host, HOST_LOAD_INFO, (host_info_t)&load, &count) == KERN_FAILURE);
    count = 1024; CHECK(host_info(host, 99, words, &count) == KERN_INVALID_ARGUMENT);
    count = 1024; CHECK(host_info(host, HOST_RESOURCE_SIZES, words, &count) == KERN_INVALID_ARGUMENT);
    count = 1024; CHECK(task_info(self, 99, words, &count) == KERN_INVALID_ARGUMENT);
    security_token_t token; count = TASK_SECURITY_TOKEN_COUNT;
    CHECK(!task_info(self, TASK_SECURITY_TOKEN, (task_info_t)&token, &count) && token.val[0] == geteuid() && token.val[1] == getegid());

    mach_port_t port, set; mach_port_status_t status; count = MACH_PORT_RECEIVE_STATUS_COUNT;
    CHECK(!mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &port) && !mach_port_allocate(self, MACH_PORT_RIGHT_PORT_SET, &set));
    CHECK(!mach_port_insert_right(self, port, port, MACH_MSG_TYPE_MAKE_SEND) && !mach_port_move_member(self, port, set));
    mach_msg_header_t message = {MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), sizeof message, port, 0, 0, 1};
    CHECK(!mach_msg(&message, MACH_SEND_MSG, sizeof message, 0, 0, 0, 0));
    CHECK(!mach_port_get_attributes(self, port, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&status, &count) &&
          status.mps_pset && status.mps_msgcount == 1 && status.mps_mscount == 1 && status.mps_srights && status.mps_qlimit == 5 && !status.mps_sorights);
    count = MACH_PORT_RECEIVE_STATUS_COUNT;
    CHECK(mach_port_get_attributes(self, set, MACH_PORT_RECEIVE_STATUS, (mach_port_info_t)&status, &count) == KERN_INVALID_RIGHT);
    count = 1024; CHECK(mach_port_get_attributes(self, port, 77, words, &count) == KERN_INVALID_ARGUMENT);

    clock_serv_t clock; mach_timespec_t span = {0, 20000000}, woke; const double from = now();
    CHECK(!host_get_clock_service(host, SYSTEM_CLOCK, &clock) && !clock_sleep(clock, TIME_RELATIVE, span, &woke) && now() - from > 0.015);
    span.tv_nsec = NSEC_PER_SEC; CHECK(clock_sleep(clock, TIME_RELATIVE, span, &woke) == KERN_INVALID_VALUE);
    mach_port_t special = 0;
    CHECK(!task_get_special_port(self, TASK_KERNEL_PORT, &special) && special == self);
    CHECK(!task_get_special_port(self, TASK_HOST_PORT, &special) && special);
    CHECK(!task_get_special_port(self, TASK_BOOTSTRAP_PORT, &special) && special == bootstrap_port);
    unsigned kind = 0, object = 0;
    CHECK(mach_port_kernel_object(self, port, &kind, &object) == -303); // no such routine in a release kernel
    pthread_t thread_of_library; atomic_int up[2] = {0, 0}; // its port is pinned: the library ends its threads itself
    CHECK(!pthread_create(&thread_of_library, 0, sleeper, up));
    while (!atomic_load(up)) usleep(1000);
    CHECK(thread_terminate(pthread_mach_thread_np(thread_of_library)) == KERN_DENIED);

    // A copy at a place of the kernel's choice: later writes do not reach it.
    int *source = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    source[0] = 7; vm_address_t copy = 0; vm_prot_t current, maximum;
    CHECK(!vm_remap(self, &copy, 65536, 0, VM_FLAGS_ANYWHERE, self, (vm_address_t)source, TRUE, &current, &maximum, VM_INHERIT_COPY));
    source[0] = 8; CHECK(copy != (vm_address_t)source && *(int *)copy == 7);
    *(int *)copy = 9; CHECK(source[0] == 8 && !vm_deallocate(self, copy, 65536));
    return 0;
}

int main(int argc, char **argv) {
    const int online = argc > 1 && !strcmp(argv[1], "online");
    if (sockets(online) || files() || timers() || limits() || mach()) return 1;
    if (online && loopback()) return 1;
    puts("sockets, devices, timers, limits, thread state and ports verified");
    return 0;
}
