#include "d3d12_surface_capacity.h"
#include "present_output_extent.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>

namespace {
using ipa::present_extent::Extent;
using ipa::present_extent::checked;
using U = std::uint32_t;
using W = std::uint64_t;
constexpr U cap=D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
constexpr U huge=(std::numeric_limits<U>::max)();
void require(bool yes,const char* label) { if (!yes) throw std::runtime_error(label); }

std::optional<Extent> rational(U w,U h,Extent hint) {
    if (hint.width<=w || hint.height<=h) return Extent{w,h};
    struct Ratio { U num,den; };
    const Ratio r1{hint.width,w}, r2{hint.height,h};
    const auto floor_compare = W(r1.num)*r2.den <= W(r2.num)*r1.den;
    const auto r = floor_compare ? r1 : r2;
    const auto half_up=[&](U n) {
        const auto scaled=W(n)*r.num;
        return scaled/r.den + (2*(scaled%r.den)>=r.den);
    };
    const auto x=half_up(w), y=half_up(h);
    if (x>cap || y>cap) return std::nullopt;
    return Extent{U(x),U(y)};
}
std::array<unsigned,3> grid() {
    unsigned n=0,rejected=0,grown=0;
    for(U w=1;w<=39;++w) for(U h=1;h<=27;++h)
        for(U dw : {0u,w-1,w,w+1,w*2,huge}) for(U dh : {0u,h-1,h,h+1,h*2,huge}) {
            const auto got=checked(w,h,cap,{dw,dh});
            require(got==rational(w,h,{dw,dh}),"cross-checked rational effect");
            if (!got) ++rejected;
            else if (*got!=Extent{w,h}) {
                ++grown;
                require(got->width<=dw && got->height<=dh && got->width>=w && got->height>=h &&
                    (got->width==dw || got->height==dh),"bounded aspect scale");
            }
            ++n;
        }
    require(n==37908 && rejected && grown && n-rejected-grown>0,"expected grid coverage");
    return {n,grown,rejected};
}
unsigned goldens() {
    struct Case { U w,h,dw,dh; Extent want; };
    const Case cases[]{
        {4,2,5,3,{5,3}}, {2,4,3,5,{3,5}}, {4,1,5,2,{5,1}},
        {4,2,4,huge,{4,2}}, {4,2,huge,2,{4,2}}, {4,2,0,0,{4,2}},
        {19,13,31,29,{31,21}}, {19,13,49,23,{34,23}}, {19,13,38,26,{38,26}},
        {19,13,huge,26,{38,26}}, {3,2,9,5,{8,5}},
        {1080,1920,1280,2460,{1280,2276}}, {1170,2532,1500,2800,{1294,2800}},
        {2,1,16384,10000,{16384,8192}}, {1,2,10000,16384,{8192,16384}},
        {100,100,huge,200,{200,200}}, {100,100,200,huge,{200,200}},
        {16384,16384,huge,16384,{16384,16384}},
    };
    for(const auto& c:cases) require(checked(c.w,c.h,cap,{c.dw,c.dh})==c.want,"independent extent golden");
    return unsigned(std::size(cases));
}
unsigned invalid() {
    struct Case { W w; U h,limit; Extent hint; };
    const Case cases[]{
        {0,2,cap,{huge,huge}}, {4,0,cap,{huge,huge}}, {4,2,0,{huge,huge}},
        {W(1)<<32,2,cap,{}}, {(W(1)<<32)+19,13,cap,{38,26}},
        {(std::numeric_limits<W>::max)(),13,cap,{}}, {cap+1,1,cap,{}}, {1,cap+1,cap,{}},
        {2,1,cap,{16385,10000}}, {1,2,cap,{10000,16385}}, {4,2,cap,{huge,huge}},
        {4096,4096,cap,{16385,16385}},
    };
    for (const auto& c:cases) require(!checked(c.w,c.h,c.limit,c.hint),"invalid base/result accepted");
    return unsigned(std::size(cases));
}
struct FakeSurface {
    Extent base, output;
    U resets, fits, creates, resizes, copies;
    bool operator==(const FakeSurface&) const = default;
};
void modeled_commit() {
    FakeSurface host{{640,480},{640,480},0,0,0,0,0};
    const auto previous=host;
    const auto step=[&](W base_width,U base_height,Extent hint) {
        const auto next=checked(base_width,base_height,cap,hint);
        if (!next) return false;
        const auto known_base=Extent{U(base_width),base_height};
        if (known_base!=host.base) {
            ++host.resets; ++host.fits; ++host.creates;
            host.base=known_base;
        } else if (*next!=host.output) {
            ++host.resizes;
            const auto cap_plan=ipa::surface_capacity::for_growth(
                {host.output.width,host.output.height},{next->width,next->height},4,2);
            require(cap_plan.allocation.width>=next->width && cap_plan.allocation.height>=next->height,
                    "corrected accepted extent is usable by CPU capacity math");
        }
        host.output=*next; ++host.copies; return true;
    };
    require(!step(320,240,{huge,huge}) && host==previous,"rejected replace does not reach reset/fit/create");
    require(!step(640,480,{16385,16385}) && host==previous,"rejected reuse does not reach resize");
    require(step(640,480,{1000,1000}) && host==FakeSurface{{640,480},{1000,750},0,0,0,1,1},
            "corrected same-drawable retry proceeds");
    require(step(320,240,{500,500}) && host==FakeSurface{{320,240},{500,375},1,1,1,1,2},
            "corrected replace keeps original drawable geometry for fit");
}
} // namespace

int main() {
    try {
        const auto [n,grown,rejected]=grid();
        const auto exact=goldens(), failures=invalid();
        modeled_commit();
        std::printf("present-extent-cpu: grid=%u grown=%u rejected=%u anchors=%u invalid=%u model_rejects=2 accepted_retries=2\n",
            n,grown,rejected,exact,failures);
        std::puts("present-extent-cpu: original drawable geometry preserved; generated CPU planning only, no resize, device or present");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"present-extent-cpu: %s\n",e.what()); return 1;
    }
}
