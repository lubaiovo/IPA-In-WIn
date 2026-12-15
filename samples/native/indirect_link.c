// syscall(2), the arm64 indirect entry (x16 = 0, number in x0), and the error
// paths of link/linkat (xnu-10002.81.5 vfs_syscalls.c linkat_internal), and
// hard links on the data volume: one vnode under two names, kept across runs.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static int err(long r) { return r == -1 ? errno : 0; }

// bsd/sys/mount_internal.h struct user64_statfs (kernel MNAMELEN 90).
struct old_statfs {
    short otype, oflags;
    long bsize, iosize, blocks, bfree, bavail, files, ffree;
    int fsid[2];
    unsigned owner;
    short reserved1, type;
    long flags, reserved2[2];
    char fstype[15], on[90], from[90], reserved3;
    long reserved4[4];
};

static int same(const struct old_statfs* old, const struct statfs* now) {
    return old->otype == 0 && old->bsize == now->f_bsize && old->blocks == now->f_blocks &&
           old->bfree == now->f_bfree && old->files == now->f_files && old->fsid[0] == now->f_fsid.val[0] &&
           old->owner == now->f_owner && old->type == (short)now->f_type && old->flags == now->f_flags &&
           !strcmp(old->fstype, now->f_fstypename) && !strcmp(old->on, now->f_mntonname) &&
           !strcmp(old->from, now->f_mntfromname) && ((const unsigned char*)old)[303] == 0x5a;
}

// "keep": two names of one file; "check" (a later run on the same device
// state): both names survived as one vnode, and dropping one keeps the other.
static int hard_links(const char* mode) {
    char dir[512], a[600], b[600], c[600];
    snprintf(dir, sizeof dir, "%s/tmp/hard-links", getenv("HOME"));
    snprintf(a, sizeof a, "%s/a", dir);
    snprintf(b, sizeof b, "%s/b", dir);
    snprintf(c, sizeof c, "%s/c", dir);
    struct stat sa, sb;
    if (!strcmp(mode, "keep")) {
        if (mkdir(dir, 0755)) return 1;
        int fd = open(a, O_CREAT | O_WRONLY, 0644);
        if (fd < 0 || write(fd, "kept", 4) != 4 || close(fd)) return 2;
        if (link(a, b)) return 3;
        if (stat(a, &sa) || stat(b, &sb) || sa.st_ino != sb.st_ino || sa.st_nlink != 2) return 4;
        // A write through one name shows through the other.
        fd = open(b, O_WRONLY | O_APPEND);
        if (fd < 0 || write(fd, "!", 1) != 1 || close(fd)) return 5;
        if (stat(a, &sa) || sa.st_size != 5) return 6;
        // rename of one name onto the other name of the same vnode does nothing.
        if (rename(a, b) || stat(a, &sa) || stat(b, &sb) || sa.st_nlink != 2) return 7;
        printf("hard link keep ino=%d nlink=%d size=%lld\n", sa.st_ino == sb.st_ino, (int)sa.st_nlink, (long long)sa.st_size);
        return 0;
    }
    char text[8] = {0};
    if (stat(a, &sa) || stat(b, &sb)) return 11;
    const int same = sa.st_ino == sb.st_ino, links = (int)sb.st_nlink;
    // Drop the first name: the other keeps the vnode and its contents.
    if (unlink(a) || stat(b, &sb)) return 12;
    int fd = open(b, O_RDONLY);
    if (fd < 0 || read(fd, text, sizeof text - 1) != 5 || close(fd)) return 13;
    // A third name after the first is gone, then rename a name away.
    if (link(b, c) || rename(c, a) || stat(a, &sa) || sa.st_nlink != 2 || sa.st_ino != sb.st_ino) return 14;
    if (unlink(a) || unlink(b) || rmdir(dir)) return 15;
    printf("hard link check ino=%d nlink=%d after_unlink=%d text=%s\n", same, links, (int)sb.st_nlink, text);
    return 0;
}

// "replace1", "replace2", ... (runs on one device state): each run reads the
// value the run before saved, then saves its own the way CFPreferences does:
// a new temporary file, fsync, renameat over the old name through a
// directory descriptor.
static int replace_round(int round) {
    char dir[512], tmp[600], value[16] = {0}, text[16];
    snprintf(dir, sizeof dir, "%s/tmp/replace", getenv("HOME"));
    if (round == 1 && mkdir(dir, 0755)) return 21;
    int dirfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dirfd < 0) return 22;
    int fd = openat(dirfd, "value", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, value, sizeof value - 1) < 0 || close(fd)) return 23;
    } else if (errno != ENOENT) return 24;
    snprintf(tmp, sizeof tmp, "%s/value.XXXXXX", dir);
    fd = mkstemp(tmp);
    const int length = snprintf(text, sizeof text, "round%d", round);
    if (fd < 0 || write(fd, text, length) != length || fsync(fd) || close(fd)) return 25;
    if (renameat(AT_FDCWD, tmp, dirfd, "value") || close(dirfd)) return 26;
    printf("replace %d read=%s\n", round, value[0] ? value : "none");
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strncmp(argv[1], "replace", 7)) return replace_round(atoi(argv[1] + 7));
    if (argc > 1) return hard_links(argv[1]);
    char dir[512], file[600], name[600], missing[600];
    snprintf(dir, sizeof dir, "%s/tmp/indirect-link-%d", getenv("HOME"), getpid());
    snprintf(file, sizeof file, "%s/file", dir);
    snprintf(name, sizeof name, "%s/name", dir);
    snprintf(missing, sizeof missing, "%s/missing", dir);
    if (mkdir(dir, 0755)) printf("mkdir %s errno=%d\n", dir, errno);
    int fd = open(file, O_CREAT | O_WRONLY, 0644);
    if (fd < 0) printf("open errno=%d\n", errno);
    write(fd, "x", 1);
    close(fd);

    // syscall(SYS_getpid) through x16 = 0; seven arguments through pread.
    const int pid = (int)syscall(SYS_getpid);
    char byte = 0;
    fd = open(file, O_RDONLY);
    const long n = syscall(SYS_pread, fd, &byte, 1, 0);
    close(fd);

    const int absent = err(syscall(SYS_link, missing, name));
    const int system = err(syscall(SYS_link, "/System/Library/CoreServices/SystemVersion.plist", name));
    const int directory = err(syscall(SYS_link, dir, name));
    const int exists = err(syscall(SYS_link, file, file));
    const int parent = err(link(file, "/private/var/mobile/no-such-dir/name"));
    const int flags = err(linkat(AT_FDCWD, file, AT_FDCWD, name, 0x20));
    printf("indirect pid=%d pread=%ld/%c link absent=%d system=%d dir=%d exists=%d parent=%d flags=%d\n",
           pid == getpid(), n, byte, absent, system, directory, exists, parent, flags);
    struct old_statfs old;
    struct statfs now;
    memset(&old, 0x5a, sizeof old);
    const int root = syscall(SYS_statfs, "/", &old) == 0 && statfs("/", &now) == 0 && same(&old, &now);
    memset(&old, 0x5a, sizeof old);
    fd = open(file, O_RDONLY);
    const int data = syscall(SYS_fstatfs, fd, &old) == 0 && fstatfs(fd, &now) == 0 && same(&old, &now);
    close(fd);
    const int missing_fs = err(syscall(SYS_statfs, missing, &old));
    printf("old statfs size=%zu root=%d data=%d missing=%d\n", sizeof old, root, data, missing_fs);

    // work_interval_ctl (499): CREATE2 needs com.apple.private.kernel.work-interval.
    unsigned long long params[5] = {0};
    const int create = err(syscall(499, 4, 0, params, 16));
    const int short_create = err(syscall(499, 4, 0, params, 8));
    const int unjoin = err(syscall(499, 5, 0, 0, 0));
    const int join = err(syscall(499, 5, 0x103, 0, 0));
    const int notify = err(syscall(499, 3, 1, params, 40));
    const int unknown = err(syscall(499, 99, 0, 0, 0));
    printf("work interval create=%d short=%d unjoin=%d join=%d notify=%d unknown=%d\n",
           create, short_create, unjoin, join, notify, unknown);
    // 0x30000000 CA_CLIENT: one per App task, created and joined by this thread.
    params[0] = 0; params[1] = 0x30000000ull << 32;
    const int ca_client = err(syscall(499, 4, 0, params, 16));
    const unsigned long long wid = params[0];
    const unsigned flags_out = (unsigned)(params[1] >> 32);
    params[0] = 0; params[1] = 0x6ull << 32;
    const int busy = err(syscall(499, 4, 0, params, 16));
    unsigned long long note[5] = {1, 2, 3, 4, 0};
    const int notified = err(syscall(499, 3, wid, note, 40));
    unsigned long long inst[12] = {wid, 77, 10, 0, 20, 0, 0, 0, 0, 0, 0, 0};
    const int started = err(syscall(499, 6, wid, inst, 0x60));
    const int finished = err(syscall(499, 8, wid, inst, 0x60));
    const int destroyed = err(syscall(499, 2, wid, 0, 0));
    const int destroyed2 = err(syscall(499, 2, wid, 0, 0));
    params[0] = 0; params[1] = 0x30000000ull << 32;
    const int ca_again = err(syscall(499, 4, 0, params, 16));
    // UNRESTRICTED (0x4) needs GROUP (0x2).
    params[0] = 0; params[1] = 0x4ull << 32;
    const int no_group = err(syscall(499, 4, 0, params, 16));
    params[0] = 0; params[1] = 0x6ull << 32;
    const int group = err(syscall(499, 4, 0, params, 16));
    const int left = err(syscall(499, 5, 0, 0, 0));
    printf("work interval ca=%d id>0=%d flags=%#x busy=%d notify=%d start=%d inst=%llu finish=%d destroy=%d/%d "
           "ca_again=%d nogroup=%d group=%d id2>id=%d leave=%d\n",
           ca_client, wid > 0, flags_out, busy, notified, started, inst[1], finished, destroyed, destroyed2,
           ca_again, no_group, group, params[0] > wid, left);    unlink(file);
    rmdir(dir);
    return 0;
}
