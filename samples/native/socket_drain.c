// xnu-10002.81.5 kern_descrip.c fileproc_drain, sys_socket.c soo_drain,
// uipc_socket2.c sbwait and uipc_syscalls.c accept_nocancel.
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "wait_for_block.h"

static int watched, accepting, result, error;
static atomic_int started;
static void *block(void *unused) {
    char byte;
    atomic_store(&started, 1);
    result = accepting ? accept(watched, NULL, NULL) : (int)recv(watched, &byte, 1, 0);
    error = errno;
    return NULL;
}

int main(void) {
    for (accepting = 0; accepting <= 1; ++accepting) {
        struct sockaddr_in a = {.sin_len=16, .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
        watched = socket(AF_INET, accepting ? SOCK_STREAM : SOCK_DGRAM, 0);
        int idle = dup(watched), replacement = socket(AF_INET, SOCK_DGRAM, 0);
        if (watched < 0 || idle < 0 || replacement < 0 || bind(watched, (struct sockaddr *)&a, sizeof a)) return 1;
        if (accepting && listen(watched, 1)) return 2;
        struct timeval limit = {2, 0};
        if (setsockopt(watched, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit)) return 3;
        pthread_t thread;
        atomic_store(&started, 0);
        if (pthread_create(&thread, NULL, block, NULL)) return 4;
        while (!atomic_load(&started)) usleep(1000);
        if (!wait_for_block(thread) || close(idle) || !wait_for_block(thread)) return 5;
        if (accepting ? close(watched) : dup2(replacement, watched) != watched) return 6;
        if (pthread_join(thread, NULL) || result != -1 || error != (accepting ? ECONNABORTED : EBADF)) return 7;
        if (!accepting) {
            socklen_t len = sizeof a;
            char byte;
            if (bind(replacement, (struct sockaddr *)&a, len) || getsockname(replacement, (struct sockaddr *)&a, &len) ||
                sendto(replacement, "z", 1, 0, (struct sockaddr *)&a, len) != 1 ||
                read(watched, &byte, 1) != 1 || byte != 'z' || close(watched)) return 8;
        }
        if (close(replacement)) return 9;
    }
    puts("blocked recv and accept drained, replacement socket usable");
    return 0;
}
