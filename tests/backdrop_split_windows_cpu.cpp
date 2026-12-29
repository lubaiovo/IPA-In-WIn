// Different rectangles for source/reduce/H/V, only in this owned model.
#include "owned_backdrop_sampler.h"

namespace {
using namespace owned_backdrop_sampler;
D3D12_RECT combine(D3D12_RECT a,D3D12_RECT b) {
    return {(std::min)(a.left,b.left),(std::min)(a.top,b.top),(std::max)(a.right,b.right),(std::max)(a.bottom,b.bottom)};
}
D3D12_RECT padded(D3D12_RECT r,LONG dx,LONG dy,LONG w,LONG h) {
    return {(std::max)(0L,r.left-dx),(std::max)(0L,r.top-dy),(std::min)(w,r.right+dx),(std::min)(h,r.bottom+dy)};
}
bool contains(D3D12_RECT whole,D3D12_RECT r) {
    return whole.left<=r.left&&whole.top<=r.top&&whole.right>=r.right&&whole.bottom>=r.bottom;
}
D3D12_RECT final_hull(D3D12_RECT panel,LONG sw,LONG sh,LONG f) {
    const auto first=[&](LONG a){return (a+0.5)/f-0.5;};
    const auto last=[&](LONG a){return (a-0.5)/f-0.5;};
    return {std::clamp(LONG(std::floor(first(panel.left))),0L,sw-1),
            std::clamp(LONG(std::floor(first(panel.top))),0L,sh-1),
            std::clamp(LONG(std::ceil(last(panel.right)))+1,1L,sw),
            std::clamp(LONG(std::ceil(last(panel.bottom)))+1,1L,sh)};
}
D3D12_RECT tiles(D3D12_RECT r,LONG w,LONG h,LONG f) {
    return {r.left*f,r.top*f,(std::min)(w,r.right*f),(std::min)(h,r.bottom*f)};
}
Passes split(D3D12_RECT panel,LONG w,LONG h,LONG f,Kernel kx,Kernel ky) {
    const LONG sw=(w+f-1)/f,sh=(h+f-1)/f;
    const auto vertical=padded(final_hull(panel,sw,sh,f),1,1,sw,sh);
    const auto horiz=padded(vertical,1,support(ky)+1,sw,sh);
    const auto reduce=padded(horiz,support(kx)+1,1,sw,sh);
    const auto source=combine(panel,padded(tiles(reduce,w,h,f),f>1?1:0,f>1?1:0,w,h));
    return {source,reduce,horiz,vertical};
}

// Independently enumerate the actual weighted reads, including intermediate
// pixels we chose to write outside the final panel dependencies.
Span axis_reads(LONG lo,LONG hi,LONG dim,const auto& coordinates) {
    Span s{dim,0};
    for (LONG x=lo;x<hi;++x) coordinates(x,[&](double v) {
        const auto t=linear_indices(v,dim);
        s.lo=(std::min)(s.lo,t.lo);
        s.hi=(std::max)(s.hi,(t.weight>0?t.hi:t.lo)+1);
    });
    require(s.lo<s.hi,"empty sampling dependence");
    return s;
}
bool all_reads_fresh(Passes p,D3D12_RECT panel,LONG w,LONG h,LONG f,Kernel kx,Kernel ky) {
    const LONG sw=(w+f-1)/f,sh=(h+f-1)/f;
    const auto compose=[&](LONG i,const auto& emit){emit((i+0.5)/f);};
    const auto fx=axis_reads(panel.left,panel.right,sw,compose);
    const auto fy=axis_reads(panel.top,panel.bottom,sh,compose);
    const auto blur_reads=[](Kernel k,LONG i,const auto& emit){
        for (const auto& row:k.taps) for (unsigned j:{0,2}) if (row[j+1]>0.f) {
            emit(i+0.5-double(row[j]));emit(i+0.5+double(row[j]));
        }
    };
    const auto vy=axis_reads(p.vertical.top,p.vertical.bottom,sh,[&](LONG i,const auto& emit){blur_reads(ky,i,emit);});
    const auto hx=axis_reads(p.horizontal.left,p.horizontal.right,sw,[&](LONG i,const auto& emit){blur_reads(kx,i,emit);});
    return contains(p.source,panel) && contains(p.vertical,{fx.lo,fy.lo,fx.hi,fy.hi}) &&
           contains(p.horizontal,{p.vertical.left,vy.lo,p.vertical.right,vy.hi}) &&
           (f>1 ? contains(p.reduce,{hx.lo,p.horizontal.top,hx.hi,p.horizontal.bottom}) &&
                  contains(p.source,tiles(p.reduce,w,h,f))
                : contains(p.source,{hx.lo,p.horizontal.top,hx.hi,p.horizontal.bottom}));
}
std::uint64_t weighted_work(Passes p,LONG f) {
    return std::uint64_t(area(p.source))+16ull*(area(p.horizontal)+area(p.vertical))+
        (f>1?std::uint64_t((f/2)*(f/2))*area(p.reduce):0ull);
}

struct Case { LONG w,h,f; D3D12_RECT panel; float sx,sy; bool typical; };
constexpr Case cases[]{
 {73,59,1,{31,26,35,29},2.6f,1.7f,false},
 {95,77,2,{44,33,53,41},4.2f,2.1f,true},
 {111,99,4,{54,47,59,57},9.1f,5.8f,true},
 {127,85,8,{34,39,41,44},23.75f,7.3f,true},
 {127,85,16,{77,49,89,56},40.f,4.f,true},
 {321,197,64,{159,47,201,95},135.f,16.f,true},
 {37,23,4,{27,5,35,12},0.f,9.f,false},
 {37,23,1,{0,19,4,23},0.f,0.f,false},
 {69,61,1,{64,1,69,9},3.9f,0.02f,false},
 {1,17,1,{0,6,1,11},0.5f,2.f,false},
 {17,1,2,{11,0,16,1},4.f,0.f,false},
 {65,33,2,{64,28,65,33},4.5f,3.f,false},
 {19,13,4,{17,11,19,13},11.f,0.f,false},
 {193,121,4,{1,1,192,120},9.3f,7.f,true},
 {193,121,4,{80,49,86,54},9.3f,7.f,false},
 {128,73,8,{0,30,126,39},2.f,27.f,true},
 {511,261,16,{157,136,197,165},56.f,23.f,true},
 {65,65,64,{63,61,65,65},127.f,137.f,false},
};
void measure() {
    unsigned ix=0,pixels=0,exact=0,strict_legacy_misses=0,gain=0,regress=0,blanket_improved=0;
    double worst=0,near_full=0,sparse=0;
    for (auto c:cases) {
        ++ix;
        LONG expected=1;while (expected<64&&(std::max)(c.sx,c.sy)>=4.f*expected) expected*=2;
        require(expected==c.f,"fixture does not match legacy factor");
        const LONG sw=(c.w+c.f-1)/c.f,sh=(c.h+c.f-1)/c.f;
        const auto kx=taps(c.sx,UINT(c.f)),ky=taps(c.sy,UINT(c.f));
        const Regions full{{0,0,c.w,c.h},{0,0,sw,sh}};
        const auto old_roi=plan(UINT(c.w),UINT(c.h),c.panel,c.sx,c.sy,UINT(c.f));
        const auto legacy=common(old_roi);
        const auto candidate=split(c.panel,c.w,c.h,c.f,kx,ky);
        require(contains(full.source,candidate.source)&&contains(full.reduced,candidate.reduce)&&
                contains(full.reduced,candidate.horizontal)&&contains(full.reduced,candidate.vertical),"candidate window outside logical dimensions");
        require(all_reads_fresh(candidate,c.panel,c.w,c.h,c.f,kx,ky),"candidate intermediate dependency missed");
        if (!all_reads_fresh(legacy,c.panel,c.w,c.h,c.f,kx,ky)) ++strict_legacy_misses;
        Image base(c.w,c.h,0);
        for (LONG y=0;y<c.h;++y) for (LONG x=0;x<c.w;++x)
            base.at(x,y)=double((x*17+y*33+(x*y)%23)%193)/193;
        const auto whole=visible(base,full,c.panel,kx,ky,c.f,.125);
        for (const double history:{.125,.875}) {
            const auto v=visible_passes(base,candidate,c.panel,kx,ky,c.f,history,true);
            require(bits_equal(v,whole),"candidate diverged from full owned reference");
            ++exact;
        }
        if (ix==1) {
            auto missing=candidate;
            --missing.vertical.right;
            missing.vertical.right=(std::min)(missing.vertical.right,c.panel.right-1);
            require(!all_reads_fresh(missing,c.panel,c.w,c.h,c.f,kx,ky) &&
                    !bits_equal(visible_passes(base,missing,c.panel,kx,ky,c.f,.875,true),whole),
                    "sensitivity control did not detect a needed unwritten V column");
        }
        pixels+=static_cast<unsigned>(whole.size());
        const auto old_work=weighted_work(legacy,c.f),new_work=weighted_work(candidate,c.f);
        const auto blanket=weighted_work(common(closure_candidate(old_roi,c.w,c.h,c.panel,c.f,kx,ky)),c.f);
        const auto full_work=weighted_work(common(full),c.f);
        if (ix<=3 && new_work<blanket) ++blanket_improved;
        require(new_work<=full_work,"bounded split exceeds full-frame work");
        const auto ratio=double(new_work)/old_work;
        worst=(std::max)(worst,ratio);
        if (ratio> (c.typical?1.15:1.25)) ++regress;
        if (ratio<=.85) ++gain;
        if (ix==14) near_full=ratio;
        if (ix==15) sparse=double(new_work)/weighted_work(common(full),c.f);
        std::printf("backdrop-split-case: id=%u work_old=%llu work_blanket=%llu work_new=%llu work_full=%llu ratio=%.9g source=%ld reduce=%ld horizontal=%ld vertical=%ld\n",ix,
                    static_cast<unsigned long long>(old_work),static_cast<unsigned long long>(blanket),static_cast<unsigned long long>(new_work),static_cast<unsigned long long>(full_work),ratio,
                    area(candidate.source),c.f>1?area(candidate.reduce):0L,area(candidate.horizontal),area(candidate.vertical));
    }
    require(ix==18 && exact==36 && strict_legacy_misses>0 && near_full>0 && sparse>0,"stage cases missing");
    const bool work_model=regress==0 && gain>=6 && blanket_improved==3 && near_full<=1.02 && sparse<=.5;
    std::printf("backdrop-split-cpu: panels=%u pixels=%u histories_exact=%u strict_old_edge_reads=%u gains15=%u regress=%u worst=%.9g near_full=%.9g sparse_vs_full=%.9g blanket_improved=%u sensitivity=1 work_model=%u production=0 device=0\n",
                ix,pixels,exact,strict_legacy_misses,gain,regress,worst,near_full,sparse,blanket_improved,unsigned(work_model));
}
}
int main() {
    try {measure();return 0;}
    catch (const std::exception& e) {std::fprintf(stderr,"backdrop-split-cpu failed: %s\n",e.what());return 1;}
}
