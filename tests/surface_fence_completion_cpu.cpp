#include "surface_fence_completion.h"
#include <array>
#include <cstdio>
#include <stdexcept>
#include <string>

namespace {
using ipa::surface_fence::Status;
using ipa::surface_fence::wait_once;
using T=std::uint64_t;
constexpr T removed=(std::numeric_limits<T>::max)();
void require(bool yes,const char* what) { if(!yes) throw std::runtime_error(what); }
struct Fake {
    T requested, initial, after;
    bool notify;
    bool fail_arm=false;
    unsigned reads=0;
    std::string events;
    unsigned records=0;
    Status go() {
        const auto result=wait_once(requested,
            [&] {
                events+='R';
                require(reads<2,"unexpected extra fence read");
                return reads++==0?initial:after;
            },
            [&](T frame){
                events+='A';
                require(frame==requested,"armed wrong frame");
                if (fail_arm) throw std::runtime_error("fixture arm error");
            },
            [&] {events+='W'; return notify;});
        if (result==Status::Ready) { events+='C'; ++records; } // only modeled following work
        return result;
    }
};
struct Expected {
    Status status;
    const char* trace;
};
Expected reference(T frame,T initial,T after,bool notified) {
    // Independent decision table. For removal, UINT64_MAX isn't an ordinary timestamp.
    const bool started=initial!=removed && initial<frame;
    if (!started) {
        if (initial==removed) return {Status::Removed,"R"};
        return {Status::Ready,"RC"};
    }
    if (!notified) return {Status::WaitFailed,"RAW"};
    if (after==removed) return {Status::Removed,"RAWR"};
    if (after<frame) return {Status::Incomplete,"RAWR"};
    return {Status::Ready,"RAWRC"};
}
std::array<unsigned,4> grid() {
    std::array<unsigned,4> counts{};
    constexpr T values[]{0,1,2,21,22,23,removed-1,removed};
    for (T frame : {T(0),T(1),T(22),removed-1,removed})
        for (auto initial: values) for(auto after: values) for (bool notified : {false,true}) {
            Fake sim{frame,initial,after,notified};
            const auto expected=reference(frame,initial,after,notified);
            const auto got=sim.go();
            require(got==expected.status && sim.events==expected.trace &&
                    sim.records==(got==Status::Ready ? 1u : 0u),"completion or following work disagrees with oracle");
            ++counts[unsigned(got)];
        }
    require(counts[0]+counts[1]+counts[2]+counts[3]==640 &&
            counts[0] && counts[1] && counts[2] && counts[3],"coverage");
    return counts;
}
void repeat() {
    Fake early{130,117,124,true};
    require(early.go()==Status::Incomplete && early.events=="RAWR" && early.records==0,"early notification not ready");
    Fake timeout{130,117,removed,false};
    require(timeout.go()==Status::WaitFailed && timeout.events=="RAW" && timeout.reads==1,"original timeout remains terminal");
    Fake retry{130,130,0,false};
    require(retry.go()==Status::Ready && retry.events=="RC","new independent call can complete once");
    Fake lost{130,117,removed,true};
    require(lost.go()==Status::Removed && lost.events=="RAWR" && lost.records==0,"postwait removal cannot authorize follow-on work");
    Fake arm{130,117,130,true,true};
    bool error=false;
    try { (void)arm.go(); }
    catch (const std::runtime_error& e) { error=(std::string(e.what())=="fixture arm error"); }
    require(error && arm.events=="RA" && arm.records==0,"arm exception unchanged before one wait");
}
} // namespace

int main() {
    try {
        const auto [ready,lost,wait_failed,incomplete]=grid();
        repeat();
        std::printf("surface-fence-cpu: cases=640 ready=%u removed=%u wait_failed=%u incomplete=%u anchors=5\n",
                    ready,lost,wait_failed,incomplete);
        std::puts("surface-fence-cpu: modeled callbacks only; no real event, clock, fence, window or device");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"surface-fence-cpu: %s\n",e.what()); return 1;
    }
}
