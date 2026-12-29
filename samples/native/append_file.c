// Writes that make a file longer: at its end, across its end, past its end, and
// next to a page of it that is mapped. The last one also says what they cost.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("append line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

static off_t size_of(int fd) {
    struct stat info;
    return fstat(fd, &info) ? -1 : info.st_size;
}

int main(void) {
    char path[1024];
    const char* home = getenv("TMPDIR");
    snprintf(path, sizeof path, "%s/append-%d", home ? home : "/tmp", getpid());
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0);
    char data[256], back[256];
    // At the end, with the offset of the file and at a given place.
    CHECK(write(fd, "abcd", 4) == 4 && size_of(fd) == 4);
    CHECK(pwrite(fd, "efgh", 4, 4) == 4 && size_of(fd) == 8 && lseek(fd, 0, SEEK_CUR) == 4);
    // Across the end.
    CHECK(pwrite(fd, "GHIJ", 4, 6) == 4 && size_of(fd) == 10);
    // Past the end: what is between reads as zeros.
    CHECK(pwrite(fd, "z", 1, 100000) == 1 && size_of(fd) == 100001);
    memset(back, 1, sizeof back);
    CHECK(pread(fd, back, 14, 0) == 14 && !memcmp(back, "abcdefGHIJ\0\0\0\0", 14));
    memset(data, 0, sizeof data);
    CHECK(pread(fd, back, 200, 99801) == 200 && !memcmp(back, data, 199) && back[199] == 'z');
    // Several parts at once, the first one inside the file.
    struct iovec parts[2] = {{"12", 2}, {"345", 3}};
    CHECK(lseek(fd, 99999, SEEK_SET) == 99999 && writev(fd, parts, 2) == 5 && size_of(fd) == 100004);
    CHECK(pread(fd, back, 6, 99998) == 6 && !memcmp(back, "\00012345", 6));
    // Shorter, then longer again: the old bytes are gone.
    CHECK(!ftruncate(fd, 6) && pwrite(fd, "end", 3, 10) == 3 && size_of(fd) == 13);
    CHECK(pread(fd, back, 13, 0) == 13 && !memcmp(back, "abcdef\0\0\0\0end", 13));
    // A mapped last page: bytes that a program put after the end do not appear
    // in the file when a write makes it longer, and the write shows in the page.
    char* page = mmap(0, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(page != MAP_FAILED);
    memset(page + 13, 'x', 100);
    CHECK(pwrite(fd, "tail", 4, 20) == 4 && size_of(fd) == 24);
    CHECK(!memcmp(page, "abcdef\0\0\0\0end\0\0\0\0\0\0\0tail\0\0\0\0", 28));
    memset(page + 24, 'x', 100);
    CHECK(pwrite(fd, "more", 4, 24) == 4 && !memcmp(page + 20, "tailmore\0\0\0\0", 12));
    CHECK(!munmap(page, 16384) && !close(fd));
    // Opened for appending, and read again through another descriptor.
    fd = open(path, O_WRONLY | O_APPEND);
    const int reader = open(path, O_RDONLY);
    CHECK(fd >= 0 && reader >= 0);
    memset(data, 'L', sizeof data);
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    const uint64_t begin = mach_absolute_time();
    const int lines = 20000;
    for (int i = 0; i < lines; ++i) {
        memcpy(data, &i, sizeof i);
        CHECK(write(fd, data, 100) == 100);
    }
    const double us = (double)(mach_absolute_time() - begin) * base.numer / base.denom / 1000 / lines;
    CHECK(size_of(reader) == 28 + 100ll * lines);
    CHECK(pread(reader, back, 28, 0) == 28 && !memcmp(back, "abcdef\0\0\0\0end\0\0\0\0\0\0\0tailmore", 28));
    for (int i = 0; i < lines; i += 97) {
        memcpy(data, &i, sizeof i);
        CHECK(pread(reader, back, 100, 28 + 100ll * i) == 100 && !memcmp(back, data, 100));
    }
    CHECK(!close(fd) && !close(reader) && !unlink(path));
    printf("append ok: %.1f us for a line of 100 bytes\n", us);
    return 0;
}
