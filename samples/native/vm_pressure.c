// XNU 10002.81.5 kern_memorystatus_notify.c: this is a privileged
// dispatch pressure level, distinct from the free-page percentage.
#include "bsd_probe.h"
#include <sys/sysctl.h>

int main(int argc, char **argv) {
    const char *key = "kern.memorystatus_vm_pressure_level";
    int mib[3];
    size_t count = 3;
    CHECK(sysctlnametomib(key, mib, &count) == 0 && count == 2);
    uint32_t level = UINT32_MAX;
    size_t n = sizeof level;
    CHECK(sysctl(mib, 2, NULL, NULL, &level, n) == -1 && errno == EPERM);
    mib[2] = 1;
    CHECK(sysctl(mib, 3, &level, &n, NULL, 0) == -1 && errno == EISDIR);
    if (argc == 1) {
        CHECK(sysctlbyname(key, NULL, &n, NULL, 0) == -1 && errno == EPERM);
        CHECK(sysctl(mib, 2, &level, &n, NULL, 0) == -1 && errno == EPERM && level == UINT32_MAX);
        puts("VM pressure denied");
    } else {
        n = 0;
        CHECK(!sysctlbyname(key, NULL, &n, NULL, 0) && n == 4);
        n = 3;
        CHECK(sysctl(mib, 2, &level, &n, NULL, 0) == -1 && errno == ENOMEM && n == 0 && level == UINT32_MAX);
        n = sizeof level;
        CHECK(!sysctl(mib, 2, &level, &n, NULL, 0) && n == 4 && level == 1);
        puts("VM pressure normal");
    }
    return 0;
}
