// Inputs are fixed synthetic telemetry. No measured clock, display, or process launch.
#include "frame_summary.h"

#include <cstdio>
#include <limits>

namespace {
void origin_boundary(bool mixed) {
    std::puts(mixed ? "[fixture] mixed-origin" : "[fixture] clean-origin");
    ipa::FrameSummary s;
    constexpr int64_t launch = 1'000;
    if (mixed) {
        s.record(stdout, true, launch - 1, 41, launch);
        s.record(stdout, false, launch, -1, launch);
    }
    s.record(stdout, false, launch, 0, launch);
    s.record(stdout, true, launch, 4, launch);
    if (mixed) {
        s.record(stdout, false, launch - 5, 5, launch);
        s.record(stdout, true, launch + 10, -2, launch);
    }
    s.record(stdout, false, launch + 7, 7, launch);
    s.record(stdout, true, launch + 15, 12, launch);
    if (mixed) s.record(stdout, false, launch + 14, 99, launch);
    s.finish(stdout);
    s.finish(stdout);
    s.record(stdout, false, launch - 1, -1, launch);
}

void clock_extent() {
    std::puts("[fixture] full-clock-range");
    const int64_t hi = (std::numeric_limits<int64_t>::max)();
    const int64_t lo = (std::numeric_limits<int64_t>::min)();
    ipa::FrameSummary s;
    s.record(stdout, false, 0, 0, 0);
    s.record(stdout, true, hi, hi, 0);
    s.record(stdout, false, hi - 1, 1, hi);
    s.record(stdout, false, hi, lo, 0);
    s.record(stdout, false, hi, 1, hi);
    s.finish(stdout);
}
} // namespace

int main() {
    origin_boundary(false);
    origin_boundary(true);
    clock_extent();
    return std::fflush(stdout) != 0;
}
