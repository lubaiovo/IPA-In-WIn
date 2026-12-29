#include "bsd_probe.h"
#include <sys/sysctl.h>
#include <unistd.h>

int main(void) {
    uint32_t data[2] = {0, 777};
    size_t size = sizeof data;
    CHECK(!sysctlbyname("vm.pagesize", data, &size, NULL, 0));
    CHECK(size == 4 && data[0] == (uint32_t)getpagesize() && data[1] == 777);
    CHECK(sysctlbyname("vm.pagesize", NULL, NULL, data, 4) == -1 && errno == EPERM);
    puts("vm page size verified");
    return 0;
}
