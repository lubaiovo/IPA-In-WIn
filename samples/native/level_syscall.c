#include "bsd_probe.h"
#include <sys/sysctl.h>

int main(void) {
    uint32_t out[2] = {101, 12345}, sys = 101;
    size_t n = sizeof sys;
    CHECK(probe_call(453, 0, 0, 0, 0, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(453, (uintptr_t)out, 0, 0, 0, 0, 0, 0) == 0);
    CHECK(out[0] <= 100 && out[1] == 12345);
    CHECK(!sysctlbyname("kern.memorystatus_level", &sys, &n, NULL, 0) && n == 4 && sys <= 100);
    puts("memory level verified");
    return 0;
}
