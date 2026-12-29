// Owned RGBA values only. Compare exact CPU bounds before any timing.
#include "owned_overlay_sse2_zero_block_candidate.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using View=std::span<const std::uint8_t>;
using Fn=D3D12_RECT(*)(View,UINT,UINT);
inline constexpr unsigned samples=48;
std::uint64_t volatile observed=0;

__declspec(noinline) D3D12_RECT baseline(View v,UINT w,UINT h) {
    return ipa::overlay_upload::bitmap_bounds(v,w,h);
}
__declspec(noinline) D3D12_RECT candidate(View v,UINT w,UINT h) {
    return owned_overlay_sse2::blockwise(v,w,h);
}
bool equal(D3D12_RECT a,D3D12_RECT b) {
    return a.left==b.left&&a.top==b.top&&a.right==b.right&&a.bottom==b.bottom;
}
void require(bool test,const char* reason) {
    if (!test) throw std::runtime_error(reason);
}

// Independent per-pixel geometry: left is left-anchored; the right bound
// includes both seed rows' first left-grid block ends and the global right grid.
D3D12_RECT oracle(View data,LONG w,LONG h) {
    LONG xmin=w,xmax=-1,top=h,bottom=-1,top_min=w,bottom_min=w;
    for (LONG y=0;y<h;++y) {
        LONG row_min=w,row_max=-1;
        for (LONG x=0;x<w;++x) {
            const auto pix=std::size_t(4)*(std::size_t(y)*w+x);
            if (data[pix]||data[pix+1]||data[pix+2]||data[pix+3]) {
                row_min=(std::min)(row_min,x);
                row_max=x;
            }
        }
        if (row_max<0) continue;
        if (top==h) {top=y;top_min=row_min;}
        bottom=y;bottom_min=row_min;
        xmin=(std::min)(xmin,row_min);
        xmax=(std::max)(xmax,row_max);
    }
    if (bottom<0) return {};
    const auto first_block_end=[&](LONG x){return (std::min)(w,16*(x/16+1));};
    const LONG right=(std::max)({first_block_end(top_min),first_block_end(bottom_min),w-16*((w-1-xmax)/16)});
    return {(std::max)(0L,16*(xmin/16)-1),(std::max)(0L,top-1),(std::min)(w,right+1),(std::min)(h,bottom+2)};
}

void compare(View data,UINT w,UINT h) {
    const auto want=oracle(data,LONG(w),LONG(h));
    const auto a=baseline(data,w,h),b=candidate(data,w,h);
    if (!equal(a,want)||!equal(a,b)) {
        std::fprintf(stderr,"exact mismatch %ux%u oracle=%ld,%ld,%ld,%ld old=%ld,%ld,%ld,%ld new=%ld,%ld,%ld,%ld\n",
                     w,h,want.left,want.top,want.right,want.bottom,a.left,a.top,a.right,a.bottom,b.left,b.top,b.right,b.bottom);
        throw std::runtime_error("exact rectangle gate failed");
    }
}
void set_byte(std::span<std::uint8_t> data,UINT w,UINT x,UINT y,unsigned channel) {
    data[std::size_t(4)*(std::size_t(y)*w+x)+channel]=static_cast<std::uint8_t>(channel+1);
}
std::uint32_t next(std::uint32_t& rng) {
    rng^=rng<<13; rng^=rng>>17; rng^=rng<<5; return rng;
}
void correctness() {
    unsigned small_cases=0,margins=0;
    std::uint32_t rng=0x56e7259du;
    for (UINT w=1;w<=81;++w) for (UINT h=1;h<=24;++h) for (unsigned k=0;k<7;++k) {
        const auto bytes=std::size_t(4)*w*h;
        const auto skew=unsigned((w*3+h*7+k)%32);
        Bytes guarded(bytes+33,0xDD);
        std::span<std::uint8_t> data(guarded.data()+skew,bytes);
        std::fill(data.begin(),data.end(),k==5 ? 0x71 : 0);
        if (k==1) set_byte(data,w,(w-1)/2,(h-1)/2,0);
        if (k==2) set_byte(data,w,w-1,h-1,3);
        if (k==3) {
            set_byte(data,w,w-1,0,1);
            set_byte(data,w,0,h-1,2);
        }
        if (k==4 || k==6) for (unsigned i=0;i<11;++i) {
            const auto x=next(rng)%w,y=next(rng)%h;
            set_byte(data,w,x,k==6 ? h/2 : y,i%4);
        }
        const auto before=guarded;
        compare(data,w,h);
        require(guarded==before,"coverage wrote source or guard");
        ++small_cases;
    }
    for (const UINT w:{17,33,37,65,257,1025,2049,4097,8192,8193}) {
        constexpr UINT h=71;
        for (const UINT y:{0,1,2,3,15,16,17,18,31,32,33,34}) {
            Bytes data(std::size_t(4)*w*h);
            set_byte(data,w,w/3,y,0);
            set_byte(data,w,w-1-w/4,h-1-y,2);
            compare(data,w,h);
            ++margins;
        }
    }
    const Bytes bad{5};
    unsigned invalid=0;
    for (const auto fn:{baseline,candidate}) {
        for (const UINT w:{0,100,8193,16385}) try {(void)fn(bad,w,31);}
        catch (const std::invalid_argument&) { ++invalid; }
        require(equal(fn({},16384,16384),{}),"empty metadata behavior changed");
    }
    require(small_cases==13608 && margins==120 && invalid==8,"exact case count mismatch");
    std::printf("sse2-block-exact,small=%u,band_edges=%u,invalid=%u,device=0\n",small_cases,margins,invalid);
}

enum class Pattern { clear,bars,sparse,dense,short_band,tiny,opposite,odd_narrow };
struct Workload { const char* name; UINT w,h; Pattern p; unsigned batch; };
constexpr Workload workloads[]{
    {"zero4k",3840,2160,Pattern::clear,1},
    {"long_bars",1937,1080,Pattern::bars,1},
    {"sparse",853,479,Pattern::sparse,2},
    {"dense",1280,721,Pattern::dense,192},
    {"short_bands",1921,1081,Pattern::short_band,12},
    {"tiny_odd",37,5,Pattern::tiny,192},
    {"opposite_edge",3841,1081,Pattern::opposite,48},
    {"odd_narrow",65,21,Pattern::odd_narrow,96},
};

Bytes build(const Workload& v) {
    const auto pitch=std::size_t(v.w)*4;
    Bytes data(pitch*v.h);
    const auto w=v.w,h=v.h;
    switch(v.p) {
        case Pattern::clear: break;
        case Pattern::bars:
            for (UINT y=h/3;y<h-h/3;++y)
                for (UINT x=w/9;x<w-w/9;++x) set_byte(data,w,x,y,3);
            break;
        case Pattern::sparse:
            set_byte(data,w,w/2,h/2,0); set_byte(data,w,w/2+11,h/2+29,3);
            break;
        case Pattern::dense:
            std::fill(data.begin(),data.end(),0x6D);
            break;
        case Pattern::short_band:
            std::fill(data.begin()+2*pitch,data.end()-2*pitch,0x6D);
            break;
        case Pattern::tiny:
            set_byte(data,w,5,2,3);
            break;
        case Pattern::opposite:
            set_byte(data,w,0,0,2); set_byte(data,w,w-1,h-1,0);
            break;
        case Pattern::odd_narrow:
            set_byte(data,w,0,4,2); set_byte(data,w,64,17,0);
            break;
    }
    return data;
}

__declspec(noinline) double time(Fn fn,const std::vector<Bytes>& banks,const Workload& v,
                               bool stream,unsigned start) {
    using Clock=std::chrono::steady_clock;
    std::uint64_t hash=0x795b8aba9c2d7a17ULL;
    const auto before=Clock::now();
    for (unsigned pass=0;pass<v.batch;++pass) {
        const auto index=stream ? (start+pass)%banks.size() : 0;
        const auto r=fn(banks[index],v.w,v.h);
        hash=std::rotl(hash,7) ^
             (std::uint64_t(r.left) | (std::uint64_t(r.top)<<16) |
              (std::uint64_t(r.right)<<32) | (std::uint64_t(r.bottom)<<48));
    }
    const auto after=Clock::now();
    observed=hash;
    return std::chrono::duration<double,std::nano>(after-before).count()/v.batch;
}
void exact_lanes() {
    unsigned checks=0;
    for(unsigned offset=0; offset<32; ++offset) {
        std::array<std::uint8_t,97> data{};
        auto* in=data.data()+offset+1;
        in[-1]=0xe3; in[64]=0x5c; // nonzero values immediately outside the 64 active bytes
        require(!owned_overlay_sse2::nonzero64(in),"empty block adjacent sentinel affected result");
        ++checks;
        for(unsigned lane=0; lane<64; ++lane) {
            in[lane]=std::uint8_t((lane+offset)%255+1);
            require(owned_overlay_sse2::nonzero64(in),"single nonzero byte missed");
            in[lane]=0;
            ++checks;
        }
    }
    require(checks==2080,"zero-block coverage");
    std::array<std::uint8_t,37*5*4> fixture{};
    const auto set=[&](unsigned x,unsigned y){fixture[4*(37*y+x)]=1;};
    set(4,1); set(16,2); set(4,3);
    compare(fixture,37,5);
    require(equal(candidate(fixture,37,5),{0,0,22,5}),"odd width, internal right anchor");
    fixture={};
    set(16,1); set(4,3);
    compare(fixture,37,5);
    require(equal(candidate(fixture,37,5),{0,0,33,5}),"odd width, first nonempty row seed");
    std::array<std::uint8_t,17*5*4> tail{};
    tail[4*17*2]=1;
    compare(tail,17,5);
    require(equal(candidate(tail,17,5),{0,1,17,4}),"short block may not read into next row");
    std::printf("sse2-block-lanes,exact_checks=%u,shape_anchors=3,device=0\n",checks);
}

void timing(unsigned round) {
    for (const auto& v:workloads) {
        auto first=build(v);
        compare(first,v.w,v.h);
        constexpr std::size_t target_pool_bytes=96*1024*1024;
        // Two logically identical but address-disjoint pools. For the large
        // target patterns each pool is at least 96 MiB before measured reads.
        const auto slots=v.p==Pattern::clear || v.p==Pattern::bars
            ? (std::max)(std::size_t(3),(target_pool_bytes+first.size()-1)/first.size()) : 3;
        const std::array<std::vector<Bytes>,2> pools{
            std::vector<Bytes>(slots,first),std::vector<Bytes>(slots,first)};
        require(pools[0].data()!=pools[1].data() &&
                pools[0][0].data()!=pools[1][0].data(),"address disjointness");
        for (bool stream:{false,true}) {
            std::printf("buffers,%u,%s,%s,%zu,%zu\n",round,v.name,stream?"rotate":"reused",
                        slots,first.size());
            for (unsigned i=0;i<8;++i) {
                (void)time(baseline,pools[i%2],v,stream,i);
                (void)time(candidate,pools[1-i%2],v,stream,i);
            }
            for (const bool control : {false,true}) for (unsigned i=0;i<samples;++i) {
                const bool a_first=(i+round)%2==1;
                const unsigned a_pool=(i/2+round)%2;
                const unsigned b_pool=1-a_pool;
                double a=0,b=0;
                if (a_first) {
                    a=time(baseline,pools[a_pool],v,stream,i);
                    b=time(control?baseline:candidate,pools[b_pool],v,stream,i);
                } else {
                    b=time(control?baseline:candidate,pools[b_pool],v,stream,i);
                    a=time(baseline,pools[a_pool],v,stream,i);
                }
                require(a>0 && b>0,"timing sample not positive");
                std::printf("%s,%u,%s,%s,%u,%s,%u,%.3f,%.3f\n",control?"aa":"pair",round,v.name,
                            stream?"rotate":"reused",i,a_first?"AB":"BA",a_pool,a,b);
            }
        }
    }
}
}
int main(int argc,char** argv) {
    try {
        require(argc==2 && (std::string_view(argv[1])=="1"||std::string_view(argv[1])=="2"),"expected fixed round 1 or 2");
        correctness();
        exact_lanes();
        timing(static_cast<unsigned>(argv[1][0]-'0'));
        std::puts("sse2-block-finished,workloads=8,modes=2,pairs_per_mode=48,aa_per_mode=48,no_frame_or_gpu=1");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"sse2-block-cpu failed: %s\n",e.what());
        return 1;
    }
}
