// A completed name change must be visible to another thread on its next
// lookup. A descriptor opened before the change must retain its vnode.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)
enum { rounds = 64 };
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int step;

// Odd steps publish the mutation, even steps acknowledge the reader's checks.
static void advance(int expected) {
    CHECK(!pthread_mutex_lock(&mutex));
    CHECK(step == expected);
    ++step;
    CHECK(!pthread_cond_signal(&changed));
    CHECK(!pthread_mutex_unlock(&mutex));
}
static void wait_for_step(int expected) {
    CHECK(!pthread_mutex_lock(&mutex));
    while (step != expected) CHECK(!pthread_cond_wait(&changed, &mutex));
    CHECK(!pthread_mutex_unlock(&mutex));
}
static void create(int value) {
    int fd = open("temp", O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && write(fd, &value, sizeof value) == sizeof value && !close(fd));
}
static void *mutate(void *unused) {
    for (int i = 0; i < rounds; ++i) {
        wait_for_step(8*i);
        create(2*i);
        CHECK(!rename("temp", "dir/live"));
        advance(8*i);
        wait_for_step(8*i+2);
        create(2*i+1);
        CHECK(!rename("temp", "dir/live"));
        advance(8*i+2);
        wait_for_step(8*i+4);
        CHECK(!rename("dir", "moved"));
        advance(8*i+4);
        wait_for_step(8*i+6);
        CHECK(!unlink("moved/live") && !rename("moved", "dir"));
        advance(8*i+6);
    }
    return NULL;
}
static void missing(const char *name) {
    struct stat st;
    CHECK(stat(name, &st) == -1 && errno == ENOENT);
    CHECK(open(name, O_RDONLY) == -1 && errno == ENOENT);
}
static void check_fd(int fd, int value) {
    int got;
    CHECK(pread(fd, &got, sizeof got, 0) == sizeof got && got == value);
}
static int current(const char *name, int value) {
    struct stat st, opened;
    CHECK(!stat(name, &st));
    int fd = open(name, O_RDONLY);
    CHECK(fd >= 0 && !fstat(fd, &opened) && opened.st_ino == st.st_ino);
    check_fd(fd, value);
    return fd;
}
int main(void) {
    char dir[1024];
    snprintf(dir, sizeof dir, "%s/tmp/race", getenv("HOME"));
    CHECK(!mkdir(dir, 0700) && !chdir(dir));
    CHECK(!mkdir("dir", 0700) && !symlink("dir", "via") && !symlink("via", "alias"));
    missing("alias/live");
    pthread_t writer;
    CHECK(!pthread_create(&writer, NULL, mutate, NULL));
    for (int i = 0; i < rounds; ++i) {
        wait_for_step(8*i+1);
        missing("temp");
        int old = current("alias/live", 2*i);
        advance(8*i+1);
        wait_for_step(8*i+3);
        int replacement = current("alias/live", 2*i+1);
        check_fd(old, 2*i);
        missing("moved/live");
        advance(8*i+3);
        wait_for_step(8*i+5);
        missing("alias/live");
        CHECK(!close(current("moved/live", 2*i+1)));
        advance(8*i+5);
        wait_for_step(8*i+7);
        missing("moved/live");
        missing("alias/live");
        check_fd(replacement, 2*i+1);
        check_fd(old, 2*i);
        CHECK(!close(old) && !close(replacement));
        advance(8*i+7);
    }
    CHECK(!pthread_join(writer, NULL));
    missing("dir/new");
    int fresh = open("dir/new", O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fresh >= 0 && !close(fresh) && !access("dir/new", F_OK));
    CHECK(!unlink("dir/new"));
    missing("dir/new");
    // The destination walk itself can cache a parent that the move removes.
    create(123);
    CHECK(!rename("temp", "dir/live"));
    missing("dir/new");
    CHECK(!link("dir/live", "dir/new") && !close(current("dir/new", 123)));
    CHECK(!rename("alias", "alias/parked"));
    missing("alias/live");
    CHECK(!close(current("dir/live", 123)));
    // xnu-10002.81.5 vfs_lookup.c lookup_handle_symlink: 32 traversals.
    char target[32] = "dir", name[32];
    for (int i = 1; i <= 33; ++i) {
        snprintf(name, sizeof name, "s%d", i);
        CHECK(!symlink(target, name));
        snprintf(target, sizeof target, "s%d", i);
    }
    CHECK(!close(current("s32/live", 123)));
    CHECK(open("s32/live", O_RDONLY | O_NOFOLLOW_ANY) < 0 && errno == ELOOP);
    CHECK(open("s33/live", O_RDONLY) < 0 && errno == ELOOP);
    puts("64 rounds verified: rename, replace, directory move, unlink, retained descriptors");
    return 0;
}
