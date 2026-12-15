// xnu-10002.81.5 vfs_syscalls.c (chown and chmod) and kern_resource.c
// (IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES). Run in an isolated guest.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <poll.h>
#include <sys/attr.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

extern int getiopolicy_np(int type, int scope);
extern int setiopolicy_np(int type, int scope, int policy);
extern int guarded_open_np(const char *, const uint64_t *, unsigned, int, ...);
extern int guarded_close_np(int, const uint64_t *);
extern int change_fdguard_np(int, const uint64_t *, unsigned, const uint64_t *, unsigned, int *);
extern ssize_t guarded_pwrite_np(int, const uint64_t *, const void *, size_t, off_t);
extern ssize_t guarded_write_np(int, const uint64_t *, const void *, size_t);

// kern_event.c kqueue_select: a kqueue is readable while events are queued.
static int queue_readable(int queue, int use_select) {
    if (use_select) {
        fd_set reads, writes;
        FD_ZERO(&reads); FD_ZERO(&writes);
        FD_SET(queue, &reads); FD_SET(queue, &writes);
        const struct timespec brief = {0, 1000};
        int n = pselect(queue + 1, &reads, &writes, NULL, &brief, NULL);
        return n == 1 && FD_ISSET(queue, &reads) && !FD_ISSET(queue, &writes);
    }
    struct pollfd p = {queue, POLLIN | POLLOUT, 0};
    return poll(&p, 1, 0) == 1 && p.revents == (POLLIN);
}

static void *read_policy(void *result) {
    int *error = result;
    *error = getiopolicy_np(3, 0) != 2 || getiopolicy_np(3, 1) != 0 ||
             setiopolicy_np(3, 1, 2) || getiopolicy_np(3, 1) != 2;
    return NULL;
}

static int verify_chown(const char *phase) {
    const char *path = "/private/var/tmp/chown-policy-test";
    const uid_t self = geteuid();
    const gid_t group = getegid();
    struct stat st;
    if (!strcmp(phase, "chown-create")) {
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0640);
        int queue = kqueue();
        struct kevent watch, event;
        const struct timespec poll = {0, 0};
        if (fd < 0 || queue < 0 || chmod(path, 06740)) return 30;
        EV_SET(&watch, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_ATTRIB, 0, NULL);
        if (kevent(queue, &watch, 1, NULL, 0, NULL) ||
            chown(path, 0, -1) != -1 || errno != EPERM || kevent(queue, NULL, 0, &event, 1, &poll) != 0 ||
            chown(path, -1, -1) || kevent(queue, NULL, 0, &event, 1, &poll) != 1 ||
            event.ident != (uintptr_t)fd || event.fflags != NOTE_ATTRIB || close(queue) || close(fd) ||
            stat(path, &st) || st.st_uid != self || st.st_gid != group || (st.st_mode & 07777) != 06740)
            return 30;
        puts("chown denial is silent; two omitted IDs preserve mode and post NOTE_ATTRIB");
    } else if (!strcmp(phase, "chown-change")) {
        if (stat(path, &st) || st.st_uid != self || st.st_gid == group) return 31;
        gid_t prior_group = st.st_gid;
        if (chown(path, 0, group) != -1 || errno != EPERM || chown(path, -1, 17) != -1 || errno != EPERM ||
            stat(path, &st) || st.st_uid != self || st.st_gid != prior_group || (st.st_mode & 07777) != 06740)
            return 32;
        if (chown(path, -1, group) || stat(path, &st) || st.st_uid != self || st.st_gid != group ||
            (st.st_mode & 07777) != 0740 || chmod(path, 06740) || chown(path, self, -1) ||
            stat(path, &st) || (st.st_mode & 07777) != 0740) return 33;
        if (chown("/var", self, -1) != -1 || errno != EPERM ||
            chown("/", -1, -1) != -1 || errno != EROFS ||
            chown("/private/var/tmp/no-chown-test-file", -1, -1) != -1 || errno != ENOENT) return 34;
    } else if (!strcmp(phase, "chown-readback")) {
        if (stat(path, &st) || st.st_uid != self || st.st_gid != group || (st.st_mode & 07777) != 0740 ||
            unlink(path)) return 35;
        puts("persisted chown group, mode, owner and permission failures verified");
    } else return 36;
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2) return verify_chown(argv[1]);
    if (getiopolicy_np(3, 0) != 1 || getiopolicy_np(3, 1) != 0 ||
        setiopolicy_np(3, 0, 2) || setiopolicy_np(3, 1, 1)) return 1;
    int error = 1;
    pthread_t child;
    if (pthread_create(&child, NULL, read_policy, &error) || pthread_join(child, NULL) || error ||
        getiopolicy_np(3, 1) != 1 || setiopolicy_np(3, 0, 0) || getiopolicy_np(3, 0) != 1 ||
        setiopolicy_np(3, 1, 0) || getiopolicy_np(3, 1) != 0 ||
        setiopolicy_np(3, 1, 99) != -1 || errno != EINVAL ||
        getiopolicy_np(3, 9) != -1) return 2;
    puts("dataless policy: process and two threads isolated, defaults restored");
    struct stat before, after;
    int dir = open("/var/tmp", O_RDONLY);
    if (dir < 0 && errno == ENOENT) return 0; // this configuration has no data volume
    if (dir < 0 || mkdirat(dir, "chmod-sample", 0700)) return 3;
    const char *file = "/var/tmp/chmod-sample/file";
    int fd = open(file, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || fstat(fd, &before) || chmod(file, 0400) || fstat(fd, &after) ||
        (after.st_mode & 07777) != 0400 || before.st_ino != after.st_ino ||
        before.st_mtimespec.tv_nsec != after.st_mtimespec.tv_nsec ||
        open(file, O_WRONLY) != -1 || errno != EACCES || write(fd, "x", 1) != 1) return 4;
    if (fchmodat(dir, "chmod-sample", 0000, 0) || stat(file, &after) != -1 || errno != EACCES ||
        fchmodat(dir, "chmod-sample", 0700, 0) || unlink(file) || fchmod(fd, 0640) ||
        fstat(fd, &after) || (after.st_mode & 07777) != 0640 || close(fd)) return 5;
    if (chmod("/var", 0777) != -1 || errno != EPERM ||
        chmod("/", 0777) != -1 || errno != EROFS ||
        chmod(file, 0600) != -1 || errno != ENOENT ||
        fchmod(-1, 0600) != -1 || errno != EBADF ||
        fchmodat(dir, "chmod-sample", 0700, 0xffff) != -1 || errno != EINVAL ||
        unlinkat(dir, "chmod-sample", AT_REMOVEDIR) || close(dir)) return 6;
    puts("chmod: owner bits, search, open-unlinked descriptor and errors verified");
    const char *path = "/var/tmp/guarded-sample";
    uint64_t key = 9971, other = 53;
    if (guarded_open_np(path, &key, 31, O_RDWR | O_CREAT, 0600) != -1 || errno != EINVAL) return 7;
    fd = guarded_open_np(path, &key, 31, O_RDWR | O_CREAT | O_CLOEXEC | O_EXCL, 0600);
    char out[4] = {};
    if (fd < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC || fcntl(fd, F_GETFL) != O_RDWR ||
        fcntl(fd, 96) != 0 || fcntl(fd, 95, 1) || fcntl(fd, 96) != 1 ||
        fcntl(fd, 95, 0) != -1 || errno != EPERM ||
        guarded_write_np(fd, &key, "abc", 3) != 3 || guarded_pwrite_np(fd, &key, "z", 1, 1) != 1 ||
        guarded_pwrite_np(fd, &other, "q", 1, 0) != -1 || errno != EPERM ||
        guarded_close_np(fd, &other) != -1 || errno != EPERM ||
        pread(fd, out, 3, 0) != 3 || out[0] != 'a' || out[1] != 'z' || out[2] != 'c' ||
        lseek(fd, 0, SEEK_CUR) != 3 || guarded_close_np(fd, &key) || unlink(path)) return 8;
    puts("guarded file: matched write/pwrite/close, mismatch preserved bytes and descriptor");
    // kern_guarded.c::change_fdguard_np: adding a guard sets FP_CLOEXEC, the
    // old fdflags come back through fdflagsp, a replacement or removal must
    // name the current guard and attributes, removal restores the fdflags given.
    fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    int flags = -1, none = 0;
    uint64_t zero = 0;
    if (fd < 0 || change_fdguard_np(fd, NULL, 0, NULL, 0, NULL) != -1 || errno != EINVAL ||
        change_fdguard_np(fd, &key, 2, &other, 2, NULL) != -1 || errno != EINVAL ||
        change_fdguard_np(fd, NULL, 0, &other, 1, NULL) != -1 || errno != EINVAL ||
        change_fdguard_np(fd, NULL, 0, &zero, 2, NULL) != -1 || errno != EINVAL ||
        change_fdguard_np(fd, NULL, 0, &key, 2, &flags) || flags != 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC ||
        change_fdguard_np(fd, NULL, 0, &other, 2, NULL) != -1 || errno != EINVAL ||
        change_fdguard_np(fd, &other, 2, &other, 3, NULL) != -1 || errno != EPERM ||
        change_fdguard_np(fd, &key, 3, &other, 3, NULL) != -1 || errno != EPERM ||
        change_fdguard_np(fd, &key, 2, &other, 3, &flags) || flags != FD_CLOEXEC ||
        guarded_close_np(fd, &key) != -1 || errno != EPERM ||
        // The old fdflags are copied out before the attributes are checked:
        // FD_CLOEXEC | FD_CLOFORK (GUARD_CLOSE sets FP_CLOFORK).
        change_fdguard_np(fd, &other, 3, NULL, 1, &none) != -1 || errno != EINVAL || none != 3 ||
        (none = 0, change_fdguard_np(fd, &other, 3, NULL, 0, &none)) || none != 3 || fcntl(fd, F_GETFD) != 0 ||
        close(fd) || unlink(path)) return 9;
    puts("change_fdguard_np: add, replace, remove and their errors verified");
    // vfs_attrlist.c::setattrlist_internal unpacks ATTR_CMN_DATA_PROTECT_FLAGS;
    // on a volume without file protection the class stays unsupported and the
    // call succeeds, a short buffer is EINVAL and a read-only mount EROFS.
    struct attrlist protect = {ATTR_BIT_MAP_COUNT, 0, ATTR_CMN_DATA_PROTECT_FLAGS, 0, 0, 0, 0};
    uint32_t class_value = 3;
    fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || setattrlist(path, &protect, &class_value, sizeof class_value, 0) ||
        fsetattrlist(fd, &protect, &class_value, sizeof class_value, 0) ||
        setattrlist(path, &protect, &class_value, 2, 0) != -1 || errno != EINVAL ||
        setattrlist("/System/Library/CoreServices/SystemVersion.plist", &protect, &class_value, sizeof class_value, 0) != -1 ||
        errno != EROFS || close(fd) || unlink(path)) return 10;
    puts("setattrlist data protection class: accepted without file protection, short buffer and read-only errors");
    // kpi_vfs.c VNOP_WRITE posts NOTE_WRITE for write, pwrite and writev;
    // EV_CLEAR resets the accumulated hint after each delivery.
    fd = open("/var/tmp/vnode-write-sample", O_RDWR | O_CREAT | O_EXCL, 0600);
    int queue = kqueue();
    struct kevent watch, event;
    const struct timespec now = {0, 0};
    struct iovec parts[2] = {{"ab", 2}, {"cd", 2}};
    EV_SET(&watch, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_ATTRIB, 0, NULL);
    struct stat queued;
    if (fd < 0 || queue < 0 || kevent(queue, &watch, 1, NULL, 0, NULL) ||
        kevent(queue, NULL, 0, &event, 1, &now) != 0 || write(fd, "x", 1) != 1 ||
        fstat(queue, &queued) || queued.st_mode != S_IFIFO || queued.st_size != 1 || queued.st_blksize != 32 ||
        !queue_readable(queue, 1) || !queue_readable(queue, 0) ||
        kevent(queue, NULL, 0, &event, 1, &now) != 1 || event.fflags != NOTE_WRITE ||
        fstat(queue, &queued) || queued.st_size != 0 || queue_readable(queue, 1) || queue_readable(queue, 0) ||
        kevent(queue, NULL, 0, &event, 1, &now) != 0 || pwrite(fd, "y", 1, 9) != 1 ||
        kevent(queue, NULL, 0, &event, 1, &now) != 1 || event.fflags != NOTE_WRITE ||
        writev(fd, parts, 2) != 4 || fchmod(fd, 0640) ||
        kevent(queue, NULL, 0, &event, 1, &now) != 1 || event.fflags != (NOTE_WRITE | NOTE_ATTRIB) ||
        write(fd, "", 0) != 0 || kevent(queue, NULL, 0, &event, 1, &now) != 0 ||
        close(queue) || close(fd) || unlink("/var/tmp/vnode-write-sample")) return 11;
    puts("vnode NOTE_WRITE: write, pwrite and writev posted, cleared and merged with NOTE_ATTRIB");
    // kern_event.c kqueue_kqfilter/filt_kqueue: EVFILT_READ on a kqueue fd
    // is level triggered on kq_count and reports it in data; no self watch,
    // no other filter. Closing the watched kqueue drops the parent's note.
    fd = open("/var/tmp/nested-kqueue-sample", O_RDWR | O_CREAT | O_EXCL, 0600);
    int inner = kqueue(), parent = kqueue();
    struct kevent nested;
    EV_SET(&watch, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE, 0, NULL);
    EV_SET(&nested, inner, EVFILT_READ, EV_ADD, 0, 0, (void *)0x55);
    if (fd < 0 || inner < 0 || parent < 0 || kevent(inner, &watch, 1, NULL, 0, NULL) ||
        kevent(parent, &nested, 1, NULL, 0, NULL) ||
        kevent(parent, NULL, 0, &event, 1, &now) != 0 || write(fd, "n", 1) != 1 ||
        kevent(parent, NULL, 0, &event, 1, &now) != 1 || event.ident != (uintptr_t)inner ||
        event.filter != EVFILT_READ || event.data != 1 || event.udata != (void *)0x55 ||
        kevent(parent, NULL, 0, &event, 1, &now) != 1 ||
        kevent(inner, NULL, 0, &event, 1, &now) != 1 || event.fflags != NOTE_WRITE ||
        kevent(parent, NULL, 0, &event, 1, &now) != 0) return 12;
    EV_SET(&nested, parent, EVFILT_READ, EV_ADD, 0, 0, NULL);
    if (kevent(parent, &nested, 1, NULL, 0, NULL) != -1 || errno != EINVAL) return 13;
    EV_SET(&nested, inner, EVFILT_WRITE, EV_ADD, 0, 0, NULL);
    if (kevent(parent, &nested, 1, NULL, 0, NULL) != -1 || errno != EINVAL) return 14;
    if (write(fd, "m", 1) != 1 || kevent(parent, NULL, 0, &event, 1, &now) != 1 || close(inner) ||
        kevent(parent, NULL, 0, &event, 1, &now) != 0 || close(parent) || close(fd) || unlink("/var/tmp/nested-kqueue-sample")) return 15;
    puts("nested kqueue: EVFILT_READ data=kq_count, level triggered, self/write EINVAL, dropped on close");
    fd = open("/var/tmp", O_RDONLY);
    if (fd < 0 || fcntl(fd, 95, 1) != -1 || errno != EBADF) return 9;
    int alias = dup(fd);
    if (alias < 0 || fcntl(fd, 95, 1) != -1 || errno != EAGAIN || close(alias) || close(fd)) return 10;
    // vfs.generic: getvfsbyname walks VFS_MAXTYPENUM / VFS_CONF. The data
    // volume's type is the f_type statfs reports for it.
    struct vfsconf found, missing;
    struct statfs data;
    if (statfs("/var/tmp", &data) || getvfsbyname(data.f_fstypename, &found) ||
        found.vfc_typenum != (int)data.f_type || found.vfc_refcount < 1) return 16;
    errno = 0;
    if (getvfsbyname("no-such-fs", &missing) != -1 || errno != ENOENT) return 17;
    printf("vfs.generic: %s typenum=%d refcount=%d, unknown ENOENT\n", found.vfc_name, found.vfc_typenum, found.vfc_refcount);
    return 0;
}
