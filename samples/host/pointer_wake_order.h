#pragma once
#include "pointer_motion_queue.h"
#include "pointer_viewport.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace owned_pointer_wake {
using namespace std::chrono_literals;
using Policy=ipa::PointerBacklog;
constexpr ipa::PointerViewport view{-24,40,488,296};
constexpr std::size_t all=(std::numeric_limits<std::size_t>::max)();
void need(bool b,const char* what) {if(!b) throw std::runtime_error(what);}
bool equal(const IPAPointerEvent& a,const IPAPointerEvent& b) {
    return a.timestamp==b.timestamp && a.phase==b.phase && a.reserved==b.reserved && a.x==b.x && a.y==b.y;
}
enum class Input {Down,Move,Up,LayoutLoss,AlreadyReleased};
struct Action {Input input;int x,y;uint64_t tick;};
struct Script {
    std::vector<Action> source;
    std::vector<IPAPointerEvent> expected;
    uint64_t tick=24000;
    int last_x=0,last_y=0;
    void push(Input a,int x,int y,bool same_time=false) {
        if (!same_time) tick+=24000; // authored 1 ms sample spacing, not a clock or input capture
        source.push_back({a,x,y,tick});
        if(a==Input::AlreadyReleased) return;
        unsigned phase;
        if(a==Input::LayoutLoss) {phase=IPAPointerCancel;x=last_x;y=last_y;}
        else {
            phase=a==Input::Down?IPAPointerDown:a==Input::Move?IPAPointerMove:IPAPointerUp;
            last_x=x;last_y=y;
        }
        expected.push_back({double(x+24)/512,double(y-40)/256,tick,phase,0});
    }
    void click(int x,int y,bool seam=false) {
        push(Input::Down,x,y,seam);
        push(Input::Up,x,y);
    }
    void moves(unsigned count,unsigned seed) {
        for(unsigned n=0;n<count;++n) {
            const auto x=-38+int((n*13+n/8+seed*71)%550);
            const auto y=28+int((n*7+n/4+seed*23)%292);
            push(Input::Move,x,y);
        }
    }
    std::size_t size() const noexcept {return source.size();}
};

struct Read {std::size_t budget;};
struct Write {std::size_t from,to;};

// Two coordinated worker threads in this process: production contact
// and deque logic, and a condition-variable stand-in for the native batch
// wake. No polling clock, guest receiver, actual input source or window.
class Relay {
    const Script& script_;
    const Policy policy_;
    std::mutex mutex_;
    std::condition_variable_any changed_;
    std::optional<Read> reader_job_;
    std::optional<Write> writer_job_;
    std::exception_ptr problem_;
    std::deque<IPAPointerEvent> pending_;
    std::vector<IPAPointerEvent> delivered_;
    ipa::PointerContact contact_;
    ipa::PointerLayoutLoss loss_;
    unsigned notifications_=0,batches_=0,keys_=0,ended_=0,rejected_=0;
    bool notification_waiting_=false,batch_live_=false;
    std::size_t peak_=0,from_=0;
    // jthreads are destroyed first; stop_token wakes their CV waits on any error.
    std::jthread writer_,reader_;

    void producer_emit(unsigned phase,uint64_t tick) {
        const bool was_empty=pending_.empty();
        ipa::enqueue_pointer_sample(pending_,{contact_.x,contact_.y,tick,phase,0},policy_);
        peak_=std::max(peak_,pending_.size());
        if (was_empty) {
            need(!notification_waiting_ && !batch_live_,"only one notification for an empty-to-nonempty transition");
            notification_waiting_=true;
            ++notifications_;
            changed_.notify_all();
        }
    }
    void produce(Action a) {
        using ipa::MouseContact;
        const auto acquire=[&]() noexcept {++keys_;return true;};
        unsigned phase=0;
        switch(a.input) {
        case Input::Down: phase=contact_.apply(MouseContact::Down,view,a.x,a.y,acquire); break;
        case Input::Move: phase=contact_.apply(MouseContact::Move,view,a.x,a.y,acquire); break;
        case Input::Up: phase=contact_.apply(MouseContact::Up,view,a.x,a.y,acquire); break;
        case Input::AlreadyReleased:
            need(contact_.apply(MouseContact::Up,view,a.x,a.y,acquire)==0,"no second release after cancellation");
            ++rejected_;
            return;
        case Input::LayoutLoss:
            need(loss_.defer(contact_) && !loss_.defer(contact_),"deferred geometry loss latched once");
            loss_.finish(contact_,[&](unsigned send) {phase=send;},[&] {
                need(!contact_.dragging && !loss_.pending,"shape cancellation before synthetic release");
            });
            break;
        }
        need(phase!=0,"valid produced event");
        if(phase==IPAPointerUp || phase==IPAPointerCancel) ++ended_;
        producer_emit(phase,a.tick);
    }
    void writer(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        try {
            while(changed_.wait(lock,stop,[&]{return writer_job_.has_value() || problem_;}) && !problem_) {
                const auto job=*writer_job_;
                for(auto n=job.from;n<job.to;++n) produce(script_.source[n]);
                writer_job_.reset();
                changed_.notify_all();
            }
        } catch(...) {problem_=std::current_exception();changed_.notify_all();}
    }
    void reader(std::stop_token stop) {
        std::unique_lock lock(mutex_);
        try {
            while(changed_.wait(lock,stop,[&]{return problem_ || (reader_job_ && (batch_live_||notification_waiting_));}) && !problem_) {
                if (!batch_live_) {
                    need(notification_waiting_ && !pending_.empty(),"receiver starts only on a production-style wake");
                    notification_waiting_=false;
                    batch_live_=true;
                    ++batches_;
                }
                auto budget=reader_job_->budget;
                while(budget && !pending_.empty()) {
                    delivered_.push_back(pending_.front());
                    pending_.pop_front();
                    --budget;
                }
                if(pending_.empty()) batch_live_=false;
                reader_job_.reset();
                changed_.notify_all();
            }
        } catch(...) {problem_=std::current_exception();changed_.notify_all();}
    }
    template<class Predicate>
    void await(std::unique_lock<std::mutex>& lock,Predicate p,const char* reason) {
        need(changed_.wait_for(lock,3s,[&]{return problem_ || p();}),reason);
        if(problem_) std::rethrow_exception(problem_);
    }
public:
    Relay(const Script& s,Policy p):script_(s),policy_(p),
        writer_([this](std::stop_token token){writer(token);}),
        reader_([this](std::stop_token token){reader(token);}) {}
    void publish_to(std::size_t next) {
        std::unique_lock lock(mutex_);
        need(!writer_job_ && next>from_ && next<=script_.size(),"deterministic writer tranche");
        writer_job_=Write{from_,next};
        from_=next;
        changed_.notify_all();
        await(lock,[&]{return !writer_job_;},"producer tranche completed");
    }
    void arm(std::size_t budget=all) {
        std::lock_guard lock(mutex_);
        need(!reader_job_ && budget>0,"only one requested receiver tranche");
        reader_job_=Read{budget};
        changed_.notify_all();
    }
    void observed() {
        std::unique_lock lock(mutex_);
        await(lock,[&]{return !reader_job_;},"receiver was woken without polling");
    }
    void drain(std::size_t budget=all) {arm(budget);observed();}
    struct Snapshot {
        std::vector<IPAPointerEvent> events;
        std::size_t peak;
        unsigned notifications,batches,presses,ends,rejected;
    };
    Snapshot finish() {
        std::lock_guard lock(mutex_);
        if(problem_) std::rethrow_exception(problem_);
        need(!reader_job_ && !writer_job_ && !notification_waiting_ && !batch_live_ && pending_.empty() &&
             !contact_.dragging && !loss_.pending && from_==script_.size(),"all legitimate input batches ended and drained");
        return {delivered_,peak_,notifications_,batches_,keys_,ended_,rejected_};
    }
};

struct Contact {
    IPAPointerEvent first,last;
    std::optional<IPAPointerEvent> last_move;
};
std::vector<Contact> groups(const std::vector<IPAPointerEvent>& stream) {
    std::vector<Contact> out;
    std::optional<Contact> live;
    for(const auto& e:stream) {
        if(e.phase==IPAPointerDown) {
            need(!live,"second Down did not overtake the terminal event");
            live=Contact{e,{},{}};
        } else {
            need(live.has_value(),"move or terminal without an active press");
            if (e.phase==IPAPointerMove) live->last_move=e;
            else {
                need(e.phase==IPAPointerUp || e.phase==IPAPointerCancel,"ordinary terminal event");
                live->last=e;
                out.push_back(*live);
                live.reset();
            }
        }
    }
    need(!live,"every Down has exactly one matching terminal event");
    return out;
}
struct Total {unsigned cases=0,contacts=0,cancellations=0,wakes=0,merged=0,delivered=0;};

void check(const char* name,const char* mode,const Script& s,const Relay::Snapshot& got,
           unsigned expected_notifications,unsigned expected_ignores,bool allow_merge,Total& tally) {
    const auto& in=s.expected;
    const auto& out=got.events;
    const auto expected=groups(in),actual=groups(out);
    need(actual.size()==expected.size() && got.presses==expected.size() && got.ends==expected.size(),"press/release and capture accounting");
    need(got.notifications==expected_notifications && got.batches==expected_notifications &&
         got.rejected==expected_ignores,"one notification per actual ready batch");
    unsigned lost=0,merged_moves=0;
    std::size_t pos=0;
    for(const auto& e:out) {
        while (pos<in.size() && in[pos].phase==IPAPointerMove && !equal(in[pos],e)) {++pos;++lost;}
        need(pos<in.size() && equal(in[pos],e),"delivered events are an ordered native-coordinate subsequence");
        ++pos;
    }
    need(pos==in.size() && out.size()+lost==in.size() && (allow_merge || lost==0),"only saturated motion is allowed to merge");
    for(std::size_t i=0;i<actual.size();++i) {
        const auto& a=actual[i];const auto& b=expected[i];
        need(equal(a.first,b.first) && equal(a.last,b.last) && bool(a.last_move)==bool(b.last_move),"contact boundaries remained associated");
        if(a.last_move) need(equal(*a.last_move,*b.last_move),"each drag retains its last submitted move");
        if(a.last.phase==IPAPointerCancel) ++merged_moves;
    }
    std::printf("owned-pointer-wake-case: %s/%s input=%zu delivered=%zu contacts=%zu cancel=%u wakes=%u merged=%u peak=%zu\n",
                name,mode,in.size(),out.size(),actual.size(),merged_moves,got.batches,lost,got.peak);
    ++tally.cases;tally.contacts+=unsigned(actual.size());tally.cancellations+=merged_moves;
    tally.wakes+=got.batches;tally.merged+=lost;tally.delivered+=unsigned(out.size());
}

void policy(Policy p,const char* name,Total& t) {
    {
        Script s;
        s.click(30,50);
        s.push(Input::Down,64,80);
        s.moves(36,1);
        s.push(Input::Up,255,250);
        s.click(88,100,true);
        const auto first=s.size();
        s.click(128,128);
        Relay q(s,p);
        q.arm();q.publish_to(first);q.observed();
        q.arm();q.publish_to(s.size());q.observed();
        check("unloaded",name,s,q.finish(),2,0,false,t);
    }
    {
        Script s;
        s.push(Input::Down,36,60);
        s.moves(340,2);
        s.push(Input::Up,250,160);
        s.push(Input::Down,86,76,true);
        const auto stalled=s.size();
        s.moves(190,3);
        s.push(Input::Up,106,81);
        s.click(120,105,true);
        const auto first=s.size();
        s.click(200,120);
        Relay q(s,p);
        q.arm();q.publish_to(1);q.observed();
        q.publish_to(stalled);
        q.drain(7);
        q.publish_to(first);q.drain(); // producer added to the same partially-consumed batch
        q.arm();q.publish_to(s.size());q.observed();
        const auto out=q.finish();
        need(out.events.size()<s.expected.size() && out.peak>=250,"long producer queue reached ordinary coalescing pressure");
        check("slow-two-gestures",name,s,out,3,0,true,t);
    }
    {
        Script s;
        s.push(Input::Down,90,51);
        s.moves(205,3);
        s.push(Input::Up,209,244);
        s.click(124,120,true);
        Relay q(s,p);
        q.arm();q.publish_to(1);q.observed();
        q.publish_to(s.size());q.drain();
        const auto out=q.finish();
        const bool terminal=p==Policy::CompactBeforeEnd;
        need(terminal ? out.events.size()<85 : out.events.size()==s.expected.size(),"only opt-in terminal mode thins this sub-threshold batch");
        check("terminal-then-click",name,s,out,2,0,terminal,t);
    }
    {
        Script s;
        s.push(Input::Down,64,95);
        s.moves(68,5);
        const auto prefix=s.size();
        s.moves(370,6);
        const auto pressure=s.size();
        s.moves(39,7);
        s.push(Input::Up,218,220);
        const auto end=s.size();
        s.click(200,118,true);
        Relay q(s,p);
        q.arm();q.publish_to(prefix);q.observed();
        q.publish_to(pressure);q.drain(9);
        q.publish_to(end);q.drain();
        q.arm();q.publish_to(s.size());q.observed();
        check("empty-mid-drag-rearm",name,s,q.finish(),3,0,true,t);
    }
    {
        Script s;
        s.push(Input::Down,40,70);
        s.moves(390,9);
        s.push(Input::LayoutLoss,0,0);
        s.push(Input::AlreadyReleased,25,25,true);
        s.click(163,145,true);
        const auto blocked=s.size();
        s.click(220,170);
        Relay q(s,p);
        q.arm();q.publish_to(1);q.observed();
        q.publish_to(blocked);q.drain(8);q.drain();
        q.arm();q.publish_to(s.size());q.observed();
        check("cancel-then-recover",name,s,q.finish(),3,1,true,t);
    }
}
int run() {
    try {
        Total t{};
        policy(Policy::PreserveTail,"preserve",t);
        policy(Policy::CompactOldMotion,"compact",t);
        policy(Policy::CompactBeforeEnd,"terminal",t);
        need(t.cases==15 && t.contacts==45 && t.cancellations==3 && t.wakes==39 && t.merged>0,"integrated case and wake coverage");
        std::printf("owned-pointer-wake: cases=%u contacts=%u cancels=%u wakes=%u merged=%u delivered=%u device=0\n",
                    t.cases,t.contacts,t.cancellations,t.wakes,t.merged,t.delivered);
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"owned-pointer-wake: %s\n",e.what());
        return 1;
    }
}
} // namespace owned_pointer_wake
