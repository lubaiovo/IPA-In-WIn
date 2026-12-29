#pragma once
#include "audio_packets.h"
#include "audio_queue_budget.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace owned_audio_prime_recovery {
namespace packet=ipa::audio_packet_detail;
using Sample=std::int16_t;
constexpr unsigned capacity=480,channels=2,words=capacity*channels;
struct Slot { std::array<Sample,words> pcm{}; bool queued=false; };
void need(bool ok,const char* what) { if(!ok) throw std::runtime_error(what); }
Sample oracle(unsigned n,unsigned c,unsigned sequence) {
    const unsigned value=1+(n*3+sequence)%7;
    return Sample((c==0 ? int(value) : -int(8-value))*4096);
}
struct Bench {
    const ipa::audio_queue_budget::Budget plan;
    std::vector<Slot> slots;
    std::vector<unsigned> in_flight,silent_slots,fail_at;
    std::array<float,words*2> data{};
    Slot* filling=nullptr;
    std::uint32_t filled=0;
#ifndef IPA_AUDIO_PRIME_LEGACY_COMPARE
    packet::SilencePrime progress;
#endif
    bool started=false;
    unsigned failures=0,played=0,written=0,consumed=0,refills=0,drops=0,first=0,checks=0,sweeps=0;
    unsigned sequence=0;

    explicit Bench(bool small): plan(*ipa::audio_queue_budget::checked(48000,capacity,small?80:320,small?0:80)),
        slots(plan.packets) {
        need(plan.silence==(small?4:8),"normal queue budget");
        setup();
    }
    void setup() {
        for (unsigned f=0;f<2*capacity;++f)
            for(unsigned c=0;c<channels;++c) data[f*channels+c]=float(oracle(f,c,sequence))/32768.f;
    }
    bool writer(Slot& p,std::uint32_t count) {
        need(!p.queued && count==capacity,"packet is unqueued, full and ready");
        const auto slot=unsigned(&p-slots.data());
        need(std::find(in_flight.begin(),in_flight.end(),slot)==in_flight.end(),"no duplicate in-flight slot");
        const bool silent=std::all_of(p.pcm.begin(),p.pcm.end(),[](Sample value){return value==0;});
        if (silent && failures<fail_at.size() && silent_slots.size()==fail_at[failures]) {
            ++failures;
            return false;
        }
        if (silent) {
            need(!written,"no trailing prefill after PCM was published");
            silent_slots.push_back(slot);
        } else {
            if (!written) first=unsigned(silent_slots.size());
            for (unsigned f=0;f<capacity;++f) for(unsigned c=0;c<channels;++c) {
                need(p.pcm[f*channels+c]==oracle(written*capacity+f,c,sequence),"complete PCM and strict accepted order");
                ++checks;
            }
            ++written;
        }
        in_flight.push_back(slot);
        return true;
    }
    bool prime() {
        auto write=[&](Slot& p,std::uint32_t n){return writer(p,n);};
#ifdef IPA_AUDIO_PRIME_LEGACY_COMPARE
        // Device-free model of the old inline AudioOutput::prime policy.
        // Batched submit below calls the actual baseline production helper.
        if (filling || !in_flight.empty()) return true;
        for (unsigned i=0;i<plan.silence;++i) {
            auto& p=slots[i];
            p.pcm.fill(0);
            if (!write(p,capacity)) return false;
            p.queued=true;
        }
        return true;
#else
        return packet::prime_if_idle(std::span(slots),capacity,plan.silence,progress,filling,write);
#endif
    }
    bool batch(unsigned count=2*capacity) {
        const auto requested=(std::min)(count,2*capacity-consumed);
        const auto before=written;
        auto write=[&](Slot& p,std::uint32_t n){return writer(p,n);};
        const auto got=packet::submit<Slot>(slots,capacity,channels,false,plan.silence,
#ifndef IPA_AUDIO_PRIME_LEGACY_COMPARE
            progress,
#endif
            started,filling,filled,data.data()+consumed*channels,requested,write,[&]{++sweeps;});
        need(got.accepted==(written-before)*capacity && got.accepted==got.audible &&
             got.accepted+got.dropped==requested && !filling && !sweeps,"exact accepted/audible/drop accounting");
        if (!requested) need(!got.refilled && !got.accepted && !got.dropped,"zero input leaves submission state alone");
        consumed+=unsigned(got.accepted); drops+=unsigned(got.dropped);
        refills+=got.refilled?1:0;
        return consumed==2*capacity;
    }
    void complete(unsigned count) {
        count=(std::min)(count,unsigned(in_flight.size()));
        for (unsigned n=0;n<count;++n) {
            const auto slot=in_flight[n];
            need(slots[slot].queued,"completion belongs to queued packet");
            slots[slot].queued=false;
        }
        played+=count;
        in_flight.erase(in_flight.begin(),in_flight.begin()+count);
    }
    void seed_and_drain() {
        need(batch() && written==2 && started && !failures && !refills && first==plan.silence,"ordinary first start before refill");
        complete(99);
        silent_slots.clear();
        written=consumed=checks=first=played=0;
        sequence=3;
        setup();
    }
};
enum class Route { Batch, ViaPrime, RetryPrime, BatchViaPrime };
struct Scenario {
    const char* name;
    bool small,refill;
    Route route;
    std::vector<unsigned> failure_slots;
    unsigned drain;
    unsigned batch_rejects,expected_refills;
};
void test(const Scenario& s,unsigned& mismatches,unsigned& samples,unsigned& errors) {
    Bench b(s.small);
    if (s.refill) b.seed_and_drain();
    b.fail_at=s.failure_slots;
    need(!b.batch(0) && b.in_flight.empty(),"initial zero input did not queue");
    if (s.route==Route::ViaPrime || s.route==Route::RetryPrime) {
        const auto ready=b.prime();
        need(ready==b.fail_at.empty(),"explicit startup result");
        if (s.drain) b.complete(s.drain);
        if (s.route==Route::RetryPrime) {
            for(unsigned fails=0; !b.prime();++fails) need(fails<4,"explicit prime should recover");
            const auto size_before=b.silent_slots.size();
            need(b.prime() && b.silent_slots.size()==size_before,"idempotent prime when output is queued");
        }
    } else if (s.route==Route::BatchViaPrime) {
        need(!b.batch() && b.failures==1,"batch stops at injected silence rejection");
        if (s.drain) b.complete(s.drain);
        (void)b.prime();
    }
    for (unsigned attempt=0; b.consumed<2*capacity; ++attempt) {
        need(attempt<5,"normal queue recovers");
        const auto rejected=b.failures;
        if (!b.batch() && b.failures!=rejected && attempt==0 && s.route==Route::Batch && s.drain) {
            const auto before=b.in_flight;
            const auto accepted=b.silent_slots;
            need(!b.batch(0) && b.in_flight==before && b.silent_slots==accepted,"zero input does not retry a partial prime");
            b.complete(s.drain);
        }
    }
    need(b.written==2 && b.checks==2*words && b.started && b.failures>=unsigned(!s.failure_slots.empty()),"two complete PCM packets");
    const bool slots_exact=b.silent_slots.size()==b.plan.silence &&
        [&]{for(unsigned n=0;n<b.plan.silence;++n) if (b.silent_slots[n]!=n) return false; return true;}();
    const bool passed=slots_exact && b.first==b.plan.silence && b.refills==s.expected_refills &&
        b.drops==s.batch_rejects*2*capacity && b.failures==s.failure_slots.size();
    samples+=b.checks;
    errors+=b.failures;
    mismatches+=!passed;
    std::printf("owned-audio-prime-case: %s planned=%u silence=%zu before_pcm=%u refused=%u consumed=%u "
                "dropped=%u refills=%u completed_prefix=%u pcm_words=%u exact=%u\n",
                s.name,b.plan.silence,b.silent_slots.size(),b.first,b.failures,b.consumed,b.drops,
                b.refills,b.played,b.checks,unsigned(passed));
}
void run() {
    const std::array cases{
        Scenario{"clean-32",false,false,Route::Batch,{},0,0,0},
        Scenario{"clean-8",true,false,Route::Batch,{},0,0,0},
        Scenario{"clean-explicit-prime",false,false,Route::RetryPrime,{},0,0,0},
        Scenario{"first",false,false,Route::Batch,{0},0,1,0},
        Scenario{"second",false,false,Route::Batch,{1},0,1,0},
        Scenario{"middle",false,false,Route::Batch,{4},0,1,0},
        Scenario{"last",false,false,Route::Batch,{7},0,1,0},
        Scenario{"first-twice",true,false,Route::Batch,{0,0},0,2,0},
        Scenario{"same-missing-twice",false,false,Route::Batch,{4,4},0,2,0},
        Scenario{"different-missing",false,false,Route::Batch,{1,7},0,2,0},
        Scenario{"prefix-completed-partly",false,false,Route::Batch,{4},2,1,0},
        Scenario{"prefix-completed-all",false,false,Route::Batch,{7},99,1,0},
        Scenario{"explicit-prime-to-batch",false,false,Route::ViaPrime,{1},0,0,0},
        Scenario{"explicit-prime-retry",false,false,Route::RetryPrime,{6,6},0,0,0},
        Scenario{"explicit-prime-drained",false,false,Route::ViaPrime,{2},99,0,0},
        Scenario{"batch-to-explicit-prime",true,false,Route::BatchViaPrime,{2},0,1,0},
        Scenario{"refill-partial",false,true,Route::Batch,{4},0,1,1},
        Scenario{"refill-prefix-drained",false,true,Route::Batch,{4},99,1,2}
    };
    unsigned mismatches=0,word_checks=0,errors=0;
    for (const auto& c:cases) test(c,mismatches,word_checks,errors);
    std::printf("owned-audio-prime-recovery: cases=%zu mismatches=%u rejected_writes=%u pcm_words=%u device=0\n",
                cases.size(),mismatches,errors,word_checks);
#ifdef IPA_AUDIO_PRIME_LEGACY_COMPARE
    need(mismatches>0,"baseline must exhibit ordinary partial prefill defect");
#else
    need(mismatches==0,"silence recovery comparison");
#endif
}
} // namespace owned_audio_prime_recovery

