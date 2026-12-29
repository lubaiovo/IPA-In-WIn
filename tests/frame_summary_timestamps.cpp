// CPU-only synthetic QPC delivery. The companion verifier checks stdout
// exactly, so this program needs no clock/device, windows, temp file, or input.
#include "frame_summary.h"
#include <cstdio>
#include <cstdint>

namespace {
void zero_and_thresholds() {
    std::puts("[fixture] zero");
    ipa::FrameSummary s;
    s.record(stdout,false,0,4,0);
    s.record(stdout,true,0,7,0);
    s.record(stdout,false,50'000,11,0);
    s.record(stdout,true,150'000,17,0);
    s.record(stdout,false,150'010,23,0);
    s.record(stdout,true,250'011,29,0);
    s.record(stdout,false,300'012,31,0);
    s.finish(stdout);
}
void stale_pair(bool mix) {
    std::puts(mix?"[fixture] stale":"[fixture] clean");
    ipa::FrameSummary s;
    s.record(stdout,false,1'000,11,100);
    if (mix) {
        s.record(stdout,true,900,99,100); // Cannot claim first Metal or move anchor.
        s.record(stdout,true,-1,77,100);
        s.record(stdout,false,1'200,19,-1);
    }
    s.record(stdout,true,1'100,13,100);
    if (mix) s.record(stdout,false,1'050,29,100);
    s.record(stdout,false,1'120,17,100);
    s.record(stdout,false,1'120,33,100); // An equal microsecond is valid.
    s.finish(stdout);
    s.finish(stdout);
    s.record(stdout,true,2'000'000,55,100);
}
void time_boundary() {
    std::puts("[fixture] exact-five-seconds");
    ipa::FrameSummary s;
    s.record(stdout,false,100,2,100);
    s.record(stdout,true,5'000'099,3,100);
    s.record(stdout,false,5'000'100,7,100);
    s.record(stdout,true,5'000'101,4,100);
    s.finish(stdout);
}
void capacity_with_two_sources() {
    std::puts("[fixture] capacity-two-sources");
    ipa::FrameSummary s;
    s.record(stdout,false,10,1,10);
    s.record(stdout,true,11,2,10);
    std::int64_t stamp=11;
    for (int i=1;i<=1024;++i) {
        stamp+=i;
        s.record(stdout,false,stamp,100+i,10);
    }
    s.record(stdout,true,stamp+17,201,10);
    s.finish(stdout);
}
void no_accepted() {
    std::puts("[fixture] no-accepted");
    ipa::FrameSummary s;
    s.record(stdout,true,-3,8,0);
    s.finish(stdout);
    s.finish(stdout);
    s.record(stdout,false,17,9,0);
}
} // namespace

int main() {
    zero_and_thresholds();
    stale_pair(false);
    stale_pair(true);
    time_boundary();
    capacity_with_two_sources();
    no_accepted();
    return std::fflush(stdout)!=0;
}
