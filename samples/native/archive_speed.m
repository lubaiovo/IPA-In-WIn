// What it costs to keep a dictionary in a file with NSKeyedArchiver, which Apps do for each value that they set, and
// the calls behind it one by one. Prints microseconds for one of each.
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e3; }

static void measure(const char *name, int rounds, void (^work)(int)) {
    for (int i = 0; i < 20; ++i) work(i);
    double best = 1e9;
    for (int part = 0; part < 5; ++part) {
        const double at = now();
        for (int i = 0; i < rounds; ++i) work(i);
        best = MIN(best, (now() - at) / rounds);
    }
    printf("%s: %.2f us\n", name, best);
}

int main(void) {
    @autoreleasepool {
        NSString *folder = [NSTemporaryDirectory() stringByAppendingPathComponent:@"archive"];
        [NSFileManager.defaultManager createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *file = [folder stringByAppendingPathComponent:@"values"];
        const char *path = file.fileSystemRepresentation;
        NSMutableDictionary *values = [NSMutableDictionary dictionary];
        for (int i = 0; i < 60; ++i) {
            values[[NSString stringWithFormat:@"key.number.%d", i]] = @(i * 1.5);
            values[[NSString stringWithFormat:@"key.text.%d", i]] = [NSString stringWithFormat:@"a value with some text in it %d", i];
        }
        const id block = values;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        measure("archive to a file", 30, ^(int i) { @autoreleasepool {
            if (![NSKeyedArchiver archiveRootObject:block toFile:file]) exit(printf("archive failed\n"));
        } });
#pragma clang diagnostic pop
        measure("archive to memory", 30, ^(int i) { @autoreleasepool {
            [NSKeyedArchiver archivedDataWithRootObject:block requiringSecureCoding:NO error:nil];
        } });
        NSData *data = [NSKeyedArchiver archivedDataWithRootObject:block requiringSecureCoding:NO error:nil];
        printf("%zu bytes\n", (size_t)data.length);
        measure("write data atomically", 30, ^(int i) { @autoreleasepool { [data writeToFile:file atomically:YES]; } });
        measure("write data", 30, ^(int i) { @autoreleasepool { [data writeToFile:file atomically:NO]; } });

        char other[1024], *made = other;
        snprintf(other, sizeof other, "%s.new", path);
        measure("create and close", 100, ^(int i) {
            const int fd = open(made, O_CREAT | O_EXCL | O_RDWR, 0600);
            if (fd < 0) exit(printf("create failed\n"));
            close(fd);
            unlink(made);
        });
        measure("create, 8 KB, rename", 100, ^(int i) {
            const int fd = open(made, O_CREAT | O_EXCL | O_RDWR, 0600);
            write(fd, data.bytes, MIN(data.length, 8192));
            close(fd);
            rename(made, path);
        });
        measure("open and close", 200, ^(int i) { close(open(path, O_RDONLY)); });
        const int fd = open(path, O_RDWR);
        measure("write 4 KB", 200, ^(int i) { pwrite(fd, data.bytes, 4096, 0); });
        measure("write 100 bytes", 200, ^(int i) { pwrite(fd, data.bytes, 100, 0); });
        measure("fstat", 500, ^(int i) { struct stat s; fstat(fd, &s); });
        measure("stat", 200, ^(int i) { struct stat s; stat(path, &s); });
        measure("fsync", 50, ^(int i) { fsync(fd); });
        measure("fgetxattr, none", 200, ^(int i) { char b[16]; fgetxattr(fd, "com.apple.none", b, sizeof b, 0, 0); });
        measure("getattrlist class", 200, ^(int i) { fcntl(fd, F_GETPROTECTIONCLASS); });
        close(fd);
        measure("map and unmap 1 MB, 16 KB used", 200, ^(int i) {
            vm_address_t at = 0;
            vm_allocate(mach_task_self(), &at, 1 << 20, VM_FLAGS_ANYWHERE);
            *(volatile char *)at = 1;
            vm_deallocate(mach_task_self(), at, 1 << 20);
        });
        char *area = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        measure("MADV_FREE_REUSABLE 16 KB and back", 200, ^(int i) {
            area[0] = 1;
            madvise(area, 16384, MADV_FREE_REUSABLE);
            madvise(area, 16384, MADV_FREE_REUSE);
        });
        measure("malloc 40 KB and free", 1000, ^(int i) { free(memset(malloc(40000), 1, 40000)); });
        puts("archive speed OK");
    }
    return 0;
}
