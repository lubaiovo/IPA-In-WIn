#include "backdrop_panel_geometry.h"
#include "d3d12_overlay_blend.h"
#include "frame_capture_rows.h"
#include "frame_scene_samples.h"
#include "present_output_extent.h"
#include "surface_fence_completion.h"
#include "owned_present_resize_readback.h"
#include "owned_overlay_motion.h"
#include "owned_overlay_fractional.h"
#include <cstring>
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
namespace pe=ipa::present_extent;
namespace sf=ipa::surface_fence;
namespace fs=ipa::frame_scene;
namespace blend=ipa::overlay_blend;
using Byte=std::uint8_t;
using Pixel=std::array<Byte,4>;
using Color=std::array<double,4>;
using Bytes=std::vector<Byte>;
using U=std::uint32_t;
using T=std::uint64_t;
constexpr auto removed=(std::numeric_limits<T>::max)();
constexpr U W=20,H=16;
constexpr pe::Extent hint{W,H};
enum class Look { Base, TwoColors, AlphaOnly };
enum class Readback { Full, Compact, Retained };
enum class Verdict { PlannedReject, WaitFailed, EarlySignal, DeviceRemoved, Committed };
void require(bool ok,const char* label) {if (!ok) throw std::runtime_error(label);}

Color from_codes(Pixel x) {
    return {double(x[0])/128,double(x[1])/128,double(x[2])/128,double(x[3])/128};
}
Pixel to_codes(Color x) {
    Pixel codes{};
    for(U i=0;i<4;++i) {
        const double d=x[i]*128;
        require(d>=0 && d<=128 && d==unsigned(d),"fixture dyadic encoding");
        codes[i]=Byte(d);
    }
    return codes;
}
double factor(D3D12_BLEND k,Color source) {
    if (k==D3D12_BLEND_ONE) return 1;
    if (k==D3D12_BLEND_INV_SRC_ALPHA) return 1-source[3];
    throw std::runtime_error("outside fixture descriptor factors");
}
Color model_blend(blend::Pass role,Color source,Color destination) {
    const auto desc=blend::target(role);
    Color result=destination;
    for(U i=0;i<4;++i) if ((desc.RenderTargetWriteMask>>i)&1u) {
        if (!desc.BlendEnable) result[i]=source[i];
        else {
            const auto a=i==3;
            require((a?desc.BlendOpAlpha:desc.BlendOp)==D3D12_BLEND_OP_ADD,"unsupported model operation");
            result[i]=source[i]*factor(a?desc.SrcBlendAlpha:desc.SrcBlend,source)+
                      destination[i]*factor(a?desc.DestBlendAlpha:desc.DestBlend,source);
        }
    }
    return result;
}
Pixel base(U x,U y) { return {Byte(8*(1+x%2)),Byte(8*(2+y%2)),24,64}; }
void put(Bytes& canvas,U x,U y,Pixel value) {
    auto d=canvas.begin()+4*(y*W+x);
    std::copy(value.begin(),value.end(),d);
}
Pixel get(const Bytes& canvas,U x,U y) {
    const U n=4*(y*W+x);
    return {canvas[n],canvas[n+1],canvas[n+2],canvas[n+3]};
}
Bytes expected(Look look) {
    Bytes canvas(W*H*4);
    for(U y=0;y<H;++y) for(U x=0;x<W;++x) put(canvas,x,y,base(x,y));
    if (look!=Look::Base) {
        put(canvas,5,4,{42,18,31,88});
        put(canvas,13,8,{32,16,32,Byte(look==Look::AlphaOnly?96:64)});
    }
    return canvas;
}
Bytes paint(Look look) {
    Bytes canvas(W*H*4); // own base-color/previous-color model, no sampling or real frame
    const Color prior{.25,.375,.125,.75};
    for(U y=0;y<H;++y) for(U x=0;x<W;++x)
        put(canvas,x,y,to_codes(model_blend(blend::Pass::BaseScale,from_codes(base(x,y)),prior)));
    if (look!=Look::Base) {
        const Color source{.5,.125,.25,.75};
        Color covered{};
        for(U i=0;i<4;++i) covered[i]=source[i]/2;
        put(canvas,5,4,to_codes(model_blend(blend::Pass::Masked,covered,from_codes(get(canvas,5,4)))));
        const auto panel=ipa::backdrop_panel::clip(W,H,.5f,.25f,.25f,.5f);
        require(panel==ipa::backdrop_panel::Rect{10,4,15,12},"backdrop CPU panel in derived output");
        const Color unfiltered=from_codes(get(canvas,13,8));
        const Color filtered{.375,.125,.3125,look==Look::AlphaOnly?1.:.5};
        Color shader_model{};
        for(U i=0;i<4;++i) shader_model[i]=(unfiltered[i]+filtered[i])/2;
        put(canvas,13,8,to_codes(model_blend(blend::Pass::BackdropChain,shader_model,unfiltered)));
    }
    require(canvas==expected(look),"independent exact whole frame");
    return canvas;
}

struct Work {
    unsigned next_generation=0,captures=0;
    Bytes visible_pixels,packed;
    std::vector<fs::Rgb8> history;
    bool operator==(const Work&) const = default;
};
struct Calls {
    unsigned read=0,arm=0,wait=0;
    bool operator==(const Calls&) const = default;
};
struct Case {
    pe::Extent display;
    T wanted,first,second;
    bool notify;
    Look look;
    Readback mode;
};
struct Outcome {
    Verdict state;
    std::optional<double> delta;
    Calls calls;
};

Outcome step(Work& work,Case c) {
    Outcome out{Verdict::PlannedReject,{},{}};
    const auto extent=pe::checked(11,9,16384,c.display);
    if (!extent) return out;
    require(*extent==pe::Extent{W,H},"derived output extent");
    auto& calls=out.calls;
    switch (sf::wait_once(c.wanted,
        [&] { return calls.read++==0 ? c.first : c.second; },
        [&](T received) {++calls.arm; require(received==c.wanted,"correct fake fence target");},
        [&] { ++calls.wait; return c.notify; })) {
    case sf::Status::WaitFailed: out.state=Verdict::WaitFailed; return out;
    case sf::Status::Incomplete: out.state=Verdict::EarlySignal; return out;
    case sf::Status::Removed: out.state=Verdict::DeviceRemoved; return out;
    case sf::Status::Ready: break;
    }
    const auto canvas=paint(c.look);
    const bool full=c.mode==Readback::Full;
    const U x0=full?0:5,y0=full?0:4,w=full?W:10,h=full?H:8;
    const std::size_t pitch=c.mode==Readback::Compact?256:512;
    const std::size_t bytes=(h-1)*pitch+4*w;
    require(bytes==(full?7760:c.mode==Readback::Compact?1832:3624),"three exact staging lengths");
    Bytes memory(bytes,0xa3);
    for (U y=0;y<h;++y) for (U x=0;x<w;++x) {
        const auto p=get(canvas,x+x0,y+y0);
        std::copy(p.begin(),p.end(),memory.begin()+y*pitch+x*4);
    }
    for (U y=0;y+1<h;++y) for (std::size_t i=4*w;i<pitch;++i)
        require(memory[y*pitch+i]==0xa3,"untouched padding in generated staging");
    if (full) {
        const auto packed=ipa::PackedCaptureRows::checked(W,H,4,pitch,memory.size());
        work.packed.resize(packed.packed_bytes());
        packed.copy_to(work.packed.data(),memory.data());
        require(work.packed.size()==1280 && work.packed==expected(c.look),"exact CPU packed pixels");
        ++work.captures;
    }
    const auto plan=fs::layout(fs::center(W,H),full,pitch,4,memory.size(),0);
    require(plan && plan->count==6 && plan->first==(full?2068:0) &&
            plan->read_end==(full?5692:bytes),"exact center and six samples");
    fs::reserve_history(work.history,*plan);
    out.delta=fs::collect(*plan,memory.data(),work.history,fs::rgb8);
    for (U y=4,i=0;y<12;y+=4) for (U x=5;x<15;x+=4,++i) {
        const auto p=get(canvas,x,y);
        require(work.history[i]==fs::Rgb8{p[0],p[1],p[2]},"history keys equal independent center positions");
    }
    work.visible_pixels=canvas;
    ++work.next_generation;
    out.state=Verdict::Committed;
    return out;
}
void run() {
    Work work;
    const auto first=step(work,{hint,3,3,0,false,Look::Base,Readback::Full});
    require(first.state==Verdict::Committed && !first.delta && first.calls==Calls{1,0,0},"seed model frame");
    const auto saved=work;
    const auto bad=step(work,{{20001,19000},4,3,5,true,Look::TwoColors,Readback::Full});
    require(bad.state==Verdict::PlannedReject && bad.calls==Calls{} && work==saved,"bad geometry before modeled fence work");
    const auto early=step(work,{hint,4,3,3,true,Look::TwoColors,Readback::Full});
    require(early.state==Verdict::EarlySignal && early.calls==Calls{2,1,1} && work==saved,"early event preserves model data");
    const auto gone=step(work,{hint,4,removed,5,true,Look::TwoColors,Readback::Full});
    require(gone.state==Verdict::DeviceRemoved && gone.calls==Calls{1,0,0} && work==saved,"removed sentinel");
    const auto good=step(work,{hint,4,3,5,true,Look::TwoColors,Readback::Compact});
    require(good.state==Verdict::Committed && good.delta==2./6 && good.calls==Calls{2,1,1} && work.packed==saved.packed,
            "successful overshoot updates only two color cells and retains last capture");
    const auto previous=work.visible_pixels;
    const auto alpha=step(work,{hint,5,5,0,false,Look::AlphaOnly,Readback::Full});
    require(alpha.state==Verdict::Committed && alpha.delta==0 && alpha.calls==Calls{1,0,0},
            "alpha-only accepted and ignored for scene delta");
    const U last_alpha=(8*W+13)*4+3;
    require(work.packed[last_alpha]==96 && previous[last_alpha]==64,"captured alpha did change");
    for(U i=0;i<previous.size();++i)
        if(i!=last_alpha) require(previous[i]==work.packed[i],"only packed alpha differs");
    const auto shown=work;
    const auto timeout=step(work,{hint,6,5,6,false,Look::Base,Readback::Compact});
    require(timeout.state==Verdict::WaitFailed && timeout.calls==Calls{1,1,1} && work==shown,"timeout leaves fixture unchanged");
    const auto retry=step(work,{hint,6,5,6,true,Look::AlphaOnly,Readback::Retained});
    require(retry.state==Verdict::Committed && retry.delta==0 && retry.calls==Calls{2,1,1} &&
            work.packed==shown.packed && work.next_generation==4 && work.captures==2,"valid retry same scene with retained pitch");
}
} // namespace

int main(int argc,char** argv) {
    try {
        if (argc==2 && std::strcmp(argv[1],"--verify-resize-readback")==0) {
            owned_present_resize::run();
            return 0;
        }
        if (argc==2 && std::strcmp(argv[1],"--verify-overlay-motion")==0) {
            owned_overlay_motion::run();
            return 0;
        }
        if (argc==2 && std::strcmp(argv[1],"--verify-overlay-fractional")==0) {
            owned_overlay_fractional::run();
            return 0;
        }
        if (argc!=1) return 2;
        run();
        std::puts("owned-present-pipeline-cpu: accepted=4 rejected=4 sampled=4 packed=2 reads=10 arms=4 waits=4");
        std::puts("owned-present-pipeline-cpu: output=20x16 lattice=6 deltas=baseline,2/6,0,0 packed_bytes=1280; no actual window, fence, GPU or present");
    } catch(const std::exception& e) {
        std::fprintf(stderr,"owned-present-pipeline-cpu: %s\n",e.what()); return 1;
    }
}
