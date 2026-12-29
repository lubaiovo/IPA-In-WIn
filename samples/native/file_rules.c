// The flags of files, named pipes and the attributes that go with them. xnu-10002.81.5:
// bsd/vfs/vfs_subr.c vnode_authattr and vnode_immutable, vfs_syscalls.c, vfs_attrlist.c,
// vfs_xattr.c, vfs_vnops.c vn_pathconf, bsd/miscfs/fifofs/fifo_vnops.c.
// Run twice over the same data volume: the second time with "again".
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wunguarded-availability-new" // the guest is iOS 17
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "file rules line %d: %s (errno %d)\n", __LINE__, #expr, errno); return 1; } } while (0)
#define FAILS(call, code) CHECK((errno = 0, (call) == -1) && errno == (code))

static int make(const char *name, const char *text) {
    int fd = open(name, O_CREAT | O_RDWR | O_TRUNC, 0644);
    return fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text) || close(fd);
}
static uint32_t flags_of(const char *name) { struct stat s; return lstat(name, &s) ? ~0u : s.st_flags; }

static int flags(void) {
    struct stat s; struct timeval times[2] = {{1, 0}, {1, 0}}; int fd, value;
    CHECK(!make("locked", "one") && !make("log", "one") && !make("other", "two") && !mkdir("box", 0755) && !make("box/in", "x"));
    CHECK(flags_of("locked") == 0 && !chflags("locked", UF_IMMUTABLE | UF_HIDDEN) && flags_of("locked") == (UF_IMMUTABLE | UF_HIDDEN));
    // Nothing changes a locked file but another change of its flags.
    FAILS(open("locked", O_WRONLY), EPERM); FAILS(open("locked", O_WRONLY | O_APPEND), EPERM);
    CHECK((fd = open("locked", O_RDONLY)) >= 0 && read(fd, &value, 3) == 3);
    FAILS(fchmod(fd, 0600), EPERM); CHECK(!fchmod(fd, 0644) && !close(fd));
    FAILS(truncate("locked", 0), EPERM); FAILS(unlink("locked"), EPERM); FAILS(rename("locked", "moved"), EPERM);
    FAILS(rename("other", "locked"), EPERM); FAILS(link("locked", "second"), EPERM); FAILS(utimes("locked", times), EPERM);
    FAILS(setxattr("locked", "a", "b", 1, 0, 0), EPERM); FAILS(access("locked", W_OK), EPERM); CHECK(!access("locked", R_OK));
    FAILS(chflags("locked", UF_IMMUTABLE | SF_IMMUTABLE), EPERM);
    // At the end of a log everything may be added.
    CHECK(!chflags("log", UF_APPEND));
    FAILS(open("log", O_WRONLY), EPERM); FAILS(open("log", O_WRONLY | O_APPEND | O_TRUNC), EPERM); FAILS(unlink("log"), EPERM);
    CHECK((fd = open("log", O_WRONLY | O_APPEND)) >= 0 && write(fd, "two", 3) == 3 && !close(fd) && !setxattr("log", "a", "b", 1, 0, 0));
    CHECK(!stat("log", &s) && s.st_size == 6);
    // A directory: entries stay, and into an append-only one more may come.
    CHECK(!chflags("box", UF_IMMUTABLE));
    FAILS(open("box/new", O_CREAT | O_WRONLY, 0644), EPERM); FAILS(unlink("box/in"), EPERM); FAILS(mkdir("box/d", 0755), EPERM);
    FAILS(symlink("in", "box/l"), EPERM); FAILS(rename("other", "box/other"), EPERM);
    CHECK(!make("box/in", "written") && !chflags("box", UF_APPEND) && !make("box/new", "x"));
    FAILS(unlink("box/in"), EPERM); FAILS(rename("box/in", "box/on"), EPERM);
    CHECK(!chflags("box", 0) && !unlink("box/new") && !rename("box/in", "box/on"));
    // lchflags and a link; what the user may not set; a flag that needs an attribute first.
    CHECK(!symlink("locked", "way") && !lchflags("way", UF_HIDDEN) && flags_of("way") == UF_HIDDEN && flags_of("locked") == (UF_IMMUTABLE | UF_HIDDEN));
    CHECK(!chflags("other", UF_COMPRESSED | UF_NODUMP) && flags_of("other") == UF_NODUMP);
    CHECK(!(fd = open("other", O_RDONLY)) || fd > 0); CHECK(!fchflags(fd, UF_TRACKED) && !fstat(fd, &s) && s.st_flags == UF_TRACKED && !close(fd));

    // getattrlist and setattrlist: the fields come in the order of their bits.
    struct attrlist list = {ATTR_BIT_MAP_COUNT, 0, ATTR_CMN_MODTIME | ATTR_CMN_FNDRINFO | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS, 0, 0, 0, 0};
    struct __attribute__((packed)) { struct timespec modified; char finder[32]; uint32_t mode, flags; } all = {{1000, 5}, "TYPE", 0600, UF_HIDDEN};
    CHECK(!setattrlist("other", &list, &all, sizeof all, 0) && !stat("other", &s) && s.st_flags == UF_HIDDEN &&
          (s.st_mode & 07777) == 0600 && s.st_mtimespec.tv_sec == 1000);
    char finder[32]; CHECK(getxattr("other", XATTR_FINDERINFO_NAME, finder, 32, 0, 0) == 32 && !memcmp(finder, all.finder, 32));
    list.commonattr = ATTR_CMN_FLAGS | ATTR_CMN_OBJTYPE; struct { uint32_t size, type, flags; } got;
    CHECK(!getattrlist("other", &list, &got, sizeof got, 0) && got.size == sizeof got && got.type == 1 && got.flags == UF_HIDDEN);
    // Every attribute at its place; what the volume does not have is an error without a returned set.
    list.commonattr = ATTR_CMN_NAME | ATTR_CMN_OBJTAG | ATTR_CMN_OBJPERMANENTID | ATTR_CMN_PAROBJID | ATTR_CMN_SCRIPT | ATTR_CMN_USERACCESS |
                      ATTR_CMN_EXTENDED_SECURITY | ATTR_CMN_PARENTID;
    list.fileattr = ATTR_FILE_CLUMPSIZE | ATTR_FILE_DATALENGTH; list.forkattr = ATTR_CMNEXT_RELPATH | ATTR_CMNEXT_PRIVATESIZE | ATTR_CMNEXT_REALFSID;
    struct __attribute__((packed)) {
        uint32_t size; attrreference_t name; uint32_t tag; fsobj_id_t id, parent; uint32_t encoding, access; attrreference_t acl; uint64_t parent_id;
        uint32_t clump; int64_t length; attrreference_t path; int64_t alone; fsid_t volume; char rest[2048];
    } every; struct stat here;
    CHECK(!getattrlist("other", &list, &every, sizeof every, FSOPT_ATTR_CMN_EXTENDED) && !stat("other", &s) && !stat(".", &here));
    CHECK(!strcmp((char *)&every.name + every.name.attr_dataoffset, "other") && every.name.attr_length == 6 && every.tag == 25 &&
          every.id.fid_objno == (uint32_t)s.st_ino && every.parent.fid_objno == (uint32_t)here.st_ino && every.parent_id == here.st_ino);
    CHECK(every.encoding == 0x7e && every.access == (R_OK | W_OK) && !every.acl.attr_length && !every.clump && every.length == s.st_size &&
          every.alone == s.st_blocks * 512 && every.volume.val[0] == s.st_dev);
    const char *inside = (char *)&every.path + every.path.attr_dataoffset; size_t end = strlen(inside);
    CHECK(!strncmp(inside, "/mobile/", 8) && !strcmp(inside + end - 6, "/other") && every.path.attr_length == end + 1);
    list.fileattr = list.forkattr = 0; list.commonattr = ATTR_CMN_ADDEDTIME; FAILS(getattrlist("other", &list, &every, sizeof every, 0), EINVAL);
    list.commonattr = ATTR_CMN_NAME; list.dirattr = 0x40; FAILS(getattrlist("box", &list, &every, sizeof every, 0), EINVAL);
    list.dirattr = ATTR_DIR_ALLOCSIZE | ATTR_DIR_IOBLOCKSIZE | ATTR_DIR_DATALENGTH; list.commonattr = 0;
    struct __attribute__((packed)) { uint32_t size; int64_t allocated; uint32_t block; int64_t length; } folder;
    CHECK(!getattrlist("box", &list, &folder, sizeof folder, 0) && folder.size == sizeof folder && folder.block == 16384 && !stat("box", &s) && folder.length == s.st_size);
    list.dirattr = 0;
    list.commonattr = ATTR_CMN_FNDRINFO; memset(finder, 0, sizeof finder);
    CHECK(!setattrlist("other", &list, finder, sizeof finder, 0)); FAILS(getxattr("other", XATTR_FINDERINFO_NAME, finder, 32, 0, 0), ENOATTR);
    list.commonattr = ATTR_CMN_MODTIME; FAILS(setattrlist("locked", &list, &all, 16, 0), EPERM);
    // Flags and a time in one call: the lock that the call takes away does not refuse the time.
    list.commonattr = ATTR_CMN_MODTIME | ATTR_CMN_FLAGS; struct __attribute__((packed)) { struct timespec modified; uint32_t flags; } two = {{2000, 0}, UF_APPEND};
    FAILS(setattrlist("log", &list, &two, sizeof two, 0), EPERM); // the same flags stay in force
    two.flags = 0; CHECK(!setattrlist("log", &list, &two, sizeof two, 0) && !stat("log", &s) && !s.st_flags && s.st_mtimespec.tv_sec == 2000);
    CHECK(!chflags("log", UF_APPEND | UF_HIDDEN));
    list.commonattr = ATTR_CMN_BKUPTIME | ATTR_CMN_ADDEDTIME; struct timespec unused[2] = {{1, 0}, {1, 0}};
    CHECK(!setattrlist("other", &list, unused, sizeof unused, 0));
    return 0;
}

static int forks(void) {
    char text[16]; CHECK(!make("fork", ""));
    FAILS(getxattr("fork", XATTR_RESOURCEFORK_NAME, text, 16, 0, 0), ENOATTR);
    CHECK(!setxattr("fork", XATTR_RESOURCEFORK_NAME, "abcdef", 6, 0, 0) && !setxattr("fork", XATTR_RESOURCEFORK_NAME, "XY", 2, 4, 0));
    CHECK(!setxattr("fork", XATTR_RESOURCEFORK_NAME, "gh", 2, 6, 0) && getxattr("fork", XATTR_RESOURCEFORK_NAME, 0, 0, 0, 0) == 8);
    CHECK(getxattr("fork", XATTR_RESOURCEFORK_NAME, text, 3, 3, 0) == 3 && !memcmp(text, "dXY", 3));
    CHECK(getxattr("fork", XATTR_RESOURCEFORK_NAME, text, 16, 7, 0) == 1 && getxattr("fork", XATTR_RESOURCEFORK_NAME, text, 16, 90, 0) == 0);
    FAILS(setxattr("fork", XATTR_RESOURCEFORK_NAME, "x", 1, 0, XATTR_CREATE), EEXIST);
    FAILS(setxattr("box", XATTR_RESOURCEFORK_NAME, "x", 1, 0, 0), EPERM);
    CHECK(listxattr("fork", 0, 0, 0) == sizeof XATTR_RESOURCEFORK_NAME && !removexattr("fork", XATTR_RESOURCEFORK_NAME, 0));
    FAILS(removexattr("fork", XATTR_RESOURCEFORK_NAME, 0), ENOATTR);
    return 0;
}

static atomic_int opened;
static void *late_writer(void *unused) {
    usleep(100000);
    int fd = open("pipe", O_WRONLY); atomic_store(&opened, fd);
    write(fd, "hello", 5); usleep(50000); close(fd);
    return 0;
}
static void on_alarm(int number) {}

static int fifos(void) {
    struct stat s; char text[9000]; int in, out, both, count; pthread_t thread;
    CHECK(!mkfifo("pipe", 0640) && !stat("pipe", &s) && S_ISFIFO(s.st_mode) && (s.st_mode & 0777) == 0640 && s.st_size == 0);
    FAILS(mkfifo("pipe", 0600), EEXIST); FAILS(mkfifo("none/pipe", 0600), ENOENT);
    CHECK(!mkfifoat(AT_FDCWD, "second", 0600) && !mknod("third", S_IFIFO | 0600, 0) && !unlink("second") && !unlink("third"));
    FAILS(mknod("device", S_IFCHR | 0600, 0), EPERM);
    DIR *here = opendir("."); int kind = 0; CHECK(here);
    for (struct dirent *e; (e = readdir(here));) if (!strcmp(e->d_name, "pipe")) kind = e->d_type;
    closedir(here); CHECK(kind == DT_FIFO);
    // A writer without a reader is refused or waits; a reader waits for the first writer.
    FAILS(open("pipe", O_WRONLY | O_NONBLOCK), ENXIO);
    signal(SIGALRM, on_alarm); siginterrupt(SIGALRM, 1);
    struct itimerval soon = {{0, 0}, {0, 100000}}; setitimer(ITIMER_REAL, &soon, 0);
    FAILS(open("pipe", O_WRONLY), EINTR);
    CHECK(!pthread_create(&thread, 0, late_writer, 0));
    CHECK((in = open("pipe", O_RDONLY)) >= 0 && read(in, text, 9) == 5 && !memcmp(text, "hello", 5) && read(in, text, 9) == 0);
    CHECK(!pthread_join(thread, 0) && atomic_load(&opened) > 0);
    FAILS(write(in, "x", 1), EBADF); FAILS(lseek(in, 0, SEEK_SET), ESPIPE); FAILS(ftruncate(in, 0), EINVAL); FAILS(flock(in, LOCK_SH), ENOTSUP);
    CHECK(mmap(0, 16384, PROT_READ, MAP_PRIVATE, in, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(fpathconf(in, _PC_PIPE_BUF) == 512 && fpathconf(in, _PC_LINK_MAX) == 32767); FAILS(fpathconf(in, _PC_NAME_MAX), EINVAL);
    CHECK(!close(in));

    CHECK((in = open("pipe", O_RDONLY | O_NONBLOCK)) >= 0 && read(in, text, 1) == 0); // no writer: the end
    CHECK((out = open("pipe", O_WRONLY | O_NONBLOCK)) >= 0); FAILS(read(in, text, 1), EAGAIN);
    struct pollfd p[2] = {{in, POLLIN, 0}, {out, POLLOUT, 0}};
    CHECK(poll(p, 2, 0) == 1 && p[1].revents == POLLOUT);
    memset(text, 'z', sizeof text);
    CHECK(write(out, text, 8000) == 8000 && !ioctl(in, FIONREAD, &count) && count == 8000);
    FAILS(write(out, text, 300), EAGAIN); // up to PIPE_BUF bytes go together or not at all
    CHECK(write(out, text, 100) == 100 && poll(p, 1, 0) == 1 && p[0].revents == POLLIN);
    int queue = kqueue(); struct kevent change, event; struct timespec now = {0, 0};
    EV_SET(&change, in, EVFILT_READ, EV_ADD, 0, 0, 0);
    CHECK(queue >= 0 && !kevent(queue, &change, 1, 0, 0, 0) && kevent(queue, 0, 0, &event, 1, &now) == 1 && event.data == 8100 && !(event.flags & EV_EOF));
    CHECK(read(in, text, sizeof text) == 8100 && kevent(queue, 0, 0, &event, 1, &now) == 0);
    CHECK((both = open("pipe", O_RDWR)) >= 0 && write(both, "ab", 2) == 2 && read(in, text, 9) == 2 && !close(both));
    CHECK(write(out, "last", 4) == 4 && !close(out) && read(in, text, 9) == 4 && read(in, text, 9) == 0);
    fd_set set; FD_ZERO(&set); FD_SET(in, &set); struct timeval none = {0, 0};
    CHECK(select(in + 1, &set, 0, 0, &none) >= 0);
    CHECK((out = open("pipe", O_WRONLY)) >= 0 && !close(in)); signal(SIGPIPE, SIG_IGN); FAILS(write(out, "x", 1), EPIPE); CHECK(!close(out));
    // What nobody read goes with the last one that had it open.
    CHECK((both = open("pipe", O_RDWR)) >= 0 && write(both, "gone", 4) == 4 && !close(both));
    CHECK((in = open("pipe", O_RDONLY | O_NONBLOCK)) >= 0 && read(in, text, 9) == 0 && !close(in) && !close(queue));
    return 0;
}

static int others(void) {
    struct stat s; int fd = open("other", O_RDONLY); CHECK(fd >= 0 && !symlink(".", "loop"));
    CHECK(!fstatat(fd, "", &s, AT_FDONLY) && s.st_flags == UF_HIDDEN);
    CHECK(!fstatat(AT_FDCWD, "other", &s, AT_SYMLINK_NOFOLLOW_ANY)); FAILS(fstatat(AT_FDCWD, "loop/other", &s, AT_SYMLINK_NOFOLLOW_ANY), ELOOP);
    FAILS(fstatat(AT_FDCWD, "other", &s, 0x4000), EINVAL);
    FAILS(open_dprotected_np("other", O_RDWR, 0, 1), EINVAL);
    CHECK(pathconf("/", _PC_FILESIZEBITS) == 56 && pathconf("other", _PC_LINK_MAX) == 32767 && pathconf("other", _PC_XATTR_SIZE_BITS) == 56);
    FAILS(pathconf("other", _PC_MAX_INPUT), EINVAL); FAILS(pathconf("other", 99), EINVAL);
    // Advice about a mapped file never changes it.
    CHECK(!ftruncate(fd = open("big", O_CREAT | O_RDWR, 0644), 65536));
    char *file = mmap(0, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0); CHECK(file != MAP_FAILED);
    memset(file, 7, 65536);
    CHECK(!madvise(file, 65536, MADV_FREE) && !madvise(file, 65536, MADV_FREE_REUSABLE) && !madvise(file, 65536, MADV_FREE_REUSE) &&
          !madvise(file, 65536, MADV_ZERO_WIRED_PAGES) && file[0] == 7 && file[65535] == 7);
    // readv of a file, a pipe and a kqueue.
    char one[3] = {0}, two[9] = {0}; struct iovec parts[2] = {{one, 2}, {two, 8}}; int ends[2], events = kqueue();
    CHECK(pwrite(fd, "scatter", 7, 65529) == 7 && lseek(fd, 65529, SEEK_SET) == 65529);
    CHECK(readv(fd, parts, 2) == 7 && !strcmp(one, "sc") && !strcmp(two, "atter") && lseek(fd, 0, SEEK_CUR) == 65536 && readv(fd, parts, 2) == 0);
    FAILS(readv(fd, parts, 0), EINVAL); FAILS(readv(-1, parts, 1), EBADF);
    memset(two, 0, sizeof two);
    CHECK(!pipe(ends) && write(ends[1], "vector", 6) == 6 && readv(ends[0], parts, 2) == 6 && !strcmp(one, "ve") && !strcmp(two, "ctor"));
    CHECK(!close(ends[1]) && readv(ends[0], parts, 2) == 0 && !close(ends[0]));
    FAILS(read(events, one, 1), ENXIO); FAILS(write(events, one, 1), ENXIO); CHECK(!close(events));
    FAILS(chroot("."), EPERM); FAILS(mount("apfs", ".", 0, 0), EPERM); FAILS(unmount(".", 0), EINVAL); FAILS(revoke("other"), ENOTSUP);
    FAILS(syscall(SYS_settimeofday, &(struct timeval){1, 0}, 0), EPERM); FAILS(undelete("other"), ENOTSUP);
    return 0;
}

int main(int argc, char **argv) {
    char *home = getenv("HOME"); CHECK(home && !chdir(home) && !chdir("tmp"));
    if (argc > 1 && !strcmp(argv[1], "again")) {
        struct stat s;
        CHECK(flags_of("locked") == (UF_IMMUTABLE | UF_HIDDEN) && flags_of("log") == (UF_APPEND | UF_HIDDEN) && flags_of("way") == UF_HIDDEN);
        FAILS(unlink("locked"), EPERM); CHECK(!chflags("locked", 0) && !unlink("locked"));
        CHECK(!stat("pipe", &s) && S_ISFIFO(s.st_mode)); int fd = open("pipe", O_RDWR); char text[4];
        CHECK(fd >= 0 && write(fd, "ab", 2) == 2 && read(fd, text, 4) == 2 && !close(fd) && !unlink("pipe"));
        puts("file flags and named pipes are still there");
        return 0;
    }
    if (flags() || forks() || fifos() || others()) return 1;
    puts("file flags, forks, named pipes and attributes verified");
    return 0;
}
