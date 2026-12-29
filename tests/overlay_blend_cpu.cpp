#include "d3d12_overlay_blend.h"
#include <array>
#include <cstdio>
#include <stdexcept>

namespace {
using ipa::overlay_blend::Pass;
using ipa::overlay_blend::target;
using Color = std::array<double,4>;
using Codes = std::array<unsigned,4>;
void require(bool yes,const char* what) { if (!yes) throw std::runtime_error(what); }

void field_contract() {
    for (const auto mode : {Pass::Bitmap,Pass::Masked,Pass::BaseScale,Pass::BackdropChain}) {
        const auto state = target(mode);
        const bool over = mode == Pass::Bitmap || mode == Pass::Masked;
        require(bool(state.BlendEnable)==over && !state.LogicOpEnable &&
                state.SrcBlend==D3D12_BLEND_ONE && state.SrcBlendAlpha==D3D12_BLEND_ONE &&
                state.DestBlend==D3D12_BLEND_INV_SRC_ALPHA && state.DestBlendAlpha==D3D12_BLEND_INV_SRC_ALPHA &&
                state.BlendOp==D3D12_BLEND_OP_ADD && state.BlendOpAlpha==D3D12_BLEND_OP_ADD &&
                state.RenderTargetWriteMask==D3D12_COLOR_WRITE_ENABLE_ALL,"ordinary render-target blend ABI");
    }
}
double factor(D3D12_BLEND f,const Color& source,const Color& dest) {
    switch (f) {
        case D3D12_BLEND_ZERO: return 0;
        case D3D12_BLEND_ONE: return 1;
        case D3D12_BLEND_SRC_ALPHA: return source[3];
        case D3D12_BLEND_INV_SRC_ALPHA: return 1-source[3];
        case D3D12_BLEND_INV_DEST_ALPHA: return 1-dest[3];
        default: throw std::runtime_error("unsupported factor in this CPU model");
    }
}
Color execute(const D3D12_RENDER_TARGET_BLEND_DESC& state,const Color& source,const Color& dest) {
    require(!state.LogicOpEnable, "logic operations are out of scope");
    Color out = dest;
    for (unsigned i=0;i<4;++i) if ((state.RenderTargetWriteMask >> i) & 1u) {
        if (!state.BlendEnable) out[i]=source[i];
        else {
            const bool a = i==3;
            require((a ? state.BlendOpAlpha : state.BlendOp)==D3D12_BLEND_OP_ADD,"unsupported CPU blend operation");
            out[i]=source[i]*factor(a ? state.SrcBlendAlpha : state.SrcBlend,source,dest)+
                   dest[i]*factor(a ? state.DestBlendAlpha : state.DestBlend,source,dest);
        }
    }
    return out;
}
Color decode(const Codes& raw,unsigned coverage=4) {
    Color out{};
    for(unsigned i=0;i<4;++i) out[i]=double(raw[i]*coverage)/32;
    return out;
}
std::array<Codes,243> palettes() {
    std::array<Codes,243> colors{};
    std::size_t n=0;
    for(unsigned a=0;a<=8;++a)
        for(unsigned r : {0u,a/2,a}) for(unsigned g : {0u,a/2,a}) for(unsigned b : {0u,a/2,a})
            colors[n++]={r,g,b,a};
    require(n==colors.size(),"palette dimensions");
    return colors;
}
std::array<unsigned,3> grid() {
    const auto colors=palettes();
    const auto plain=target(Pass::Bitmap), masked=target(Pass::Masked);
    const auto scale=target(Pass::BaseScale), backdrop=target(Pass::BackdropChain);
    unsigned masks=0,bitmaps=0,replacements=0;
    for(const auto& src : colors) for(const auto& dst : colors) {
        const auto new_base=decode(src), target_pixel=decode(dst);
        require(execute(scale,new_base,target_pixel)==new_base &&
                execute(backdrop,new_base,target_pixel)==new_base,"replace including alpha");
        replacements+=2;
        for(unsigned c=0;c<=4;++c) {
            const auto shown=execute(masked,decode(src,c),target_pixel);
            Color want{};
            for (unsigned i=0;i<4;++i) {
                const auto weighted_src = 8*src[i]*c, weighted_dst = dst[i]*(32-c*src[3]);
                want[i]=double(weighted_src+weighted_dst)/256; // independent dyadic integer oracle
            }
            require(shown==want, "model using shared masked descriptor must agree with integer oracle");
            ++masks;
            if (c==4) {
                require(execute(plain,new_base,target_pixel)==want,"unmasked full coverage");
                ++bitmaps;
            }
        }
    }
    require(masks==295245 && bitmaps==59049 && replacements==118098,"expected coverage grid");
    return {masks,bitmaps,replacements};
}
void hard_controls() {
    const auto over=target(Pass::Bitmap), masked=target(Pass::Masked);
    const Color transparent{}, dest{.125,.25,.375,.5};
    require(execute(target(Pass::BaseScale),transparent,dest)==transparent && execute(over,transparent,dest)==dest,
            "base replacement must erase stale color and alpha");
    const Color half_src{.25,.0625,.125,.375};
    require(execute(masked,half_src,dest)==Color{21./64,14./64,23./64,44./64},"mask multiplies premultiplied color and alpha");
    auto bad_alpha=masked;
    bad_alpha.DestBlendAlpha=D3D12_BLEND_INV_DEST_ALPHA;
    require(execute(bad_alpha,half_src,dest)==Color{21./64,14./64,23./64,40./64},"wrong blend would change alpha only");
    auto no_alpha=over;
    no_alpha.RenderTargetWriteMask &= ~D3D12_COLOR_WRITE_ENABLE_ALPHA;
    require(execute(no_alpha,half_src,dest)[3]==dest[3] && execute(over,half_src,dest)[3]==44./64,"missing alpha write control");
    const Color unfiltered{0,.25,.125,.5}, already_mixed{.375,.25,.3125,.75};
    require(execute(target(Pass::BackdropChain),already_mixed,unfiltered)==already_mixed &&
            execute(over,already_mixed,unfiltered)==Color{.375,.3125,.34375,.875},"a backdrop must not blend twice");
    const Color red{.5,0,0,.5}, blue{0,0,.5,.5};
    require(execute(over,blue,execute(over,red,transparent))==Color{.25,0,.5,.75} &&
            execute(over,red,execute(over,blue,transparent))==Color{.5,0,.25,.75},"ordinary source-over is order sensitive");
}
} // namespace

int main() {
    try {
        field_contract();
        const auto [masked,plain,replacement]=grid();
        hard_controls();
        std::printf("overlay-blend-cpu: descriptor_modes=4 masked=%u plain=%u replacements=%u hard_controls=6\n",masked,plain,replacement);
        std::puts("overlay-blend-cpu: shared descriptor and synthetic dyadic color math only; no shader execution, window or device");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"overlay-blend-cpu: %s\n",e.what()); return 1;
    }
}
