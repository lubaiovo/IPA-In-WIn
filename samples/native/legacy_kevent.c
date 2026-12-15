#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern int kevent_qos(int, const void *, int, void *, int, void *, size_t *, unsigned);
#define CHECK(expr) do { if (!(expr)) { printf("line %d errno=%d\n", __LINE__, errno); return 1; } } while (0)

int main(void) {
    _Static_assert(sizeof(struct kevent) == 32, "Darwin LP64 kevent layout");
    int fd = kqueue(), modern = kqueue();
    struct kevent changes[2], output[3];
    struct timespec poll = {0}, short_wait = {0, 5000000}, invalid = {0,1000000001};
    CHECK(fd >= 0 && modern >= 0);
    CHECK(kevent(-1, NULL, 0, NULL, 0, &invalid) == -1 && errno == EINVAL);
    CHECK(kevent(-1, NULL, 0, NULL, 0, &poll) == -1 && errno == EBADF);
    for (int i = 0; i != 2; ++i)
        EV_SET(&changes[i], UINT64_C(0x1234567800000000)+i, EVFILT_USER,
               EV_ADD | EV_CLEAR | EV_RECEIPT, 0, 0, (void *)(uintptr_t)(0xfffff0000ULL+i));
    memset(output,0xef,sizeof(output));
    CHECK(kevent(fd, changes, 2, output, 2, NULL) == 2);
    for (int i = 0; i != 2; ++i) {
        CHECK(output[i].ident == changes[i].ident && output[i].udata == changes[i].udata);
        CHECK(output[i].flags & EV_ERROR && output[i].data == 0);
        changes[i].flags = 0;
        changes[i].fflags = NOTE_TRIGGER;
    }
    CHECK(kevent(fd, changes, 2, NULL, 0, NULL) == 0);
    CHECK(kevent(fd, NULL, 0, output, 2, &poll) == 2 && output[0].ident != output[1].ident);
    for (int i = 0; i != 2; ++i) {
        unsigned slot = output[i].ident & 1;
        CHECK(output[i].ident == changes[slot].ident && output[i].udata == changes[slot].udata);
        CHECK(output[i].filter == EVFILT_USER && !(output[i].flags & EV_ERROR));
    }
    const unsigned char *sentinel = (const unsigned char *)&output[2];
    for (size_t i = 0; i != sizeof(output[2]); ++i) CHECK(sentinel[i] == 0xef);
    uint64_t before = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    CHECK(kevent(fd, NULL, 0, output, 2, &short_wait) == 0);
    CHECK(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - before >= 5000000);
    CHECK(kevent_qos(fd, NULL, 0, NULL, 0, NULL, NULL, 1) == -1 && errno == EINVAL);
    CHECK(kevent_qos(modern, NULL, 0, NULL, 0, NULL, NULL, 1) == 0);
    CHECK(kevent(modern, NULL, 0, NULL, 0, NULL) == -1 && errno == EINVAL);
    _Static_assert(sizeof(struct kevent64_s) == 48, "Darwin kevent64 layout");
    int wide = kqueue();
    struct kevent64_s in[2], out[3];
    struct stat st;
    CHECK(wide >= 0);
    CHECK(kevent64(wide, NULL, 0, out, 1, 0, &invalid) == -1 && errno == EINVAL);
    CHECK(kevent64(wide, NULL, 0, out, 1, KEVENT_FLAG_IMMEDIATE, &invalid) == 0);
    for (int i = 0; i < 2; ++i)
        EV_SET64(&in[i], UINT64_C(0x1234567800000000)+i, EVFILT_USER, EV_ADD | EV_CLEAR | EV_RECEIPT,
                 NOTE_TRIGGER, 7, UINT64_C(0x1234567890)+i, UINT64_C(0xabcdef0123)+i, UINT64_C(0x456789abcd)+i);
    memset(out, 0xef, sizeof out);
    CHECK(kevent64(wide, in, 2, out, 2, 0, NULL) == 2);
    for (int i = 0; i < 2; ++i) {
        CHECK(out[i].ident == in[i].ident && out[i].udata == in[i].udata);
        CHECK((out[i].flags & EV_ERROR) && !out[i].data && !memcmp(out[i].ext, in[i].ext, sizeof in[i].ext));
    }
    CHECK(kevent64(wide, NULL, 0, out, 2, 0, &poll) == 2 && out[0].ident != out[1].ident);
    CHECK(out[0].filter == EVFILT_USER && out[1].filter == EVFILT_USER);
    for (size_t i = 0; i < sizeof out[2]; ++i) CHECK(((unsigned char *)&out[2])[i] == 0xef);
    CHECK(kevent(wide, NULL, 0, NULL, 0, NULL) == -1 && errno == EINVAL);
    CHECK(kevent64(fd, NULL, 0, NULL, 0, 0, NULL) == -1 && errno == EINVAL);
    CHECK(kevent_qos(wide, NULL, 0, NULL, 0, NULL, NULL, 1) == 0);
    CHECK(kevent64(modern, NULL, 0, NULL, 0, 0, NULL) == 0);
    CHECK(fstat(wide, &st) == 0 && st.st_blksize == 48);
    CHECK(fstat(modern, &st) == 0 && st.st_blksize == 72);
    struct timespec budget = {1, 0};
    EV_SET64(&in[0], 55, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_USECONDS, 5000, 19, 0, 0);
    before = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    CHECK(kevent64(wide, in, 1, out, 1, 0, &budget) == 1);
    CHECK(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - before >= 5000000);
    CHECK(out[0].ident == 55 && out[0].udata == 19 && out[0].data >= 1 && !out[0].fflags && !out[0].ext[0]);
    CHECK(kevent64(wide, NULL, 0, out, 1, 0, &short_wait) == 0);
    EV_SET64(&in[0], 56, EVFILT_TIMER, EV_ADD, NOTE_USECONDS, 5000, 20, 0, 0);
    CHECK(kevent64(wide, in, 1, NULL, 0, 0, NULL) == 0);
    usleep(22000);
    CHECK(kevent64(wide, NULL, 0, out, 1, 0, &budget) == 1 && out[0].data >= 4);
    CHECK(kevent64(wide, NULL, 0, out, 1, 0, &budget) == 1 && out[0].data >= 1);
    CHECK((out[0].flags & (EV_CLEAR | EV_ONESHOT)) == EV_CLEAR && out[0].ident == 56);
    in[0].flags = EV_DELETE;
    CHECK(kevent64(wide, in, 1, NULL, 0, 0, NULL) == 0);
    CHECK(close(wide) == 0);
    puts("kevent64 extension words, receipts, delivery and mixed ABI verified");
    CHECK(close(fd) == 0 && close(modern) == 0);
    puts("legacy kevent receipts, 64-bit fields, deadlines and ABI isolation verified");
    return 0;
}
