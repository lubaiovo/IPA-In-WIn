// An owned byte-buffer experiment, not a live capture benchmark.
#include "frame_capture_rows.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using Plan=ipa::PackedCaptureRows;
using Copy=void (*)(const Plan&,std::uint8_t*,const std::uint8_t*,std::size_t,std::size_t);
using Clock=std::chrono::steady_clock;

__declspec(noinline) void current(const Plan& plan,std::uint8_t* dest,const std::uint8_t* source,
                                  std::size_t,std::size_t) {
    plan.copy_to(dest,source);
}
__declspec(noinline) void candidate(const Plan& plan,std::uint8_t* dest,const std::uint8_t* source,
                                    std::size_t active,std::size_t pitch) {
    if (active==pitch) std::memcpy(dest,source,plan.packed_bytes());
    else plan.copy_to(dest,source);
}

void require(bool condition,const char* detail) {
    if (!condition) throw std::runtime_error(detail);
}

struct Shape {
    const char* name;
    unsigned w,h,pitch,ring,iterations;
    unsigned bpp=4;
    std::size_t active() const { return std::size_t(w)*bpp; }
    std::size_t bytes() const { return (h-1u)*pitch+active(); }
};

Bytes generate(const Shape& s,unsigned phase) {
    Bytes bytes(s.bytes(),0xe7);
    std::uint32_t state=0x123a829du+phase;
    for (unsigned row=0;row<s.h;++row) for (std::size_t at=0;at<s.active();++at) {
        state^=state<<13; state^=state>>17; state^=state<<5;
        bytes[row*s.pitch+at]=std::uint8_t(state>>24);
    }
    return bytes;
}

void expect_exact(const Shape& s) {
    const auto input=generate(s,0);
    Bytes wanted;
    for (unsigned row=0;row<s.h;++row)
        wanted.insert(wanted.end(),input.begin()+row*s.pitch,input.begin()+row*s.pitch+s.active());
    const auto plan=Plan::checked(s.w,s.h,s.bpp,s.pitch,input.size());
    Bytes old(plan.packed_bytes()+2,0x39), next=old;
    current(plan,old.data()+1,input.data(),s.active(),s.pitch);
    candidate(plan,next.data()+1,input.data(),s.active(),s.pitch);
    require(old==next && next.front()==0x39 && next.back()==0x39 &&
            std::equal(wanted.begin(),wanted.end(),next.begin()+1) &&
            input==generate(s,0),"candidate changed bytes, source or guards");
}

double sample(const Shape& shape,Copy copy,const Plan& plan,const std::vector<Bytes>& frames,Bytes& out) {
    const auto first=Clock::now();
    for (unsigned i=0;i<shape.iterations;++i) {
        copy(plan,out.data()+1,frames[i%frames.size()].data(),shape.active(),shape.pitch);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    return std::chrono::duration<double,std::nano>(Clock::now()-first).count()/shape.iterations;
}

constexpr std::size_t pairs=41;
double median(std::array<double,pairs> values) {
    std::sort(values.begin(),values.end());
    return values[values.size()/2];
}

void benchmark(const Shape& shape) {
    std::vector<Bytes> frames;
    for (unsigned i=0;i<shape.ring;++i) frames.push_back(generate(shape,i));
    const auto plan=Plan::checked(shape.w,shape.h,shape.bpp,shape.pitch,frames.front().size());
    Bytes out(plan.packed_bytes()+2,0x39);
    (void)sample(shape,current,plan,frames,out);
    (void)sample(shape,candidate,plan,frames,out);
    std::array<double,pairs> prior{},after{},ratio{};
    unsigned wins=0;
    for (std::size_t i=0;i<pairs;++i) {
        if (i%2==0) {
            prior[i]=sample(shape,current,plan,frames,out); after[i]=sample(shape,candidate,plan,frames,out);
        } else {
            after[i]=sample(shape,candidate,plan,frames,out); prior[i]=sample(shape,current,plan,frames,out);
        }
        require(prior[i]>0 && after[i]>0,"clock did not advance");
        ratio[i]=after[i]/prior[i];
        wins+=ratio[i]<1;
    }
    require(out.front()==0x39 && out.back()==0x39,"benchmark corrupted guards");
    std::printf("capture-row-bench: case=%s ring=%u pairs=%zu old_ns=%.3f new_ns=%.3f median_ratio=%.5f wins=%u\n",
                shape.name,shape.ring,pairs,median(prior),median(after),median(ratio),wins);
    for (std::size_t i=0;i<pairs;++i)
        std::printf("capture-row-sample: case=%s pair=%zu old_ns=%.3f new_ns=%.3f\n",
                    shape.name,i,prior[i],after[i]);
}
} // namespace

int main() {
    try {
        constexpr std::array<Shape,5> workloads{{
            {"small-packed",128,129,512,1,160},
            {"1080-packed",1920,1080,7680,1,24},
            {"1080-rotating-packed",1920,1080,7680,3,24},
            {"1080-padded",1919,1080,7680,1,24},
            {"2160-packed",3840,2160,15360,1,8}
        }};
        expect_exact({"one-row",16,1,256,1,1});
        expect_exact({"packed-odd",64,5,256,1,1});
        expect_exact({"padded-no-tail",63,5,256,1,1});
        expect_exact({"fp16-contiguous-bytes",32,3,256,1,1,8});
        for (const auto& w:workloads) if (w.w!=3840) expect_exact(w);
        std::puts("capture-row-bench: owned_correctness=8 candidate_only=1 no_device_or_fps=1");
        for (const auto& w:workloads) benchmark(w);
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"capture-row-bench: %s\n",e.what());
        return 1;
    }
}
