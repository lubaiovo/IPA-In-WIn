#include "bsd_probe.h"
#include <sys/sysctl.h>

int main(void) {
    int mib[CTL_MAXNAME];
    size_t n = CTL_MAXNAME;
    CHECK(!sysctlnametomib("kern.wakereason", mib, &n) && n == 2);
    uint64_t value = 123;
    size_t sz = sizeof value;
    CHECK(sysctl(mib, 2, &value, &sz, NULL, 0) == -1 && errno == ENOENT && value == 123);
    CHECK(sysctl(mib, 2, NULL, NULL, &value, 8) == -1 && errno == EPERM);
    sz = 7;
    CHECK(sysctlbyname("machdep.wake_abstime", &value, &sz, NULL, 0) == -1 && errno == ENOMEM && sz == 0);
    sz = 8;
    CHECK(!sysctlbyname("machdep.wake_abstime", &value, &sz, NULL, 0) && sz == 8 && !value);
    puts("pre-wake queries verified");
    return 0;
}
