// The boot task init_featureflags leaves com.apple.featureflags.shm (21D61
// libsystem_featureflags _os_feature_enabled_impl 0x1cf579ca8): of root, 0644,
// "FEATFLAG", the number of hashes at +0x10 and from +0x20 on the hashes of the
// features that are on, in order. The answers are those of the property lists.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)

int main(void) {
    @autoreleasepool {
        const int fd = shm_open("com.apple.featureflags.shm", O_RDONLY, 0);
        CHECK(fd >= 0);
        struct stat s;
        CHECK(!fstat(fd, &s) && s.st_size >= 0x20 && s.st_uid == 0 && (s.st_mode & 0777) == 0644);
        const uint64_t *table = mmap(0, (size_t)s.st_size, PROT_READ, MAP_SHARED, fd, 0);
        CHECK(table != MAP_FAILED && !memcmp(table, "FEATFLAG", 8));
        const uint64_t count = table[2];
        CHECK(count > 1000 && 0x20 + count * 8 <= (uint64_t)s.st_size);
        for (uint64_t i = 1; i < count; ++i) CHECK(table[3 + i] < table[4 + i]);
        CHECK(shm_open("com.apple.featureflags.shm", O_RDWR, 0) < 0 && errno == EACCES);
        bool (*enabled)(const char *, const char *) = dlsym(RTLD_DEFAULT, "_os_feature_enabled_impl");
        CHECK(enabled && enabled("CoreFoundation", "CFPreferencesSystemSession") && !enabled("CoreFoundation", "NoSuchFeature"));
        CHECK(!enabled("Sharing", "remote_share_sheet")); // off in /Library/Preferences/FeatureFlags
        printf("PASS feature flags table, %llu features\n", count);
    }
    return 0;
}
