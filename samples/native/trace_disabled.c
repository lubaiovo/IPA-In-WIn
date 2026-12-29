#include "bsd_probe.h"
int main(void) {
    // A disabled trace must not inspect invalid ids or dereference the string.
    CHECK(probe_call(178, UINT32_MAX, 1, 1, 0, 0, 0, 0) == 0);
    CHECK(probe_call(179, UINT32_MAX, UINT64_MAX, 0, 0, 0, 0, 0) == 0);
    CHECK(probe_call(180, UINT32_MAX, 0, 0, 0, 0, 0, 0) == 0);
    puts("disabled trace verified");
    return 0;
}
