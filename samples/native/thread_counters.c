#include "bsd_probe.h"
int main(void) {
    uint64_t counts[5] = {101, 102, 103, 104, 105};
    for (int i = 0; i < 6; ++i) {
        CHECK(probe_call(186, i, (uintptr_t)counts, sizeof counts, 0, 0, 0, 0) == -ENOTSUP);
        CHECK(counts[0] == 101 && counts[4] == 105);
    }
    CHECK(probe_call(186, UINT32_MAX, 1, 8, 0, 0, 0, 0) == -ENOTSUP);
    puts("unavailable thread counters verified");
    return 0;
}
