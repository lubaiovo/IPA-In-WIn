#include "texture_sample_view_plan.h"
#include <array>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using ipa::texture_sample_view::Representation;
using ipa::texture_sample_view::ensure;
using ipa::texture_sample_view::mapping;
using Swizzle = std::array<UINT,4>;
void require(bool yes,const char* message) {if(!yes) throw std::runtime_error(message);}
std::uint32_t wire(Swizzle channels) {
    std::uint32_t bits=0;
    for(UINT i=0;i<4;++i) bits |= (channels[i]^(i+2)) << (8*i);
    return bits;
}
Swizzle extract(UINT packed) {
    return {packed&7,(packed>>3)&7,(packed>>6)&7,(packed>>9)&7};
}

unsigned truth_table() {
    constexpr std::array formats{Representation::Regular,Representation::StencilGreen,
                                 Representation::RedSrgb,Representation::AlphaOne,Representation::RedGreenSrgb};
    constexpr UINT table[5][6]{{4,5,0,1,2,3},{4,5,1,1,2,3},{4,5,0,4,4,5},{4,5,0,1,2,5},{4,5,0,1,4,5}};
    constexpr UINT defaults[]{0x1688,0x1689,0x1b20,0x1a88,0x1b08};
    constexpr UINT mixed[]{0x1153,0x1353,0x1165,0x1155,0x1165}; // independently: alpha, blue, one, red
    for (UINT i=0;i<formats.size();++i) {
        require(mapping(0,formats[i])==defaults[i],"identity encoding literal");
        require(mapping(0x07050707u,formats[i])==mixed[i],"independent input/output encoding literal");
    }
    unsigned rows=0;
    for(UINT kind=0;kind<formats.size();++kind)
        for(UINT a=0;a<6;++a) for(UINT b=0;b<6;++b) for(UINT c=0;c<6;++c) for(UINT d=0;d<6;++d) {
            const auto raw=mapping(wire({a,b,c,d}),formats[kind]);
            require((raw>>12)==1 && extract(raw)==Swizzle{table[kind][a],table[kind][b],table[kind][c],table[kind][d]},
                    "explicit table or D3D12 set bit mismatch");
            ++rows;
        }
    require(rows==6480,"all valid channel tuples for each ordinary representation");
    return rows;
}

struct FakeHeap {
    UINT mapping;
    bool complete=false;
};
struct Fixture {
    std::unique_ptr<FakeHeap> cache;
    std::string trace;
    UINT encoded=0;
    Representation mode=Representation::Regular;
    bool null_alloc=false,fail_alloc=false,fail_bind=false;
    void obtain() {
        ensure(cache,[&]{
            trace+='P';
            return mapping(encoded,mode);
        },[&]{
            trace+='A';
            require(!cache,"candidate must not be published at allocation");
            if (fail_alloc) throw std::runtime_error("fake allocation failure");
            return null_alloc ? std::unique_ptr<FakeHeap>{} : std::make_unique<FakeHeap>(FakeHeap{0,false});
        },[&](const auto& pending,UINT words) {
            trace+='B';
            require(!cache && !pending->complete,"cache changed before fake binding");
            if (fail_bind) throw std::runtime_error("fake bind failure");
            pending->mapping=words;
            pending->complete=true;
        });
    }
};
unsigned reject_metadata() {
    unsigned attempts=0;
    for(UINT i=0;i<4;++i) for(UINT invalid : {6u,7u,127u,255u}) {
        Swizzle request{2,3,4,5};
        request[i]=invalid;
        Fixture f;
        f.encoded=wire(request);
        bool caught=false;
        try {f.obtain();}
        catch (const std::invalid_argument&) {caught=true;}
        require(caught && f.trace=="P" && !f.cache,"metadata is checked without any fake heap");
        caught=false;
        try {f.obtain();}
        catch (const std::invalid_argument&) {caught=true;}
        require(caught && f.trace=="PP" && !f.cache,"an invalid repeat must not become a fake cache hit");
        ++attempts;
    }
    return attempts;
}
void transactions() {
    Fixture f;
    f.encoded=wire({5,3,2,0});
    f.mode=Representation::RedSrgb;
    for(const auto& mask:std::array{std::array{true,false,false},std::array{false,true,false},std::array{false,false,true}}) {
        f.fail_alloc=mask[0]; f.null_alloc=mask[1]; f.fail_bind=mask[2];
        f.trace.clear();
        bool caught=false;
        try {f.obtain();}
        catch(const std::runtime_error&) {caught=true;}
        require(caught && !f.cache && f.trace==(f.fail_bind?"PAB":"PA"),"failed local work must not publish");
    }
    f.fail_bind=f.fail_alloc=f.null_alloc=false;
    f.trace.clear();f.obtain();
    require(f.trace=="PAB" && f.cache && f.cache->complete && extract(f.cache->mapping)==Swizzle{5,4,0,4},
            "corrected retry publishes exactly one complete descriptor model");
    const auto* identity=f.cache.get();
    f.trace.clear();
    f.encoded=wire({255,0,0,0}); // fake subsequent caller goes through the already-published path
    f.obtain();
    require(f.trace.empty() && f.cache.get()==identity,"warm cache returns prior identity without touching callbacks");
}
} // namespace

int main() {
    try {
        const auto valid=truth_table(),invalid=reject_metadata();
        transactions();
        std::printf("texture-sample-view-cpu: mappings=%u invalid_metadata=%u failed_local_stages=3 retry=1 warm_cache=1\n",valid,invalid);
        std::puts("texture-sample-view-cpu: generated channel tuples and fake heap callbacks only; no real descriptor heap, GPU or app");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"texture-sample-view-cpu: %s\n",e.what()); return 1;
    }
}
