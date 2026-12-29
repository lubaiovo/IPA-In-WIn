// Isolated scalar model of separable filtering with owned finite histories.
#include "owned_backdrop_sampler.h"

namespace {
using namespace owned_backdrop_sampler;
struct Case { LONG w,h,f; D3D12_RECT panel; float sx,sy; };
constexpr Case cases[]{
    {73,59,1,{31,26,35,29},2.6f,1.7f},
    {95,77,2,{44,33,53,41},4.2f,2.1f},
    {111,99,4,{54,47,59,57},9.1f,5.8f},
    {127,85,8,{34,39,41,44},23.75f,7.3f},
    {127,85,16,{77,49,89,56},40.f,4.f},
    {321,197,64,{159,47,201,95},135.f,16.f},
    {37,23,4,{27,5,35,12},0.f,9.f},
    {37,23,1,{0,19,4,23},0.f,0.f},
    {69,61,1,{64,1,69,9},3.9f,0.02f},
};
void sampling() {
    unsigned idx=0,dependent=0,rendered=0,missed=0,quantized=0,cost_fail=0;
    double peak=0,worst_area=1,worst_work=1;
    for (const auto& c:cases) {
        Image base(c.w,c.h,0);
        for (LONG y=0;y<c.h;++y) for (LONG x=0;x<c.w;++x)
            base.at(x,y)=double((x*17+y*33+(x*y)%23)%193)/193;
        const auto kx=taps(c.sx,UINT(c.f)),ky=taps(c.sy,UINT(c.f));
        const Regions full{{0,0,c.w,c.h},{0,0,(c.w+c.f-1)/c.f,(c.h+c.f-1)/c.f}};
        const auto prior=plan(UINT(c.w),UINT(c.h),c.panel,c.sx,c.sy,UINT(c.f));
        const auto repeat=closure_candidate(prior,c.w,c.h,c.panel,c.f,kx,ky);
        const auto expected=visible(base,full,c.panel,kx,ky,c.f,0.125);
        const auto a=visible(base,prior,c.panel,kx,ky,c.f,0.125);
        const auto b=visible(base,prior,c.panel,kx,ky,c.f,0.875);
        const auto x=visible(base,repeat,c.panel,kx,ky,c.f,0.125);
        const auto y=visible(base,repeat,c.panel,kx,ky,c.f,0.875);
        const auto delta=max_diff(a,b);
        const auto repaired=(std::max)(max_diff(expected,x),max_diff(expected,y));
        require(repaired<=1e-13 && bits_equal(expected,x) && bits_equal(expected,y) &&
                traced_reads_inside(repeat,c.panel,c.w,c.h,c.f,kx,ky),"closure not independent of owned histories/positive reads");
        const bool miss=!traced_reads_inside(prior,c.panel,c.w,c.h,c.f,kx,ky);
        if (miss) ++missed;
        bool q=false;
        for(std::size_t i=0;i<a.size();++i) if (unorm8_model(a[i])!=unorm8_model(b[i])) q=true;
        if (q) ++quantized;
        if (idx==0) require(miss && delta>1e-7 && (std::max)(max_diff(expected,a),max_diff(expected,b))>1e-7,
                           "deterministic normal-radius negative control did not read history");
        ++idx;
        if (delta>1e-13) ++dependent;
        peak=(std::max)(peak,delta);
        rendered+=static_cast<unsigned>(expected.size());
        worst_area=(std::max)(worst_area,double(area(repeat.reduced))/area(prior.reduced));
        const auto ratio=work(repeat,c.f)/work(prior,c.f);
        worst_work=(std::max)(worst_work,ratio);
        const auto ceiling=(idx>=2&&idx<=6)?1.15:1.25;
        if (ratio>ceiling) ++cost_fail;
        std::printf("backdrop-support-case: id=%u factor=%ld history_delta=%.12g candidate_error=%.12g legacy_area=%ld candidate_area=%ld weighted_ratio=%.9g legacy_missing=%u cpu_unorm8_diff=%u\n",
                    idx,c.f,delta,repaired,area(prior.reduced),area(repeat.reduced),ratio,unsigned(miss),unsigned(q));
    }
    require(idx==9 && dependent>0 && rendered>0,"sampler negative cases missing");
    std::printf("backdrop-support-cpu: modeled_panels=%u pixels=%u history_dependent=%u peak=%.12g worst_area_ratio=%.9g weighted_worst=%.9g legacy_missing=%u cpu_unorm8_diff=%u cost_fails=%u further_candidate=%u candidate_production=0 device=0\n",
                idx,rendered,dependent,peak,worst_area,worst_work,missed,quantized,cost_fail,unsigned(quantized>0&&cost_fail==0));
}
void kernel_and_reduce() {
    unsigned combinations=0;
    for (UINT f:{1,2,4,8,16,32,64}) {
        const auto zero=taps(0.f,f),vast=taps(std::numeric_limits<float>::infinity(),f);
        for (unsigned j=0;j<8;++j) {
            const auto& z=zero.taps[j/2];const auto& v=vast.taps[j/2];
            const auto i=j%2*2;
            require(z[i]==0.f && z[i+1]==(j==0?0.5f:0.f),"zero sigma changed tap support");
            const float loc=j==0||j==7 ? 0.f : float(2*j-1)+0.5f;
            const float mass=j==0 ? .02f : j==7 ? 0.f : .08f;
            require(v[i]==loc && v[i+1]==mass,"wide sigma limit changed");
        }
        for (float s:{0.f,0.001f,0.9f,3.95f,4.01f,8.5f,17.75f,69.f,309.f,std::numeric_limits<float>::infinity()}) {
            const auto k=taps(s,f);
            double mass=0;
            for (const auto& r:k.taps) for (unsigned j:{0,2}) {
                require(r[j]>=0.f&&r[j]<=12.f&&r[j+1]>=0 && r[j+1]<=.5f,"invalid paired tap");
                mass+=2*double(r[j+1]);
            }
            require(std::abs(mass-1.)<=5e-7 && k.taps[3][2]==0 && k.taps[3][3]==0,"tap mass or padding drift");
            ++combinations;
        }
    }
    Kernel reused;
    gaussian_taps(std::numeric_limits<float>::infinity(),2,reused.taps);
    gaussian_taps(0.5f,2,reused.taps);
    const auto cleared=taps(0.f,2);
    require(std::memcmp(reused.taps,cleared.taps,sizeof reused.taps)==0,"variance floor left stale coefficients");
    const auto wide=taps(1024.f,1);
    double ref[13]{1.},total=1.;
    for (unsigned i=1;i<13;++i){ref[i]=std::exp(-0.5*double(i*i)/(1024.*1024.));total+=2*ref[i];}
    for (unsigned i=1;i<=6;++i) {
        const unsigned j=2*i-1;
        const auto sum=ref[j]+ref[j+1];
        const auto* word=wide.taps[i/2]+2*(i%2);
        require(std::abs(double(word[0])-(j+ref[j+1]/sum))<2e-6 &&
                std::abs(double(word[1])-sum/total)<2e-7,"finite wide double reference");
    }
    Image odd(5,3,0);
    for (LONG y=0;y<odd.h;++y) for (LONG x=0;x<odd.w;++x) odd.at(x,y)=10.*y+x;
    require(average_block(odd,2,1,2)==24 && average_block(odd,2,0,2)==9 &&
            average_block(odd,0,1,2)==20.5 && average_block(odd,1,0,4)==16.5,"odd reducer golden");
    const auto explicit_hlsl=[&](LONG ix,LONG iy,LONG f){
        double sum=0;
        for (LONG dy=1;dy<f;dy+=2) for (LONG dx=1;dx<f;dx+=2)
            sum+=linear(odd,double(ix*f+dx),double(iy*f+dy));
        return sum*4/(f*f);
    };
    for (const LONG f:{2L,4L}) for (LONG y=0;y<(odd.h+f-1)/f;++y) for (LONG x=0;x<(odd.w+f-1)/f;++x)
        require(average_block(odd,x,y,f)==explicit_hlsl(x,y,f),"scalar reducer and linear-equation golden differ");
    std::printf("backdrop-support-cpu: tap_combinations=%u reduce_partial_golden=4 finite_model=1\n",combinations);
}
}
int main() {
    try {
        kernel_and_reduce();
        impulse_golden();
        sampling();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"backdrop-support-cpu failed: %s\n",e.what());
        return 1;
    }
}
