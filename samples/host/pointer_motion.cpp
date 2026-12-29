#include "pointer_motion_queue.h"
#include "pointer_viewport.h"
#include "pointer_fractional_dpi.h"
#include "pointer_wake_order.h"
#include "drag_motion.h"
#include "wheel_scroll.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace {
using ipa::PointerBacklog;
bool same_sample(const IPAPointerEvent& a, const IPAPointerEvent& b) {
    return a.x==b.x && a.y==b.y && a.timestamp==b.timestamp && a.phase==b.phase && a.reserved==b.reserved;
}
IPAPointerEvent event(uint32_t phase, uint64_t tick, double x, double y, uint32_t reserved=0) {
    return {x,y,tick,phase,reserved};
}
bool short_bursts() {
    for (auto policy : {PointerBacklog::PreserveTail, PointerBacklog::CompactOldMotion}) {
        std::deque<IPAPointerEvent> pending;
        std::vector<IPAPointerEvent> expected;
        for (unsigned g = 0; g < 3; ++g) {
            expected.push_back(event(IPAPointerDown,g*100,0,0));
            for (unsigned i=1; i<41; ++i) expected.push_back(event(IPAPointerMove,g*100+i,i%2 ? .9 : .1,i%7/8.));
            expected.push_back(event(g==1 ? IPAPointerCancel : IPAPointerUp,g*100+41,0,0));
        }
        for (const auto& next : expected) ipa::enqueue_pointer_sample(pending,next,policy);
        if (!std::equal(pending.begin(),pending.end(),expected.begin(),expected.end(),same_sample)) return false;
    }
    return true;
}

bool mixed_boundaries() {
    std::deque<IPAPointerEvent> pending;
    std::vector<IPAPointerEvent> expected;
    for (unsigned g = 0; g < 6; ++g) {
        const auto a=event(IPAPointerDown,g*5000,0,0,g);
        const auto b=event(g%2 ? IPAPointerUp : IPAPointerCancel,g*5000+1000,.5,.5,g);
        expected.push_back(a);
        ipa::enqueue_pointer_sample(pending,a,PointerBacklog::CompactOldMotion);
        for (unsigned i = 1; i < 1000; ++i) {
            const auto next=event(IPAPointerMove,g*5000+i,i%100/100.,i%200/200.,g);
            ipa::enqueue_pointer_sample(pending,next,PointerBacklog::CompactOldMotion);
        }
        if (!same_sample(pending.back(),event(IPAPointerMove,g*5000+999,.99,.995,g))) return false;
        expected.push_back(b);
        ipa::enqueue_pointer_sample(pending,b,PointerBacklog::CompactOldMotion);
    }
    std::vector<IPAPointerEvent> observed;
    for (const auto& e : pending) if (e.phase != IPAPointerMove) observed.push_back(e);
    return std::equal(observed.begin(),observed.end(),expected.begin(),expected.end(),same_sample);
}

bool long_move() {
    std::deque<IPAPointerEvent> original, compact;
    const auto begin=event(IPAPointerDown,0,0,0);
    ipa::enqueue_pointer_sample(original,begin);
    ipa::enqueue_pointer_sample(compact,begin,PointerBacklog::CompactOldMotion);
    std::vector<size_t> original_depth, compact_depth;
    for (unsigned i=1; i<=4096; ++i) {
        const double x=i==300 ? .99 : i==600 ? .01 : .5;
        const double y=i==390 ? .97 : i==630 ? .03 : .5;
        const auto next=event(IPAPointerMove,i,x,y);
        ipa::enqueue_pointer_sample(original,next);
        ipa::enqueue_pointer_sample(compact,next,PointerBacklog::CompactOldMotion);
        if (compact.size()>256 || !same_sample(compact.front(),begin) || !same_sample(compact.back(),next))
            return false;
        if (i >= 256) {
            original_depth.push_back(original.size());
            compact_depth.push_back(compact.size());
        }
    }
    for (auto tick : {1u,300u,390u,600u,630u,4096u}) {
        if (std::none_of(compact.begin(),compact.end(),[&](const auto& e) {return e.timestamp==tick;}))
            return false;
    }
    if (!std::is_sorted(compact.begin(),compact.end(),[](const auto& a,const auto& b){return a.timestamp<b.timestamp;}))
        return false;
    std::sort(original_depth.begin(),original_depth.end());
    std::sort(compact_depth.begin(),compact_depth.end());
    const auto m = original_depth.size()/2;
    std::printf("4,096 incoming moves: median pending packets legacy=%zu compact=%zu; final=%zu/%zu\n",
                original_depth[m],compact_depth[m],original.size(),compact.size());
    const size_t recent = 64;
    for (size_t i = 0; i < recent; ++i)
        if (compact[compact.size()-recent+i].timestamp != 4096-recent+i+1) return false;
    return compact_depth[m]<original_depth[m];
}
bool viewport_transitions() {
    using ipa::MouseContact;
    using ipa::PointerContact;
    constexpr ipa::PointerViewport view{-90,-40,110,160};
    constexpr ipa::PointerViewport empty{};
    unsigned scenarios=0;
    {
        PointerContact p;
        if (p.apply(MouseContact::Down,view,110,60) || p.apply(MouseContact::Down,view,0,160) ||
            p.apply(MouseContact::Down,view,-91,61) || p.apply(MouseContact::Down,empty,0,0)) return false;
        if (p.apply(MouseContact::Down,view,-90,-40)!=IPAPointerDown || p.x!=0 || p.y!=0) return false;
        if (p.apply(MouseContact::Down,view,0,0) || p.x!=0 || p.y!=0) return false;
        ++scenarios;
    }
    {
        PointerContact p;
        if (p.apply(MouseContact::Down,view,10,60)!=IPAPointerDown || p.x!=.5 || p.y!=.5) return false;
        if (p.apply(MouseContact::Move,view,-190,260)!=IPAPointerMove || p.x!=-.5 || p.y!=1.5) return false;
        if (p.apply(MouseContact::Up,view,-190,260)!=IPAPointerUp || p.dragging || p.cancel() || p.x!=-.5 || p.y!=1.5) return false;
        ++scenarios;
    }
    {
        PointerContact p;
        if (p.apply(MouseContact::Down,view,10,60)!=IPAPointerDown || p.apply(MouseContact::Move,empty,0,0)) return false;
        if (p.apply(MouseContact::Up,empty,0,0)!=IPAPointerCancel || p.dragging || p.cancel() || p.x!=.5 || p.y!=.5) return false;
        if (p.apply(MouseContact::Down,view,-90,-40)!=IPAPointerDown || p.x!=0 || p.y!=0) return false;
        ++scenarios;
    }
    {
        PointerContact p;
        if (p.apply(MouseContact::Down,view,10,60)!=IPAPointerDown || p.cancel()!=IPAPointerCancel ||
            p.dragging || p.cancel() || p.apply(MouseContact::Up,view,10,60) || p.x!=.5 || p.y!=.5) return false;
        ++scenarios;
    }
    {
        constexpr int low=std::numeric_limits<int>::min(), high=std::numeric_limits<int>::max();
        constexpr ipa::PointerViewport wide{low,low,high,high};
        PointerContact p;
        if (p.apply(MouseContact::Down,wide,0,0)!=IPAPointerDown ||
            !std::isfinite(p.x) || p.x<.5 || p.x>.500001) return false;
        if (p.apply(MouseContact::Up,wide,high,low)!=IPAPointerUp || p.x!=1 || p.y!=0) return false;
        ++scenarios;
    }
    std::printf("Pointer viewport: %u scenarios, release on invalid viewport and single cancellation verified\n",scenarios);
    return scenarios==5;
}
bool layout_invalidation() {
    using ipa::MouseContact;
    using ipa::PointerContact;
    using ipa::PointerViewport;
    constexpr PointerViewport parent{0,38,400,838}, child{0,0,400,800};
    if (!ipa::usable_picture_client(true,400,838,38) ||
        ipa::usable_picture_client(false,400,838,38) ||
        ipa::usable_picture_client(true,0,838,38) ||
        ipa::usable_picture_client(true,400,38,38)) return false;

    unsigned reads=0;
    const auto last_child=[&] { ++reads; return child; };
    PointerContact p, from_child;
    if (p.apply(MouseContact::Down,ipa::pointer_input_view(parent,false,last_child),200,438)!=IPAPointerDown ||
        reads || p.x!=.5 || p.y!=.5 ||
        from_child.apply(MouseContact::Down,ipa::pointer_input_view(parent,true,last_child),200,400)!=IPAPointerDown ||
        reads!=1 || from_child.x!=.5 || from_child.y!=.5) return false;

    const auto invalid=ipa::pointer_input_view({},true,last_child);
    if (invalid.valid() || reads!=1) return false;
    ipa::PointerLayoutLoss loss;
    if (!loss.defer(from_child) || loss.defer(from_child) || !loss.pending) return false;
    unsigned sends=0, phase=0, releases=0;
    bool ended_before_emit=false, ended_before_release=false;
    const auto emit=[&](unsigned sent) {
        ++sends; phase=sent;
        ended_before_emit=!from_child.dragging && !loss.pending;
    };
    const auto release=[&] {
        ++releases;
        // Simulate the notification ReleaseCapture can send synchronously.
        ended_before_release=from_child.cancel()==0 && !loss.defer(from_child);
    };
    // The picture may have fitted again before the cancellation runs.
    const auto restored=ipa::pointer_input_view(parent,true,last_child);
    if (!restored.valid() || reads!=2 || !loss.pending) return false;
    loss.finish(from_child,emit,release);
    loss.finish(from_child,emit,release);
    if (sends!=1 || phase!=IPAPointerCancel || releases!=1 || !ended_before_emit ||
        !ended_before_release || loss.pending || from_child.x!=.5 || from_child.y!=.5 ||
        from_child.apply(MouseContact::Up,restored,1,1) ||
        from_child.apply(MouseContact::Move,restored,1,1) ||
        from_child.apply(MouseContact::Down,invalid,200,400) ||
        from_child.apply(MouseContact::Down,restored,200,400)!=IPAPointerDown) return false;
    // The late private message is ignored, leaving the new contact intact.
    if (loss.pending) loss.finish(from_child,emit,release);
    if (from_child.apply(MouseContact::Up,restored,200,400)!=IPAPointerUp || sends!=1) return false;
    std::puts("Pointer layout: 5 scenarios; stale child blocked, cancel once before release, restored contact intact");
    return true;
}
bool capture_before_contact() {
    using ipa::MouseContact;
    using ipa::PointerContact;
    constexpr ipa::PointerViewport view{20,40,220,440};
    unsigned checked=0;
    {
        PointerContact p;
        unsigned calls=0;
        const auto denied=[&]() noexcept { ++calls; return false; };
        if (p.apply(MouseContact::Down,view,120,240,denied) || !calls || p.dragging || p.x!=0 || p.y!=0 ||
            p.apply(MouseContact::Up,view,120,240,denied) || p.cancel() || calls!=1) return false;
        if (p.apply(MouseContact::Down,view,120,240)!=IPAPointerDown || p.x!=.5 || p.y!=.5 || !p.dragging) return false;
        ++checked;
    }
    {
        PointerContact p;
        unsigned calls=0;
        const auto accepted=[&]() noexcept { ++calls; return true; };
        if (p.apply(MouseContact::Down,{},120,240,accepted) ||
            p.apply(MouseContact::Down,view,220,240,accepted) || calls) return false;
        if (p.apply(MouseContact::Down,view,20,40,accepted)!=IPAPointerDown || calls!=1 ||
            p.apply(MouseContact::Down,view,120,240,accepted) || calls!=1) return false;
        if (p.apply(MouseContact::Move,view,120,240,accepted)!=IPAPointerMove ||
            p.apply(MouseContact::Up,view,120,240,accepted)!=IPAPointerUp || calls!=1 || p.cancel()) return false;
        ++checked;
    }
    {
        PointerContact p;
        bool notified=false;
        auto reentrant=[&]() noexcept {
            notified=true;
            // A synchronous capture-changed notification sees no contact yet.
            return !p.dragging && p.cancel()==0;
        };
        if (p.apply(MouseContact::Down,view,20,40,reentrant)!=IPAPointerDown || !p.dragging ||
            !notified || p.cancel()!=IPAPointerCancel || p.cancel()) return false;
        ++checked;
    }
    std::printf("Pointer capture: %u scenarios, denied and synchronous capture checked\n",checked);
    return checked==3;
}
bool terminal_compaction() {
    for (const uint32_t ending:{IPAPointerUp,IPAPointerCancel}) {
        std::deque<IPAPointerEvent> old,checked;
        const auto begin=event(IPAPointerDown,0,0,0,5);
        ipa::enqueue_pointer_sample(old,begin);
        ipa::enqueue_pointer_sample(checked,begin);
        for (unsigned i=1;i<=205;++i) {
            const auto next=event(IPAPointerMove,i,i==30 ? -.25 : i==60 ? 1.25 : .5,
                i==49 ? -.3 : i==71 ? 1.5 : .5,5);
            ipa::enqueue_pointer_sample(old,next,PointerBacklog::CompactOldMotion);
            ipa::enqueue_pointer_sample(checked,next,PointerBacklog::CompactBeforeEnd);
        }
        if (!std::equal(old.begin(),old.end(),checked.begin(),checked.end(),same_sample)) return false;
        auto other=checked;
        const auto finish=event(ending,206,.6,.8,5);
        ipa::enqueue_pointer_sample(checked,finish,PointerBacklog::CompactBeforeEnd);
        ipa::enqueue_pointer_sample(old,finish,PointerBacklog::CompactOldMotion);
        ipa::enqueue_pointer_sample(other,event(ending,206,.6,.8,6),PointerBacklog::CompactBeforeEnd);
        if (other.size()!=old.size() || !std::equal(other.begin(),other.end()-1,old.begin(),old.end()-1,same_sample))
            return false;
        if (!same_sample(checked.front(),begin) || !same_sample(checked.back(),finish) ||
            checked.size()>=old.size() || checked.size()>80) return false;
        for (auto tick:{1u,30u,49u,60u,71u,205u})
            if (std::none_of(checked.begin(),checked.end(),[&](const auto& v){return v.timestamp==tick;})) return false;
        if (!std::equal(checked.end()-65,checked.end()-1,old.end()-65,old.end()-1,same_sample))
            return false;
        for (auto it=checked.begin()+1;it!=checked.end()-1;++it)
            if (it->phase!=IPAPointerMove || it->reserved!=5) return false;
    }
    std::puts("Pointer terminal compression: both end types, contact identity, extrema and recent 64 preserved");
    return true;
}


bool deferred_cancel_backlog() {
    using ipa::MouseContact;
    constexpr ipa::PointerViewport view{0,0,256,256};
    constexpr std::array policies{PointerBacklog::PreserveTail,PointerBacklog::CompactOldMotion,
                                  PointerBacklog::CompactBeforeEnd};
    constexpr unsigned terminal_tick=129;
    constexpr std::array<unsigned,5> anchors{1,16,31,46,64};
    std::array<std::array<unsigned,3>,2> cancel_position{};
    for (size_t pi=0;pi<policies.size();++pi) {
        for (const bool consume_one:{false,true}) {
            ipa::PointerContact contact;
            ipa::PointerLayoutLoss loss;
            std::deque<IPAPointerEvent> queue;
            std::array<IPAPointerEvent,128> original{};
            const auto send=[&](unsigned phase,unsigned tick) {
                ipa::enqueue_pointer_sample(queue,event(phase,tick,contact.x,contact.y),policies[pi]);
            };
            if (contact.apply(MouseContact::Down,view,64,128)!=IPAPointerDown) return false;
            send(IPAPointerDown,0);
            if (queue.size()!=1 || !same_sample(queue.front(),event(IPAPointerDown,0,.25,.5))) return false;
            queue.pop_front(); // The guest already accepted the first Down.
            for (unsigned tick=1;tick<=original.size();++tick) {
                const int x=tick==original.size() ? 192 : 32+int(tick);
                const int y=tick==original.size() ? 64 : 128;
                if (contact.apply(MouseContact::Move,view,x,y)!=IPAPointerMove) return false;
                original[tick-1]=event(IPAPointerMove,tick,contact.x,contact.y);
                send(IPAPointerMove,tick);
            }
            if (queue.size()!=original.size() || !loss.defer(contact) || loss.defer(contact) ||
                contact.apply(MouseContact::Move,{},0,0) || !loss.pending || contact.x!=.75 || contact.y!=.25)
                return false;
            if (consume_one) {
                if (!same_sample(queue.front(),original.front())) return false;
                queue.pop_front();
            }

            unsigned sends=0,releases=0;
            bool cancelled_before_emit=false;
            const auto emit=[&](unsigned phase) {
                ++sends;
                cancelled_before_emit=phase==IPAPointerCancel && !loss.pending && !contact.dragging;
                send(phase,terminal_tick);
            };
            const auto release=[&] { ++releases; };
            loss.finish(contact,emit,release); // Geometry has recovered, but lost contact is still flushed.
            loss.finish(contact,emit,release);
            if (!cancelled_before_emit || contact.apply(MouseContact::Up,view,7,7) ||
                contact.x!=.75 || contact.y!=.25 ||
                contact.apply(MouseContact::Down,view,32,224)!=IPAPointerDown)
                return false;
            // Cancel and the new Down share both timestamp and the legacy reserved value.
            send(IPAPointerDown,terminal_tick);
            if (loss.pending) loss.finish(contact,emit,release); // A stale notification.
            if (!contact.dragging || contact.apply(MouseContact::Up,view,48,208)!=IPAPointerUp ||
                sends!=1 || releases!=1) return false;
            send(IPAPointerUp,terminal_tick+1);

            const bool thinned=!consume_one && policies[pi]==PointerBacklog::CompactBeforeEnd;
            unsigned dequeues=0;
            for (unsigned tick=consume_one ? 2u : 1u;tick<=original.size();++tick) {
                if (thinned && tick<=64 && std::find(anchors.begin(),anchors.end(),tick)==anchors.end()) continue;
                if (queue.empty() || !same_sample(queue.front(),original[tick-1])) return false;
                queue.pop_front();
                ++dequeues;
            }
            const std::array tail{event(IPAPointerCancel,terminal_tick,.75,.25),
                                  event(IPAPointerDown,terminal_tick,.125,.875),
                                  event(IPAPointerUp,terminal_tick+1,.1875,.8125)};
            if (queue.size()!=tail.size() || !std::equal(queue.begin(),queue.end(),tail.begin(),same_sample))
                return false;
            cancel_position[consume_one][pi]=dequeues+1;
        }
    }
    if (cancel_position!=std::array{std::array{129u,129u,70u},std::array{128u,128u,128u}}) return false;
    const auto& a=cancel_position[0]; const auto& b=cancel_position[1];
    std::printf("Pointer deferred cancel backlog: 6 cases; 128=%u/%u/%u; 127=%u/%u/%u\n",
                a[0],a[1],a[2],b[0],b[1],b[2]);
    return true;
}


enum class TargetModel { Unconfirmed, NoTarget, TemporaryContextLoss, AffineTarget };
struct DispatchSample { uint32_t phase; TargetModel down_result=TargetModel::Unconfirmed; };

struct DispatchModelRun {
    size_t consumed{},main_requests{},blocked_fetches{},skipped_requests{};
    bool fifo=true;
    std::vector<size_t> sent;
};

// This model estimates work only. It never runs a command on a window, a
// main run loop, or a guest SDK. The only permitted shortcut is a previously
// CONFIRMED miss; lacking a current context is not the same thing.
DispatchModelRun simulate_target_dispatch(std::span<const DispatchSample> samples,bool skip_after_miss) {
    DispatchModelRun result;
    TargetModel state=TargetModel::Unconfirmed;
    std::optional<size_t> in_flight;
    const auto terminal=[](uint32_t phase) { return phase==IPAPointerCancel || phase==IPAPointerUp; };
    const auto advance=[&] {
        if (in_flight || result.consumed==samples.size()) return false;
        const auto index=result.consumed++;
        const auto phase=samples[index].phase;
        if (phase!=IPAPointerDown && state==TargetModel::AffineTarget) {
            result.sent.push_back(index);
            if (terminal(phase)) state=TargetModel::Unconfirmed;
        } else if (phase!=IPAPointerDown && skip_after_miss && state==TargetModel::NoTarget) {
            ++result.skipped_requests;
            if (terminal(phase)) state=TargetModel::Unconfirmed;
        } else {
            ++result.main_requests;
            in_flight=index;
        }
        return true;
    };
    while (advance()) {
        if (!in_flight) continue;
        const auto completed=*in_flight,cursor=result.consumed;
        if (advance() || result.consumed!=cursor || in_flight!=completed) {
            result.fifo=false;
            return result;
        }
        ++result.blocked_fetches; // No following event may be taken before acknowledgement.
        in_flight.reset();
        const auto sample=samples[completed];
        if (sample.phase==IPAPointerDown) {
            state=sample.down_result;
            if (state==TargetModel::AffineTarget) result.sent.push_back(completed);
        } else if (terminal(sample.phase)) state=TargetModel::Unconfirmed;
    }
    return result;
}

int verify_pointer_missed_target_model() {
    std::vector<DispatchSample> miss{{IPAPointerDown,TargetModel::NoTarget}};
    for (unsigned i=0;i<128;++i) miss.push_back({IPAPointerMove});
    miss.push_back({IPAPointerUp});
    miss.push_back({IPAPointerDown,TargetModel::AffineTarget});
    miss.push_back({IPAPointerMove});
    miss.push_back({IPAPointerUp});
    constexpr std::array<DispatchSample,5> unknown{{DispatchSample{IPAPointerMove},DispatchSample{IPAPointerCancel},
        DispatchSample{IPAPointerDown,TargetModel::AffineTarget},{IPAPointerMove},{IPAPointerUp}}};
    constexpr std::array<DispatchSample,6> context{{DispatchSample{IPAPointerDown,TargetModel::TemporaryContextLoss},
        DispatchSample{IPAPointerMove},DispatchSample{IPAPointerCancel},
        DispatchSample{IPAPointerDown,TargetModel::AffineTarget},{IPAPointerMove},{IPAPointerUp}}};
    const auto check=[](std::span<const DispatchSample> samples,size_t legacy,size_t model) {
        const auto old=simulate_target_dispatch(samples,false);
        const auto proposed=simulate_target_dispatch(samples,true);
        const size_t suffix=samples.size()-3;
        const std::vector<size_t> presses{suffix,suffix+1,suffix+2};
        return old.fifo && proposed.fifo && old.consumed==samples.size() &&
               proposed.consumed==samples.size() && old.sent==presses && proposed.sent==presses &&
               old.main_requests==legacy && proposed.main_requests==model &&
               old.blocked_fetches==legacy && proposed.blocked_fetches==model &&
               !old.skipped_requests && proposed.skipped_requests==legacy-model;
    };
    if (!check(miss,131,2) || !check(context,4,4) || !check(unknown,3,3)) return 13;
    std::puts("[pointer-target-model] confirmed-miss consumed=133 delivered=3 main_requests=131/2");
    std::puts("[pointer-target-model] temporary-context-loss consumed=6 delivered=3 main_requests=4/4");
    std::puts("[pointer-target-model] unconfirmed-before-down consumed=5 delivered=3 main_requests=3/3");
    std::puts("Pointer target dispatch model: 3 cases, FIFO and fallback boundaries verified; synthetic only");
    return 0;
}

struct Cadence {
    const char* name;
    uint64_t producer_us,poll_us,hold_us,stall_begin_us,stall_end_us;
    size_t budget;
};
struct Delivery {
    bool ok=false;
    size_t moves_in=0,moves_out=0,peak=0;
    uint64_t move_p50=0,move_p95=0,release_age=0,tap_age=0;
};
Delivery simulate(const Cadence& cfg,PointerBacklog policy) {
    std::vector<IPAPointerEvent> script{event(IPAPointerDown,0,.2,.3)};
    for (uint64_t stamp=cfg.producer_us;stamp<cfg.hold_us;stamp+=cfg.producer_us) {
        const auto n=stamp/cfg.producer_us;
        const double x=n%71<37 ? .2+(n%71)/75. : .8-(n%71-37)/75.;
        const double y=.1+(n%29)/40.;
        script.push_back(event(IPAPointerMove,stamp,x,y));
    }
    const auto end=event(IPAPointerUp,cfg.hold_us,.7,.6);
    const auto tap=event(IPAPointerDown,cfg.hold_us+12000,.8,.4);
    const auto tap_end=event(IPAPointerUp,cfg.hold_us+14000,.8,.4);
    script.insert(script.end(),{end,tap,tap_end});
    constexpr uint64_t indefinitely=std::numeric_limits<uint64_t>::max();
    std::deque<IPAPointerEvent> pending;
    std::vector<IPAPointerEvent> boundaries;
    std::vector<uint64_t> motion_age;
    Delivery result{};
    result.moves_in=script.size()-4;
    uint64_t next_poll=0,previous=0;
    size_t cursor=0;
    while (cursor<script.size() || !pending.empty()) {
        const uint64_t producer=cursor<script.size() ? script[cursor].timestamp : indefinitely;
        const auto now=std::min(producer,next_poll);
        if (now>cfg.hold_us+30000000) return result;
        if (now==producer) {
            ipa::enqueue_pointer_sample(pending,script[cursor++],policy);
            result.peak=std::max(result.peak,pending.size());
        }
        if (now==next_poll) {
            if (now<cfg.stall_begin_us || now>=cfg.stall_end_us)
                for (size_t n=0;n<cfg.budget && !pending.empty();++n) {
                    const auto next=pending.front();
                    pending.pop_front();
                    if (next.timestamp<previous || next.timestamp>now) return result;
                    previous=next.timestamp;
                    const auto age=now-next.timestamp;
                    if (next.phase==IPAPointerMove) motion_age.push_back(age);
                    else {
                        boundaries.push_back(next);
                        if (next.timestamp==end.timestamp) result.release_age=age;
                        if (next.timestamp==tap_end.timestamp) result.tap_age=age;
                    }
                }
            next_poll+=cfg.poll_us;
        }
    }
    const std::array expected{script[0],end,tap,tap_end};
    if (!std::equal(boundaries.begin(),boundaries.end(),expected.begin(),expected.end(),same_sample) ||
        motion_age.empty()) return result;
    result.moves_out=motion_age.size();
    std::sort(motion_age.begin(),motion_age.end());
    result.move_p50=motion_age[(motion_age.size()-1)/2];
    result.move_p95=motion_age[(95*motion_age.size()+99)/100-1];
    result.ok=true;
    return result;
}

struct ContactSpan {
    uint32_t identity;
    uint64_t begin,end;
};
struct Point { double x,y; };

bool is_move_in(const IPAPointerEvent& e,ContactSpan span) {
    return e.phase==IPAPointerMove && e.reserved==span.identity && e.timestamp>span.begin && e.timestamp<span.end;
}

std::optional<Point> reconstruct(std::span<const IPAPointerEvent> delivered,ContactSpan span,uint64_t tick) {
    const IPAPointerEvent* previous=nullptr;
    for (const auto& e:delivered) {
        if (!is_move_in(e,span)) continue;
        if (e.timestamp==tick) return Point{e.x,e.y};
        if (e.timestamp>tick) {
            if (!previous) return std::nullopt; // Never borrow another contact or extrapolate.
            const double f=double(tick-previous->timestamp)/double(e.timestamp-previous->timestamp);
            return Point{std::lerp(previous->x,e.x,f),std::lerp(previous->y,e.y,f)};
        }
        previous=&e;
    }
    return std::nullopt;
}

std::vector<IPAPointerEvent> deliver(std::span<const IPAPointerEvent> source,PointerBacklog policy,bool drain_prefix) {
    std::vector<IPAPointerEvent> delivered;
    std::deque<IPAPointerEvent> pending;
    for (size_t i=0;i<source.size();++i) {
        ipa::enqueue_pointer_sample(pending,source[i],policy);
        if (drain_prefix && i==3) {
            for (int n=0;n<2;++n) {
                delivered.push_back(pending.front());
                pending.pop_front();
            }
        }
    }
    delivered.insert(delivered.end(),pending.begin(),pending.end());
    return delivered;
}

bool fidelity_case(const char* name,std::span<const IPAPointerEvent> source,std::span<const ContactSpan> contacts,
                   std::span<const uint64_t> terminal_keep,double terminal_max,bool drain_prefix=false) {
    for (unsigned mode=0;mode<3;++mode) {
        constexpr PointerBacklog policies[]{PointerBacklog::PreserveTail,PointerBacklog::CompactOldMotion,
                                            PointerBacklog::CompactBeforeEnd};
        constexpr const char* modes[]{"legacy","compact","terminal"};
        const auto delivered=deliver(source,policies[mode],drain_prefix);
        if (mode!=2) {
            if (!std::equal(delivered.begin(),delivered.end(),source.begin(),source.end(),same_sample)) return false;
        } else {
            if (delivered.size()!=terminal_keep.size()) return false;
            size_t j=0;
            for (const auto& e:delivered) {
                const auto tick=terminal_keep[j++];
                const auto original=std::find_if(source.begin(),source.end(),[&](const auto& x){return x.timestamp==tick;});
                if (original==source.end() || !same_sample(*original,e)) return false;
            }
        }
        if (drain_prefix) {
            // A shared path would wrongly interpolate between A@3 and B@5.
            for (auto contact:contacts) if (reconstruct(delivered,contact,4)) return false;
        }
        double max_error=0;
        for (const auto& e:source) {
            if (e.phase!=IPAPointerMove) continue;
            const auto contact=std::find_if(contacts.begin(),contacts.end(),[&](auto c){return is_move_in(e,c);});
            if (contact==contacts.end()) return false;
            const auto estimated=reconstruct(delivered,*contact,e.timestamp);
            if (!estimated) return false;
            const double error=std::hypot(estimated->x-e.x,estimated->y-e.y);
            if (!std::isfinite(error)) return false;
            max_error=std::max(max_error,error);
        }
        const double expected=mode==2 ? terminal_max : 0.;
        if (!std::isfinite(max_error) || std::abs(max_error-expected)>1e-12) return false;
        std::printf("%s,%s,%zu,%zu,%.9f\n",name,modes[mode],source.size(),delivered.size(),max_error);
    }
    return true;
}

int verify_fidelity() {
    constexpr std::array solo{ContactSpan{1,0,129}};
    std::vector<IPAPointerEvent> source;
    std::vector<uint64_t> kept;
    std::puts("case,policy,events_in,events_out,max_normalized_distance");
    source.push_back(event(IPAPointerDown,0,.25,.5,1));
    for (unsigned t=1;t<=128;++t) source.push_back(event(IPAPointerMove,t,.25+t/256.,.5-t/512.,1));
    source.push_back(event(IPAPointerUp,129,.75,.25,1));
    kept={0,1,16,31,46,64};
    for (unsigned t=65;t<=129;++t) kept.push_back(t);
    if (!fidelity_case("straight",source,solo,kept,0.)) return 30;

    // Global X/Y extrema are all retained, but a smaller bend at tick 24 is
    // not an extremum. It is the sole point not on the retained polygonal path.
    const struct { unsigned tick; double x,y; } anchors[]{
        {1,.5,.5},{8,.125,.5},{12,.5,.125},{16,.5,.5},{31,.5,.5},
        {40,.875,.5},{46,.5,.5},{55,.5,.875},{64,.5,.5},{128,.5,.5},
    };
    source.clear();
    source.push_back(event(IPAPointerDown,0,.5,.5,1));
    size_t right=1;
    for (unsigned t=1;t<=128;++t) {
        while (anchors[right].tick<t) ++right;
        const auto& a=anchors[right-1];
        const auto& b=anchors[right];
        const double f=double(t-a.tick)/double(b.tick-a.tick);
        source.push_back(event(IPAPointerMove,t,t==24 ? .625 : std::lerp(a.x,b.x,f),std::lerp(a.y,b.y,f),1));
    }
    source.push_back(event(IPAPointerUp,129,.5,.5,1));
    kept={0,1,8,12,16,31,40,46,55,64};
    for (unsigned t=65;t<=129;++t) kept.push_back(t);
    if (!fidelity_case("local-bend",source,solo,kept,.125)) return 31;

    constexpr std::array mixed{ContactSpan{1,0,134},ContactSpan{2,2,133}};
    source={
        event(IPAPointerDown,0,.875,.75,1),event(IPAPointerMove,1,.875,.75,1),
        event(IPAPointerDown,2,.125,.25,2),event(IPAPointerMove,3,.875,.75,1),
    };
    for (unsigned t=5;t<=132;++t) source.push_back(event(IPAPointerMove,t,.125,.25,2));
    source.push_back(event(IPAPointerUp,133,.125,.25,2));
    source.push_back(event(IPAPointerCancel,134,.875,.75,1));
    kept={0,1,2,3,5,20,35,50,68};
    for (unsigned t=69;t<=134;++t) kept.push_back(t);
    if (!fidelity_case("two-contacts-partial-drain",source,mixed,kept,0.,true)) return 32;
    std::puts("Pointer fidelity: 3 deterministic paths and 3 policies, exact boundaries and no cross-contact interpolation");
    return 0;
}

// The finger of the wheel: down once, on its way without a pause or a step back, up while it still moves.
bool wheel_finger() {
    using ipa::WheelScroll;
    struct Sample { uint32_t phase; double x, y, at; };
    const auto run=[](const std::vector<std::array<double,3>>& turns, double interval) { // time, right, below
        WheelScroll wheel;
        std::vector<Sample> out;
        double now=0;
        const auto emit=[&](uint32_t phase) { out.push_back({phase,wheel.x,wheel.y,now}); };
        size_t next=0;
        for (; now<20000 && (next<turns.size() || wheel.down); now+=interval) {
            for (; next<turns.size() && turns[next][0]<=now; ++next) wheel.turn(100,400,turns[next][1],turns[next][2],now,emit);
            wheel.step(now,emit);
        }
        return out;
    };
    const auto well_formed=[](const std::vector<Sample>& all) {
        bool down=false; unsigned moves=0;
        for (const auto& s:all) {
            if (s.phase==IPAPointerDown) { if (down || s.x!=100 || s.y!=400) return false; down=true; moves=0; }
            else if (s.phase==IPAPointerMove) { if (!down) return false; ++moves; }
            else if (s.phase==IPAPointerUp) { if (!down || !moves) return false; down=false; }
            else return false;
        }
        return !down && !all.empty();
    };
    for (const double interval:{2.,8.,16.,45.}) {
        auto one=run({{{0,0,-100}}},interval);
        if (!well_formed(one) || std::abs(one.back().y-(400-100-WheelScroll::slop))>1e-6 || one.back().x!=100) return false;
        for (size_t i=2;i<one.size();++i) if (one[i].y>one[i-1].y) return false;
        // All of the last 40 ms at one speed, except for the step that ends the way.
        for (size_t i=one.size()-3; interval<=16 && i>1 && one[i].at+40>=one.back().at; --i)
            if (std::abs((one[i-1].y-one[i].y)/(one[i].at-one[i-1].at)-WheelScroll::leaving_speed)>1e-6) return false;
        if (one.back().at>400) return false;
        const auto wide=run({{{0,60,0}}},interval);
        if (!well_formed(wide) || std::abs(wide.back().x-(100+60+WheelScroll::slop))>1e-6 || wide.back().y!=400) return false;
        // Turned back at once: what was still to come is dropped, the finger is the same.
        const auto back=run({{{0,0,-100},{45,0,100}}},interval);
        if (!well_formed(back) || std::count_if(back.begin(),back.end(),[](const Sample& s) { return s.phase==IPAPointerDown; })!=1 ||
            back.back().y<=400) return false;
        // A fast wheel leaves the screen only so far, and nothing of the way is lost.
        std::vector<std::array<double,3>> many;
        for (int i=0;i<60;++i) many.push_back({double(i*10),0,-100});
        const auto far=run(many,interval);
        double way=0, at=400; unsigned contacts=0;
        for (const auto& s:far) {
            if (s.phase==IPAPointerDown) ++contacts;
            else if (s.phase==IPAPointerMove) way+=at-s.y;
            at=s.y;
            if (400-s.y>WheelScroll::longest_travel+6100) return false;
        }
        if (!well_formed(far) || contacts<2 || std::abs(way-(6000+contacts*WheelScroll::slop))>1e-6) return false;
    }
    // A wheel that turns steadily moves the list steadily, in one contact, also at five notches in a second.
    for (const double between:{45.,60.,100.,200.}) {
        std::vector<std::array<double,3>> steady;
        for (int i=0;i<20;++i) steady.push_back({double(i)*between,0,-100});
        const auto all=run(steady,1000./120);
        double slowest=1e9,fastest=0;
        for (size_t i=1;i<all.size();++i) {
            if (all[i].phase!=IPAPointerMove || all[i-1].phase!=IPAPointerMove || all[i].at<std::max(6*between,5*WheelScroll::ease) || all[i].at>18*between) continue; // it has its speed by then
            const double speed=(all[i-1].y-all[i].y)/(all[i].at-all[i-1].at);
            slowest=std::min(slowest,speed); fastest=std::max(fastest,speed);
        }
        const auto contacts=std::count_if(all.begin(),all.end(),[](const Sample& s) { return s.phase==IPAPointerDown; });
        if (!well_formed(all) || (between>=60 && contacts!=1) || slowest<WheelScroll::leaving_speed-1e-6 ||
            (between<=60 && fastest>1.35*slowest)) return false;
    }
    // A hand turns it by five notches and moves back, again and again. The list does not go in jerks with it, and the
    // points that a scroll view does not follow are over with the first sample of a contact.
    {
        std::vector<std::array<double,3>> turns;
        for (double at=0; at<4000; at+=135) for (int i=0;i<5;++i,at+=45) turns.push_back({at,0,-100});
        const auto all=run(turns,1000./120);
        double slowest=1e9,fastest=0;
        for (size_t i=1;i<all.size();++i) {
            if (all[i].phase!=IPAPointerMove || all[i-1].phase!=IPAPointerMove || all[i].at<1000 || all[i].at>3500) continue;
            const double speed=(all[i-1].y-all[i].y)/(all[i].at-all[i-1].at);
            slowest=std::min(slowest,speed); fastest=std::max(fastest,speed);
        }
        if (!well_formed(all) || fastest>1.8*slowest) return false;
        for (size_t i=1;i<all.size();++i)
            if (all[i-1].phase==IPAPointerDown && all[i-1].y-all[i].y<=WheelScroll::slop) return false;
    }
    WheelScroll wheel;
    unsigned emitted=0;
    wheel.turn(1,1,0,0,0,[&](uint32_t) { ++emitted; });
    wheel.lift([&](uint32_t) { ++emitted; });
    return !emitted && !wheel.down;
}

// The finger of the button: a hand that moves evenly gives even samples, whatever the mouse reports and when.
bool drag_finger() {
    using ipa::DragMotion;
    for (const double refresh:{60.,90.,120.,240.}) for (const double rate:{125.,500.,1000.,8000.}) {
        const auto grid=ipa::sample_grid(refresh);
        const double shown=1000/refresh;
        // Every sample is before its refresh, and each refresh has the same number of them.
        const double first=grid.after(12345.6);
        if (first<=12345.6 || first>12345.6+grid.period+1e-9 || std::abs(grid.after(first)-first-grid.period)>1e-6 ||
            std::abs(std::remainder(shown,grid.period))>1e-9 || std::abs(std::remainder(first+grid.lead,grid.period))>1e-6) return false;
        DragMotion drag;
        std::vector<DragMotion::Point> out;
        const auto emit=[&](const DragMotion::Point& p) { out.push_back(p); };
        double due=grid.after(1000); // at rest at 0, then two points in a millisecond
        drag.start(0,0,1000);
        const auto to=[&](double t) { for (; due<=t; due=grid.after(due)) drag.sample(due,emit); };
        for (int i=1;i<=int(rate/2);++i) { const double t=1000+i*1000/rate; to(t); drag.move(0,2*(t-1000),t); }
        drag.flush(emit);
        if (drag.pending() || out.size()<20 || std::abs(out.back().y-2000*int(rate/2)/rate)>1e-6) return false;
        for (size_t i=1;i<out.size();++i) {
            if (out[i].at<=out[i-1].at) return false;
            const double speed=(out[i].y-out[i-1].y)/(out[i].at-out[i-1].at);
            if (std::abs(speed-2)>1e-6) return false;
            const double step=out[i].y-out[i-1].y;
            if (i>out.size()/2 && i+2<out.size() && std::abs(step-2*grid.period)>.12*grid.period) return false;
        }
        // The hand rests and goes on: no sample lies on the way that it did not take in that time.
        out.clear(); drag.move(0,1010,3000); due=grid.after(3000); to(3050);
        if (drag.pending() || out.empty() || out.front().at<2980 || out.back().y!=1010) return false;
        drag.stop(); drag.sample(4000,emit);
        if (drag.pending() || out.back().y!=1010) return false;
    }
    return true;
}

int verify_cadence() {
    // Fictional microsecond timelines, not a mouse driver or a guest app.
    constexpr Cadence cases[]{
        {"balanced",8000,8333,1600000,0,0,8},
        {"short-host-stall",2000,8333,2000000,140000,330000,8},
        {"burst-slow-drain",1000,8333,1600000,200000,760000,4},
        {"burst-fast-recovery",1000,8333,1800000,250000,750000,16},
        {"frozen-through-release",1000,16000,1500000,400000,1900000,4},
    };
    std::puts("case,policy,moves_in,moves_out,peak,move_p50_us,move_p95_us,release_us,tap_us");
    const auto emit=[](const char* name,const char* mode,const Delivery& row) {
        std::printf("%s,%s,%zu,%zu,%zu,%llu,%llu,%llu,%llu\n",name,mode,row.moves_in,row.moves_out,row.peak,
                    static_cast<unsigned long long>(row.move_p50),static_cast<unsigned long long>(row.move_p95),
                    static_cast<unsigned long long>(row.release_age),static_cast<unsigned long long>(row.tap_age));
    };
    unsigned better=0,terminal_better=0;
    for (const auto& cfg:cases) {
        const auto old=simulate(cfg,PointerBacklog::PreserveTail);
        const auto candidate=simulate(cfg,PointerBacklog::CompactOldMotion);
        const auto terminal=simulate(cfg,PointerBacklog::CompactBeforeEnd);
        if (!old.ok || !candidate.ok || !terminal.ok || old.moves_in!=candidate.moves_in ||
            old.moves_in!=terminal.moves_in) return 6;
        emit(cfg.name,"legacy",old);
        emit(cfg.name,"compact",candidate);
        emit(cfg.name,"terminal",terminal);
        if (old.moves_in==old.moves_out && old.peak<256 &&
            (candidate.moves_out!=old.moves_out || candidate.move_p95!=old.move_p95 ||
             candidate.release_age!=old.release_age || candidate.tap_age!=old.tap_age)) return 7;
        if (terminal.release_age>candidate.release_age || terminal.tap_age>candidate.tap_age) return 9;
        if (terminal.release_age<candidate.release_age) ++terminal_better;
        if (candidate.release_age<old.release_age) ++better;
    }
    std::printf("Pointer cadence: 5 cases, contact boundaries preserved; compact earlier release in %u, terminal better than compact in %u\n",better,terminal_better);
    return 0;
}
}
int main(int argc,char** argv) {
    if (argc==2 && !std::strcmp(argv[1],"--verify-pointer-wake-order")) return owned_pointer_wake::run();
    if (argc==2 && !std::strcmp(argv[1],"--verify-fractional-dpi")) return owned_pointer_dpi::verify();
    if (argc==2 && !std::strcmp(argv[1],"--verify-pointer-cadence")) return verify_cadence();
    if (argc==2 && !std::strcmp(argv[1],"--verify-pointer-missed-target-model")) return verify_pointer_missed_target_model();
    if (argc==2 && !std::strcmp(argv[1],"--verify-pointer-fidelity")) return verify_fidelity();
    if (argc!=1) return 8;
    if (!short_bursts()) return 1;
    if (!mixed_boundaries()) return 2;
    if (!long_move()) return 3;
    if (!viewport_transitions()) return 4;
    if (!capture_before_contact()) return 5;
    if (!layout_invalidation()) return 11;
    if (!terminal_compaction()) return 10;
    if (!deferred_cancel_backlog()) return 12;
    if (!wheel_finger()) return 13;
    if (!drag_finger()) return 14;
    std::puts("Pointer motion backlog: short bursts, boundaries, reversals and recent tail verified");
    return 0;
}
