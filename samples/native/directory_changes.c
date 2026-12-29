// A name must be looked up again after something changed one of its directories.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("directory changes: line %d, errno %d\n", __LINE__, errno); return 1; } } while (0)
static int found(const char *path) { struct stat s; return stat(path, &s) ? -errno : 1; }
int main(void) {
    char root[1024];
    snprintf(root, sizeof root, "%s/tmp/directory-changes-%d", getenv("HOME"), getpid());
    CHECK(!mkdir(root, 0755) && !chdir(root));
    CHECK(!mkdir("one", 0755) && !mkdir("two", 0755));
    int fd = open("one/file", O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && !close(fd));
    CHECK(found("one/file") == 1 && found("one/missing") == -ENOENT);
    CHECK(!rename("one", "three"));
    CHECK(found("one/file") == -ENOENT && found("three/file") == 1);
    CHECK(!symlink("three", "link"));
    CHECK(found("link/file") == 1 && found("link/missing") == -ENOENT);
    CHECK(open("link/file", O_RDONLY | O_NOFOLLOW_ANY) < 0 && errno == ELOOP); // the directory was just resolved
    CHECK(!unlink("link") && found("link/file") == -ENOENT);
    CHECK(!symlink("two", "link") && found("link/file") == -ENOENT);
    CHECK(!unlink("link") && !symlink("three", "link") && found("link/file") == 1);
    CHECK(!chmod("three", 0600) && found("three/file") == -EACCES && found("link/file") == -EACCES);
    CHECK(!chmod("three", 0755) && found("three/file") == 1);
    CHECK(found("three/file/below") == -ENOTDIR || errno == ENOENT);
    fd = open("three/new", O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && !close(fd) && found("link/new") == 1);
    CHECK(!unlink("three/new") && found("link/new") == -ENOENT);
    CHECK(!unlink("three/file") && !rmdir("three") && found("three/file") == -ENOENT && found("link/file") == -ENOENT);
    // Descriptors: always the lowest free number.
    int a = open("two", O_RDONLY), b = open("two", O_RDONLY), c = open("two", O_RDONLY);
    CHECK(b == a + 1 && c == b + 1 && !close(b) && open("two", O_RDONLY) == b && !close(a) && open("two", O_RDONLY) == a);
    // renamex_np (vfs_syscalls.c renameatx_np): SWAP exchanges two names and
    // their contents, EXCL refuses an existing target, both together is EINVAL.
    fd = open("two/a", O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "aa", 2) == 2 && !close(fd));
    fd = open("two/b", O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "bbb", 3) == 3 && !close(fd));
    struct stat sa, sb, after_a, after_b;
    CHECK(!stat("two/a", &sa) && !stat("two/b", &sb));
    CHECK(!renamex_np("two/a", "two/b", RENAME_SWAP));
    CHECK(!stat("two/a", &after_a) && !stat("two/b", &after_b));
    CHECK(after_a.st_size == 3 && after_b.st_size == 2 && after_a.st_ino == sb.st_ino && after_b.st_ino == sa.st_ino);
    CHECK(renamex_np("two/a", "two/missing", RENAME_SWAP) && errno == ENOENT);
    CHECK(renamex_np("two/a", "two/b", RENAME_EXCL) && errno == EEXIST);
    CHECK(renamex_np("two/a", "two/c", RENAME_EXCL | RENAME_SWAP) && errno == EINVAL);
    CHECK(!renamex_np("two/a", "two/c", RENAME_EXCL) && found("two/a") == -ENOENT && found("two/c") == 1);
    CHECK(!mkdir("two/d", 0755) && !mkdir("two/e", 0755) && !mkdir("two/d/inner", 0755));
    CHECK(!renameatx_np(AT_FDCWD, "two/d", AT_FDCWD, "two/e", RENAME_SWAP));
    CHECK(found("two/e/inner") == 1 && found("two/d/inner") == -ENOENT);
    CHECK(renamex_np("two/e", "two/e/inner", RENAME_SWAP) && errno == EINVAL);
    // What is below a directory goes with it. Names that only begin the same stay, in whatever order they are kept:
    // '-' and '.' come before '/', '0' after it.
    static const char *const beside[] = {"two/n", "two/n-1", "two/n.d", "two/n0", "two/n00"};
    for (int i = 0; i < 5; ++i) {
        char inner[32];
        snprintf(inner, sizeof inner, "%s/%d", beside[i], i);
        CHECK(!mkdir(beside[i], 0755) && !mkdir(inner, 0755));
    }
    CHECK(!mkdir("two/n/0/deep", 0755) && !rename("two/n", "two/n.e") && found("two/n") == -ENOENT && found("two/n/0") == -ENOENT);
    CHECK(found("two/n.e/0/deep") == 1 && found("two/n-1/1") == 1 && found("two/n.d/2") == 1 && found("two/n0/3") == 1 && found("two/n00/4") == 1);
    CHECK(!renamex_np("two/n.e", "two/n0", RENAME_SWAP) && found("two/n0/0/deep") == 1 && found("two/n.e/3") == 1);
    CHECK(found("two/n0/3") == -ENOENT && found("two/n.e/0") == -ENOENT && found("two/n00/4") == 1 && found("two/n.d/2") == 1);
    CHECK(!rmdir("two/n0/0/deep") && !rmdir("two/n0/0") && !rmdir("two/n0") && !rmdir("two/n.e/3") && !rmdir("two/n.e"));
    CHECK(!rmdir("two/n-1/1") && !rmdir("two/n-1") && !rmdir("two/n.d/2") && !rmdir("two/n.d") && !rmdir("two/n00/4") && !rmdir("two/n00"));
    // O_SEARCH (O_EXEC | O_DIRECTORY): a directory descriptor for *at lookups
    // only, without FREAD; O_EXEC alone on a directory is EISDIR, and O_EXEC
    // needs an execute bit on a regular file (vfs_subr.c vn_authorize_open_existing).
    int search = open("two", O_SEARCH | O_CLOEXEC);
    CHECK(search >= 0 && (fcntl(search, F_GETFL) & O_EXEC) && faccessat(search, "e/inner", F_OK, 0) == 0);
    char byte;
    CHECK(read(search, &byte, 1) == -1 && errno == EBADF);
    CHECK(open("two", O_EXEC) == -1 && errno == EISDIR);
    CHECK(open("two/b", O_SEARCH) == -1 && errno == ENOTDIR);
    CHECK(open("two/b", O_EXEC) == -1 && errno == EACCES);
    CHECK(open("two", O_SEARCH | O_RDWR) == -1 && errno == EINVAL);
    CHECK(!chmod("two/b", 0755) && (fd = openat(search, "b", O_EXEC)) >= 0);
    CHECK(read(fd, &byte, 1) == -1 && errno == EBADF && write(fd, &byte, 1) == -1 && errno == EBADF);
    CHECK(!close(fd) && !close(search));
    // decmpfs_update_attributes: UF_COMPRESSED without a decmpfs attribute is dropped.
    CHECK(!chflags("two/c", UF_COMPRESSED) && !stat("two/c", &sa) && !(sa.st_flags & UF_COMPRESSED) && sa.st_size == 3);
    CHECK(!rmdir("two/e/inner") && !rmdir("two/e") && !rmdir("two/d") && !unlink("two/b") && !unlink("two/c"));
    CHECK(!unlink("link") && !rmdir("two") && !chdir("/") && !rmdir(root));
    puts("changed directories are looked up again; renamex_np swap and exclusive; O_SEARCH");
    return 0;
}