#include "frame_summary.h"
#include <exception>
#include <cstdio>
#include <latch>
#include <thread>

namespace {
enum class Order { Left, Right, Race };

template<class Left, class Right>
void producers(Order order, Left left, Right right) {
    std::latch ready(2), go(1), first_done(1);
    std::exception_ptr error[2];
    bool cancelled = false;
    const auto call = [&](unsigned who, bool follower, bool leader, auto& fn) {
        ready.count_down();
        go.wait();
        if (cancelled) return; // latch publication orders the startup-abort flag
        if (follower) first_done.wait();
        try { fn(); }
        catch (...) { error[who] = std::current_exception(); }
        if (leader) first_done.count_down();
    };
    std::thread a,b;
    try {
        a = std::thread([&] { call(0,order==Order::Right,order==Order::Left,left); });
        b = std::thread([&] { call(1,order==Order::Left,order==Order::Right,right); });
    } catch (...) {
        cancelled = true;
        go.count_down();
        if (a.joinable()) a.join();
        if (b.joinable()) b.join();
        throw;
    }
    ready.wait();
    go.count_down();
    a.join();
    b.join();
    for (const auto& e : error) if (e) std::rethrow_exception(e);
}

void deferred_and_close() {
    std::puts("[case deferred-and-close]");
    ipa::FrameSummary stats;
    stats.record(stdout,false,101,1,100);
    producers(Order::Left,[&] { stats.record(stdout,true,130,4,100); },[&] {
        stats.record(stdout,false,110,2,100);
        stats.record(stdout,false,90,3,100);
        stats.record(stdout,false,150,6,100);
    });
    producers(Order::Race,[&] { stats.finish(stdout); },[&] { stats.finish(stdout); });
    stats.record(stdout,true,160,8,100);
    stats.record(stdout,true,5,4,100);
    stats.finish(stdout);
}

void equal_time(Order order,const char* title) {
    std::puts(title);
    ipa::FrameSummary stats;
    stats.record(stdout,false,10,2,0);
    producers(order,[&] { stats.record(stdout,false,20,7,0); },[&] { stats.record(stdout,true,20,11,0); });
    stats.record(stdout,true,25,13,0);
    stats.finish(stdout);
}

void record_or_finish(Order order,const char* title) {
    std::puts(title);
    ipa::FrameSummary stats;
    stats.record(stdout,false,100,1,0);
    stats.record(stdout,false,200,2,0);
    producers(order,[&] { stats.record(stdout,true,5000100,9,0); },[&] { stats.finish(stdout); });
    stats.record(stdout,false,5000200,4,0);
    stats.record(stdout,true,3,-1,0);
    stats.finish(stdout);
}
} // namespace

int main() try {
    deferred_and_close();
    equal_time(Order::Left,"[case tie-ordered-ui]");
    equal_time(Order::Right,"[case tie-ordered-metal]");
    record_or_finish(Order::Left,"[case threshold-ordered-record]");
    record_or_finish(Order::Right,"[case threshold-ordered-finish]");
    for (unsigned i=0;i<64;++i) {
        equal_time(Order::Race,"[case tie-race]");
        record_or_finish(Order::Race,"[case threshold-race]");
    }
} catch (const std::exception& e) {
    std::fprintf(stderr,"synthetic frame-summary worker failed: %s\n",e.what()); return 1;
}
