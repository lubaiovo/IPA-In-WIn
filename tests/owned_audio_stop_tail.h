#pragma once
#include "audio_packets.h"
#ifndef IPA_AUDIO_TAIL_LEGACY_COMPARE
#include "audio_drain.h"
#endif
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace owned_audio_stop_tail {
namespace ap=ipa::audio_packet_detail;
using Pcm=std::int16_t;
constexpr unsigned capacity=480,channels=2;
constexpr unsigned prefill=8;
struct Slot { std::array<Pcm,capacity*channels> pcm; bool queued=false; };
struct Pending { unsigned slot,frames; bool audible; };
enum class Step { Signal, One, All, Cancel, Error, Timeout, FinishAtTimeout };
enum class Exit { LegacyClose, Complete, TailRefused, Cancelled, Expired, Failed };
void need(bool b,const char* message) { if(!b) throw std::runtime_error(message); }
Pcm oracle(unsigned frame,unsigned c) {
    const auto a=1+int((frame*3+c)%7);
    return Pcm((c?-a:a)*4096);
}

struct Bench {
    std::array<Slot,32> slots{};
    std::vector<Pending> queued,done;
    std::vector<Pcm> heard;
    ap::SilencePrime priming;
    Slot* tail=nullptr;
    std::uint32_t filled=0;
    unsigned accepted=0,muted=0,played_frames=0,silence=0,waits=0,writes=0,logical_partial=0;
    unsigned observed_tail=0,abandoned=0;
    bool started=false,ending=false,cancelled=false,reject_tail=false,reject_initial=false;
    std::vector<Step> steps;
    bool write(Slot& slot,unsigned count) {
        need(!slot.queued && count>0 && count<=capacity,"submit an available slot and an exact size");
        const auto ix=unsigned(&slot-slots.data());
        need(std::none_of(queued.begin(),queued.end(),[&](auto q){return q.slot==ix;}) &&
             std::none_of(done.begin(),done.end(),[&](auto q){return q.slot==ix;}),"no duplicate device ownership");
        const bool payload=ending || silence==prefill;
        if (!payload) {
            ++silence;
            need(std::all_of(slot.pcm.begin(),slot.pcm.end(),[](Pcm p){return p==0;}),"prefill remains silent");
        } else if (ending) {
            ++writes;
            need(&slot==tail && count==logical_partial,"exact reserved tail, no padding");
            observed_tail=count;
            if (reject_tail) return false;
        } else if (reject_initial) {
            reject_initial=false;
            return false;
        }
        queued.push_back({ix,count,payload});
        return true;
    }
    void set_data(unsigned frames,bool mute,bool full_retry) {
        muted=unsigned(mute);
        for (auto& slot:slots) slot.pcm.fill(-321);
        std::vector<float> samples(frames*channels);
        for (unsigned n=0;n<frames;++n) for (unsigned c=0;c<channels;++c) samples[n*2+c]=float(oracle(n,c))/32768.f;
        reject_initial=full_retry;
        const auto res=ap::submit<Slot>(slots,capacity,channels,mute,prefill,priming,started,tail,filled,samples.data(),frames,
            [&](Slot& s,unsigned n){return write(s,n);},[]{need(false,"no unexpected rescan during intake");});
        accepted=unsigned(res.accepted);
        logical_partial=full_retry?capacity:frames%capacity;
        need(accepted==frames && res.audible==frames && !res.dropped && res.refilled==false &&
             filled==(tail?logical_partial:(frames?capacity:0)) && (tail!=nullptr)==(logical_partial!=0),
             "previous accounting retained before stop");
        if (tail) {
            need(!tail->queued,"staged tail is not yet a device buffer");
            for (unsigned n=0;n<logical_partial;++n) for(unsigned c=0;c<channels;++c)
                need(tail->pcm[n*2+c]==(mute?0:oracle(frames-logical_partial+n,c)),"entire original stereo tail staged");
            if (logical_partial<capacity) need(tail->pcm[logical_partial*2]==-321,"unused tail is not real audio");
        }
    }
    void hardware_complete(unsigned count) {
        count=(std::min)(count,unsigned(queued.size()));
        for (unsigned i=0;i<count;++i) {
            const auto q=queued[i];
            if (q.audible) for (unsigned n=0;n<q.frames*channels;++n) heard.push_back(slots[q.slot].pcm[n]);
            done.push_back(q);
        }
        queued.erase(queued.begin(),queued.begin()+count);
    }
    void collect() {
        for (const auto q:done) {
            need(slots[q.slot].queued,"only announced completions release buffers");
            slots[q.slot].queued=false;
            played_frames+=q.frames;
        }
        done.clear();
    }
    void reset_like_host() {
        // WinMM reset returns buffers, but those are not natural playback.
        for (const auto q:queued) if(q.audible) abandoned+=q.frames;
        if(tail) abandoned+=filled;
        queued.clear(); done.clear();
    }
    Exit finish(bool immediate) {
        ending=true;
        if (immediate) {
            collect();
            return Exit::Cancelled;
        }
#ifdef IPA_AUDIO_TAIL_LEGACY_COMPARE
        // Old native close gathers completed buffers then resets and never
        // submits a partial buffer. Driver reset is modeled by the caller.
        collect();
        return Exit::LegacyClose;
#else
        namespace drain=ipa::audio_drain_detail;
        const auto status=drain::run(std::span<Slot>(slots),tail,filled,
            [&](Slot& p,unsigned n){return write(p,n);},
            [&]{collect();},[&]{return cancelled;},[&] {
                need(waits<steps.size(),"no unbounded wait");
                switch(steps[waits++]) {
                case Step::One: hardware_complete(1); return drain::Notice::Signal;
                case Step::All: hardware_complete(99); return drain::Notice::Signal;
                case Step::Signal: return drain::Notice::Signal;
                case Step::Cancel: cancelled=true; return drain::Notice::Signal;
                case Step::Error: return drain::Notice::Failed;
                case Step::Timeout: return drain::Notice::Timeout;
                case Step::FinishAtTimeout: hardware_complete(99); return drain::Notice::Timeout;
                }
                throw std::runtime_error("unplanned stub notice");
            });
        switch(status) {
        case drain::Outcome::Complete: return Exit::Complete;
        case drain::Outcome::TailRefused: return Exit::TailRefused;
        case drain::Outcome::Cancelled: return Exit::Cancelled;
        case drain::Outcome::TimedOut: return Exit::Expired;
        case drain::Outcome::WaitFailed: return Exit::Failed;
        }
        throw std::runtime_error("unplanned drain outcome");
#endif
    }
};
struct Case {
    const char* name;
    unsigned input,precompleted;
    bool muted,initial_fail,end_fail,cancel_now,cancel_before_worker;
    std::vector<Step> notices;
    Exit outcome;
    unsigned heard,discarded,tries,expected_waits;
};

void run() {
    const std::array cases{
        Case{"one-frame",1,0,false,false,false,false,false,{Step::All},Exit::Complete,1,0,1,1},
        Case{"under-block",137,0,false,false,false,false,false,{Step::Signal,Step::One,Step::All},Exit::Complete,137,0,1,3},
        Case{"complete-block",480,0,false,false,false,false,false,{Step::All},Exit::Complete,480,0,0,1},
        Case{"full-then-tail",617,0,false,false,false,false,false,{Step::One,Step::All},Exit::Complete,617,0,1,2},
        Case{"almost-block",959,0,false,false,false,false,false,{Step::All},Exit::Complete,959,0,1,1},
        Case{"older-pcm-done",617,9,false,false,false,false,false,{Step::All},Exit::Complete,617,0,1,1},
        Case{"already-empty",480,9,false,false,false,false,false,{},Exit::Complete,480,0,0,0},
        Case{"muted-tail",137,0,true,false,false,false,false,{Step::All},Exit::Complete,137,0,1,1},
        Case{"retained-full-retry",480,0,false,true,false,false,false,{Step::All},Exit::Complete,480,0,1,1},
        Case{"device-refuses-tail",617,0,false,false,true,false,false,{Step::All},Exit::TailRefused,480,137,1,1},
        Case{"active-cancel",617,0,false,false,false,true,false,{},Exit::Cancelled,0,617,0,0},
        Case{"cancel-before-drain",617,0,false,false,false,false,true,{},Exit::Cancelled,0,617,0,0},
        Case{"cancel-after-send",617,0,false,false,false,false,false,{Step::Cancel},Exit::Cancelled,0,617,1,1},
        Case{"wait-error",617,0,false,false,false,false,false,{Step::Error},Exit::Failed,0,617,1,1},
        Case{"timeout",137,0,false,false,false,false,false,{Step::Timeout},Exit::Expired,0,137,1,1},
        Case{"completion-at-timeout",137,0,false,false,false,false,false,{Step::FinishAtTimeout},Exit::Complete,137,0,1,1},
        Case{"empty-input",0,0,false,false,false,false,false,{},Exit::Complete,0,0,0,0}
    };
    unsigned mismatch=0,checked=0,abandoned=0,published=0,complete=0;
    for (const auto& c:cases) {
        Bench b;
        b.set_data(c.input,c.muted,c.initial_fail);
        b.hardware_complete(c.precompleted);
        b.cancelled=c.cancel_before_worker;
        b.reject_tail=c.end_fail;
        b.steps=c.notices;
        const auto end=b.finish(c.cancel_now);
        b.reset_like_host();
        const auto heard=unsigned(b.heard.size()/channels);
        for (unsigned n=0;n<heard;++n) for (unsigned ch=0;ch<channels;++ch)
            need(b.heard[n*2+ch]==(c.muted?0:oracle(n,ch)),"strict order and exact original stereo PCM");
        need(heard+b.abandoned==b.accepted,"reset was not counted as normal PCM completion");
        const bool exact=(end==c.outcome || (end==Exit::LegacyClose && c.outcome==Exit::Complete && !c.expected_waits)) &&
             heard==c.heard && b.abandoned==c.discarded && b.writes==c.tries && b.waits==c.expected_waits;
        mismatch+=!exact;
        checked+=unsigned(b.heard.size());
        abandoned+=b.abandoned;
        complete+=heard;
        published+=b.writes && !b.reject_tail ? b.observed_tail:0;
        std::printf("owned-audio-tail-case: %s accepted=%u heard=%u reset=%u attempts=%u waits=%u tail=%u exact=%u\n",
                    c.name,b.accepted,heard,b.abandoned,b.writes,b.waits,b.observed_tail,unsigned(exact));
    }
    std::printf("owned-audio-tail-stop: cases=%zu mismatches=%u pcm_words=%u played_pcm=%u abandoned_pcm=%u tail_sent=%u device=0\n",
                 cases.size(),mismatch,checked,complete,abandoned,published);
#ifdef IPA_AUDIO_TAIL_LEGACY_COMPARE
    need(mismatch>0,"the old shutdown drops otherwise valid queued/staged audio");
#else
    need(mismatch==0,"bounded graceful completion and cancellation");
#endif
}
} // namespace owned_audio_stop_tail

