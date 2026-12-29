#include "owned_disjoint_bitmap_candidate.h"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <stdexcept>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using U=unsigned;
using Rect=D3D12_RECT;
namespace upload = ipa::overlay_upload;
namespace split = owned_bitmap_split;
struct Spec { const char* name; U w,h,x0,y0,x1,y1,batch; bool two; };
constexpr Spec specs[]{
    {"wide_jump",1921,1081,20,110,1890,820,1,true},
    {"portrait_jump",1080,1920,12,55,995,1810,1,true},
    {"odd_stripe",1025,32,4,6,1008,6,96,true},
    {"same_small",65,21,4,3,4,3,512,false},
    {"overlap",257,33,70,7,76,8,512,false},
    {"weak_gap",129,9,0,1,128,7,256,false}
};
struct Tested {
    const Spec& spec;
    Rect previous,next;
    std::size_t row,pitch,buffer_bytes;
    Bytes source;
};
void need(bool yes,const char* msg) { if(!yes) throw std::runtime_error(msg); }
Tested make(const Spec& s) {
    const std::size_t row=std::size_t(s.w)*4, pitch=(row+255)/256*256;
    Bytes old(row*s.h), now(row*s.h);
    old[std::size_t(s.y0)*row+4*s.x0]=0xb9;
    now[std::size_t(s.y1)*row+4*s.x1+2]=0x71;
    return {s,upload::bitmap_bounds(old,s.w,s.h),upload::bitmap_bounds(now,s.w,s.h),
            row,pitch,(s.h-1)*pitch+row,std::move(now)};
}

using Copy = std::uint64_t(*)(const Tested&,std::uint8_t*,const std::uint8_t*);
__declspec(noinline) std::uint64_t baseline(const Tested& q,std::uint8_t* dst,const std::uint8_t* src) {
    const auto region=upload::plan_bitmap(q.spec.w,q.spec.h,q.previous,q.next,false);
    upload::copy_rows(dst,q.pitch,src,q.row,region);
    return split::bytes(region.dirty);
}
__declspec(noinline) std::uint64_t candidate(const Tested& q,std::uint8_t* dst,const std::uint8_t* src) {
    const auto plan=split::choose(q.spec.w,q.spec.h,q.previous,q.next,false);
    const auto first=upload::plan_bitmap(q.spec.w,q.spec.h,plan.rects[0],plan.rects[0],false);
    std::optional<upload::Plan> second;
    if (plan.count==2)
        second.emplace(upload::plan_bitmap(q.spec.w,q.spec.h,plan.rects[1],plan.rects[1],false));
    upload::copy_rows(dst,q.pitch,src,q.row,first);
    if (second) upload::copy_rows(dst,q.pitch,src,q.row,*second);
    return plan.bytes;
}
bool inside(Rect r,U x,U y) {
    return LONG(x)>=r.left && LONG(x)<r.right && LONG(y)>=r.top && LONG(y)<r.bottom;
}
void exact(const Tested& t) {
    constexpr std::uint8_t sentinel=0xab;
    const auto& s=t.spec;
    Bytes a(t.buffer_bytes+2,sentinel), b(t.buffer_bytes+2,sentinel);
    const auto old=upload::plan_bitmap(s.w,s.h,t.previous,t.next,false);
    const auto next=split::choose(s.w,s.h,t.previous,t.next,false);
    need((next.count==2)==s.two,"predeclared target eligibility changed");
    need(baseline(t,a.data()+1,t.source.data())==next.baseline_bytes &&
         candidate(t,b.data()+1,t.source.data())==next.bytes,"active byte counts");
    for(U y=0;y<s.h;++y) for(U x=0;x<s.w;++x) for(U c=0;c<4;++c) {
        const auto i=std::size_t(y)*t.pitch+4*x+c+1;
        const auto src=t.source[std::size_t(y)*t.row+4*x+c];
        const bool would_write=inside(next.rects[0],x,y)||(next.count==2&&inside(next.rects[1],x,y));
        need(a[i]==(inside(old.dirty,x,y)?src:sentinel) && b[i]==(would_write?src:sentinel),
             "legacy/new exact write masks and values");
    }
    for(U y=0;y+1<s.h;++y) for(std::size_t k=t.row;k<t.pitch;++k)
        need(a[std::size_t(y)*t.pitch+k+1]==sentinel && b[std::size_t(y)*t.pitch+k+1]==sentinel,"stride padding altered");
    need(a.front()==sentinel && a.back()==sentinel && b.front()==sentinel && b.back()==sentinel,"tight mapped buffer guards");
    std::printf("exact,%s,%u,%llu,%llu\n",s.name,next.count,
        static_cast<unsigned long long>(next.baseline_bytes),static_cast<unsigned long long>(next.bytes));
}

struct Slot { Bytes src, dst; };
using Pool = std::vector<Slot>;
volatile std::uint64_t observed;
__declspec(noinline) double sample(Copy fn,const Tested& t,Pool& pool,bool rotate,U prior) {
    using Clock = std::chrono::steady_clock;
    std::uint64_t witness=0;
    const auto begin=Clock::now();
    for(U i=0;i<t.spec.batch;++i) {
        auto& slot=pool[rotate?(i+prior)%pool.size():0];
        witness=std::rotl(witness,7)^fn(t,slot.dst.data()+1,slot.src.data());
    }
    const auto end=Clock::now();
    observed=witness;
    return std::chrono::duration<double,std::nano>(end-begin).count()/t.spec.batch;
}
void time(const Tested& t,U r) {
    std::array<Pool,2> pools;
    constexpr U slots=4;
    for(auto& pool:pools) for(U k=0;k<slots;++k) pool.push_back({t.source,Bytes(t.buffer_bytes+2,0xab)});
    for (U i=0;i<slots;++i)
        need(pools[0][i].src.data()!=pools[1][i].src.data() && pools[0][i].dst.data()!=pools[1][i].dst.data(),
             "address separation");
    for(const bool rotate : {false,true}) {
        const auto mode=rotate?"rotate":"reused";
        std::printf("buffers,%u,%s,%s,%u,%zu,%zu\n",r,t.spec.name,mode,slots,t.source.size(),t.buffer_bytes);
        for (U k=0;k<8;++k) {
            (void)sample(baseline,t,pools[k%2],rotate,k);
            (void)sample(candidate,t,pools[1-k%2],rotate,k);
        }
        for (U i=0;i<48;++i) for (bool same : {false,true}) {
            const bool first=(i+r+U(same))%2==1;
            const U bank=(i/2+r+U(same))%2;
            const auto rhs=same?baseline:candidate;
            double a,b;
            if(first) {
                a=sample(baseline,t,pools[bank],rotate,i);
                b=sample(rhs,t,pools[1-bank],rotate,i);
            } else {
                b=sample(rhs,t,pools[1-bank],rotate,i);
                a=sample(baseline,t,pools[bank],rotate,i);
            }
            need(a>0 && b>0,"nonpositive timing");
            std::printf("%s,%u,%s,%s,%u,%s,%u,%.4f,%.4f\n",same?"aa":"pair",r,t.spec.name,mode,
                        i,first?"AB":"BA",bank,a,b);
        }
    }
}
} // namespace

int main(int argc,char** argv) {
    try {
        need(argc==2 && (std::string_view(argv[1])=="1" || std::string_view(argv[1])=="2"),"two fixed rounds only");
        const auto r=U(argv[1][0]-'0');
        for (const auto& s : specs) {
            const auto q=make(s);
            exact(q);
            time(q,r);
        }
        std::puts("bitmap-copy-AB-finished,workloads=6,modes=2,ab=48,aa=48,no_renderer=1");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"bitmap-copy-AB: %s\n",e.what()); return 1;
    }
}
