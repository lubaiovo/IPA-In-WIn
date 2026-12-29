#include "picture_layout.h"
#include "frame_capture_pixels.h"

#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using ipa::MouseContact;
using ipa::PointerContact;
using ipa::PointerViewport;
using Color = std::array<uint8_t,4>;

void check(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}
bool same(PointerViewport a,PointerViewport b) {
    return a.left==b.left && a.top==b.top && a.right==b.right && a.bottom==b.bottom;
}
int width(PointerViewport a) { return a.right-a.left; }
int height(PointerViewport a) { return a.bottom-a.top; }
bool same_point(const PointerContact& a,const PointerContact& b) {
    return a.x==b.x && a.y==b.y;
}
struct Tile {
    unsigned r,g,b,a;
};
constexpr std::array<Color,8> palette{{
    {0,255,0,255}, {255,0,137,85}, {137,99,255,0}, {99,255,188,255},
    {188,137,99,170}, {255,188,0,85}, {137,0,188,170}, {0,99,255,255}
}};
constexpr std::array<Tile,8> tile_bits{{
    {0,1,0,3}, {1,0,3,1}, {3,4,1,0}, {4,1,2,3},
    {2,3,4,2}, {1,2,0,1}, {3,0,2,2}, {0,4,1,3}
}};
// Keep the channel order asymmetric, including at the central boundary.
constexpr unsigned tile(unsigned x,unsigned y) {
    return x==6 && y==3 ? 4 : (x+3*y)%8;
}

struct Preview {
    D3D12_RESOURCE_DESC desc{};
    std::vector<uint8_t> pixels;
    Preview(DXGI_FORMAT format,unsigned w,unsigned h) {
        desc.Format=format;
        desc.Width=w;
        desc.Height=h;
        const std::array<uint16_t,5> half{0,0x3c00,0x3800,0x3400,0x3000};
        const std::array<uint32_t,5> ten{0,1023,754,550,397};
        const std::array<uint16_t,4> alpha{0,0x3555,0x3955,0x3c00};
        const auto byte=[&](uint32_t v){ pixels.push_back(uint8_t(v)); };
        const auto half_le=[&](uint16_t v) { byte(v); byte(v>>8); };
        const auto word_le=[&](uint32_t v) {
            for (unsigned i=0;i<4;++i) byte(v>>(8*i));
        };
        for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
            const auto id=tile(x,y);
            const auto t=tile_bits[id];
            if (format==DXGI_FORMAT_R16G16B16A16_FLOAT) {
                half_le(half[t.r]); half_le(half[t.g]); half_le(half[t.b]); half_le(alpha[t.a]);
            } else if (format==DXGI_FORMAT_R10G10B10A2_UNORM) {
                word_le(ten[t.r] | (ten[t.g]<<10) | (ten[t.b]<<20) | (t.a<<30));
            } else {
                auto raw=palette[id];
                if (ipa::capture_is_bgra8(format)) std::swap(raw[0],raw[2]);
                pixels.insert(pixels.end(),raw.begin(),raw.end());
            }
        }
        ipa::standardize_capture_preview(desc,pixels);
        const auto expected=ipa::capture_is_bgra8(format) || ipa::capture_is_rgba8(format)
            ? format : DXGI_FORMAT_R8G8B8A8_UNORM;
        check(desc.Width==w && desc.Height==h && desc.Format==expected &&
              pixels.size()==size_t(w)*h*4,"preview size or byte order tag");
        for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
            auto raw=palette[tile(x,y)];
            if (ipa::capture_is_bgra8(expected)) std::swap(raw[0],raw[2]);
            const size_t at=(size_t(y)*w+x)*4;
            for (size_t c=0;c<4;++c) check(pixels[at+c]==raw[c],"prepared preview bytes");
        }
    }
    Color at(unsigned x,unsigned y) const {
        check(x<desc.Width && y<desc.Height,"fixture sample bounds");
        const size_t i=(size_t(y)*size_t(desc.Width)+x)*4;
        Color result{pixels[i],pixels[i+1],pixels[i+2],pixels[i+3]};
        if (ipa::capture_is_bgra8(desc.Format)) std::swap(result[0],result[2]);
        return result;
    }
    std::pair<unsigned,unsigned> where(double x,double y) const {
        // A nearest-cell rule for this fixture, not a production sampling pipeline.
        check(x>=0 && x<1 && y>=0 && y<1,"outside fixture has no pixel");
        return {static_cast<unsigned>(x*double(desc.Width)),static_cast<unsigned>(y*double(desc.Height))};
    }
};

struct Layout {
    int w,h,toolbar;
    double emulated;
    unsigned frame_w,frame_h;
    bool use_drawable;
    PointerViewport expected;
};
constexpr std::array<Layout,5> layouts{{
    {100,104,24,1.0,8,4,true,{10,44,90,84}},
    {1001,649,39,4.0/3,8,4,true,{94,140,907,547}},
    {601,1001,39,4.0/3,4,8,true,{187,294,413,745}},
    {130,63,3,1.0,2,2,false,{35,3,95,63}},
    {113,97,9,4.0/3,4,2,true,{0,24,113,81}},
}};
constexpr std::array formats{
    DXGI_FORMAT_R16G16B16A16_FLOAT,DXGI_FORMAT_R10G10B10A2_UNORM,
    DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
    DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_B8G8R8A8_UNORM_SRGB
};
PointerViewport fitted(const Layout& v,const Preview& frame) {
    const double source=v.use_drawable ? double(frame.desc.Width)/double(frame.desc.Height) : 0;
    return ipa::fit_picture_viewport(v.w,v.h,v.toolbar,v.emulated,source);
}

struct Mapping {
    const Preview& frame;
    PointerViewport view,child;
    unsigned queried=0, acquired=0, picks=0;
    Mapping(const Preview& f,PointerViewport v)
      :frame(f),view(v),child{0,0,width(v),height(v)}{}
    void reject(int x,int y) {
        PointerContact p;
        const auto grab=[&]{ ++acquired; return true; };
        check(p.apply(MouseContact::Down,view,x,y,grab)==0 && !p.dragging,"outside capture or down");
    }
    void pick(int x,int y,unsigned ex,unsigned ey) {
        PointerContact parent,from_child;
        const auto last_child=[&] { ++queried; return child; };
        const auto grab=[&] { ++acquired; return true; };
        const auto before=queried;
        const auto pv=ipa::pointer_input_view(view,false,last_child);
        check(queried==before,"parent must not query the child");
        const auto cv=ipa::pointer_input_view(view,true,last_child);
        check(queried==before+1,"child must use own origin");
        check(parent.apply(MouseContact::Down,pv,x,y,grab)==IPAPointerDown,"valid parent sample");
        check(from_child.apply(MouseContact::Down,cv,x-view.left,y-view.top,grab)==IPAPointerDown,"valid child sample");
        check(same_point(parent,from_child),"different parent and child normalized coordinates");
        const auto pt=frame.where(parent.x,parent.y);
        check(pt==std::pair{ex,ey},"wrong cell from fitted viewport");
        const auto c=frame.where(from_child.x,from_child.y);
        check(c==pt && frame.at(pt.first,pt.second)==palette[tile(ex,ey)] &&
              frame.at(c.first,c.second)==palette[tile(ex,ey)],"mapped color or alpha mismatch");
        check(parent.apply(MouseContact::Up,pv,x,y)==IPAPointerUp,"parent release");
        check(from_child.apply(MouseContact::Up,cv,x-view.left,y-view.top)==IPAPointerUp,"child release");
        ++picks;
    }
};

unsigned layouts_to_pixels() {
    unsigned picks=0;
    for (const auto fmt:formats) for (size_t i=0;i<layouts.size();++i) {
        const auto& layout=layouts[i];
        Preview f(fmt,layout.frame_w,layout.frame_h);
        const auto view=fitted(layout,f);
        check(same(view,layout.expected),"desktop geometry differs");
        Mapping m(f,view);
        m.reject(view.left-1,view.top);
        m.reject(view.left,view.top-1);
        m.reject(view.right,view.top);
        m.reject(view.left,view.bottom);
        check(m.acquired==0,"invalid bounds invoked capture");
        if (i==0) m.pick(75,79,6,3);
        if (i==1) {
            m.pick(500,343,3,1);
            m.pick(501,344,4,2);
        }
        m.pick(view.left,view.top,0,0);
        m.pick(view.right-1,view.bottom-1,layout.frame_w-1,layout.frame_h-1);
        for (unsigned y=0;y<layout.frame_h;++y) for (unsigned x=0;x<layout.frame_w;++x) {
            const int px=view.left+int((2*x+1)*unsigned(width(view))/(2*layout.frame_w));
            const int py=view.top+int((2*y+1)*unsigned(height(view))/(2*layout.frame_h));
            m.pick(px,py,x,y);
        }
        check(m.acquired==2*m.picks && m.queried==m.picks,"coordinate mapping dispatch counts");
        picks+=m.picks;
    }
    return picks;
}

void geometry_guards() {
    using ipa::fit_picture_viewport;
    const auto nan=std::numeric_limits<double>::quiet_NaN();
    const auto inf=std::numeric_limits<double>::infinity();
    check(!fit_picture_viewport(0,10,0,1.0).valid(),"zero width");
    check(!fit_picture_viewport(10,3,3,1.0).valid(),"toolbar covers client");
    check(!fit_picture_viewport(10,10,-1,1.0).valid(),"negative toolbar");
    check(!fit_picture_viewport(10,10,0,0.0).valid(),"invalid screen ratio");
    check(!fit_picture_viewport(10,10,0,nan).valid(),"nonfinite screen ratio");
    check(!fit_picture_viewport(10,10,0,1.0,-1.0).valid(),"negative drawable ratio");
    check(!fit_picture_viewport(10,10,0,1.0,inf).valid(),"nonfinite drawable ratio");
    check(same(fit_picture_viewport(1,3,2,4.0/3,2.0),{0,2,1,3}),"single usable pixel");
    check(same(fit_picture_viewport(8,43,38,.5,2),{2,39,5,41}),"two rounds with fractional extents");
    const int top=std::numeric_limits<int>::max();
    check(same(fit_picture_viewport(top,top,1,std::numeric_limits<double>::max()),{0,1073741823,top,1073741824}),
          "safe rounding before converting very large layout");
}

void resize_and_cancel() {
    const Preview first(DXGI_FORMAT_R16G16B16A16_FLOAT,8,4);
    const Preview second(DXGI_FORMAT_R10G10B10A2_UNORM,4,8);
    const auto a=fitted(layouts[1],first);
    const auto b=fitted(layouts[2],second);
    PointerContact active,denied;
    ipa::PointerLayoutLoss loss;
    unsigned capture=0,child_reads=0,cancels=0,releases=0;
    const auto acquires=[&] { ++capture; return true; };
    const auto refuses=[&] { ++capture; return false; };
    const auto child=[&] { ++child_reads; return PointerViewport{0,0,width(b),height(b)}; };
    check(!denied.apply(MouseContact::Down,a,501,344,refuses) && !denied.dragging,"capture refusal");
    check(active.apply(MouseContact::Down,a,501,344,acquires)==IPAPointerDown,"first frame down");
    check(first.where(active.x,active.y)==std::pair{4u,2u} && capture==2,"first frame location");
    check(active.apply(MouseContact::Move,b,300,519,acquires)==IPAPointerMove,"valid resize keeps active contact");
    check(second.where(active.x,active.y)==std::pair{2u,3u} && capture==2,"resize not using stale dimensions");
    check(active.apply(MouseContact::Move,b,b.left-width(b),b.bottom+height(b))==IPAPointerMove,
          "drag can leave picture without clamping");
    check(active.x==-1.0 && active.y==2.0,"out of bounds fixture not sampled");
    auto gone=ipa::fit_picture_viewport(601,39,39,4.0/3,.5);
    check(!gone.valid() && !ipa::pointer_input_view(gone,true,child).valid() && child_reads==0,
          "unusable layout must not query stale child");
    const auto cancelled=[&](unsigned phase) {
        check(phase==IPAPointerCancel && !active.dragging && !loss.pending,"cancel ordering");
        ++cancels;
    };
    const auto release=[&] {
        ++releases;
        check(!active.cancel() && !loss.defer(active),"synthetic release must not re-cancel");
    };
    check(loss.defer(active) && !loss.defer(active),"only first loss defers");
    check(ipa::pointer_input_view(b,true,child).valid() && child_reads==1,"child after restore");
    loss.finish(active,cancelled,release);
    loss.finish(active,cancelled,release);
    check(cancels==1 && releases==1 &&
          !active.apply(MouseContact::Up,b,300,519),"old up after restored cancellation");
    check(active.apply(MouseContact::Down,b,300,519,acquires)==IPAPointerDown,"new gesture after cancel");
    if (loss.pending) loss.finish(active,cancelled,release);
    check(active.apply(MouseContact::Up,b,300,519)==IPAPointerUp && cancels==1 && capture==3,
          "late synthetic layout notice does not cancel new touch");
}
// Independent well-defined subset of the old adapter: first lround, then
// clamp to LONG. Very large or invalid inputs are not passed to this oracle.
PointerViewport legacy_bounded_fit(int w,int h,int toolbar,double emulated,double drawable) {
    const int usable=h-toolbar;
    const long screen_width=std::clamp<long>(std::lround(usable*emulated),1,w);
    const long screen_height=std::clamp<long>(std::lround(w/emulated),1,usable);
    const double aspect=drawable ? drawable : emulated;
    const long fit_width=std::clamp<long>(std::lround(screen_height*aspect),1,screen_width);
    const long fit_height=std::clamp<long>(std::lround(screen_width/aspect),1,screen_height);
    const long x=(w-fit_width)/2,y=toolbar+(usable-fit_height)/2;
    return {int(x),int(y),int(x+fit_width),int(y+fit_height)};
}

unsigned bounded_parity() {
    std::uint32_t state=0x9ed3ed21u;
    const auto pick=[&](unsigned limit) {
        state^=state<<13; state^=state>>17; state^=state<<5;
        return unsigned(state%limit);
    };
    unsigned equal=0;
    for (unsigned i=0;i<32768;++i) {
        const int w=1+int(pick(8192)),h=1+int(pick(8192));
        const int bar=int(pick(unsigned(h)));
        const unsigned numerator=1+pick(256),denominator=1+pick(256);
        const unsigned dn=1+pick(256),dd=1+pick(256);
        const double aspect=double(numerator)/denominator;
        const double source=i%19==0 ? 0.0 : i%19==1 ? -0.0 : double(dn)/dd;
        const auto expected=legacy_bounded_fit(w,h,bar,aspect,source);
        const auto seen=ipa::fit_picture_viewport(w,h,bar,aspect,source);
        check(same(expected,seen),"bounded layout diverged from legacy four edges");
        check(seen.valid() && seen.left>=0 && seen.top>=bar && seen.right<=w && seen.bottom<=h,
              "fit escaped usable client bounds");
        check(std::abs(seen.left-(w-seen.right))<=1 &&
              std::abs((seen.top-bar)-(h-seen.bottom))<=1,"odd host border centered incorrectly");
        ++equal;
    }
    // Hard integer answers on both sides of a half in the first/second fit.
    const double low_screen=std::nextafter(.5,0.0), high_screen=std::nextafter(.5,1.0);
    const double low_source=std::nextafter(2.0,0.0), high_source=std::nextafter(2.0,3.0);
    check(low_screen*5<2.5 && high_screen*5>2.5,"invalid first-round fixture");
    check(3.0/high_source<1.5 && 3.0/low_source>1.5,"invalid second-round fixture");
    struct Edge { double s,d; PointerViewport want; };
    const std::array<Edge,6> cases{{
        {low_screen,2.0,{3,40,5,41}}, {.5,2.0,{2,39,5,41}}, {high_screen,2.0,{2,39,5,41}},
        {.5,low_source,{2,39,5,41}}, {.5,2.0,{2,39,5,41}}, {.5,high_source,{2,40,5,41}}
    }};
    for (const auto& x:cases) {
        const auto old=legacy_bounded_fit(8,43,38,x.s,x.d);
        const auto actual=ipa::fit_picture_viewport(8,43,38,x.s,x.d);
        check(same(x.want,old) && same(x.want,actual),"half-pixel boundary changed");
        ++equal;
    }
    return equal;
}

void fake_placement_transaction() {
    const auto earlier=ipa::fit_picture_viewport(100,104,24,1.0,2.0);
    const auto next=ipa::fit_picture_viewport(601,1001,39,4.0/3,.5);
    PointerViewport published=earlier;
    PointerContact active;
    ipa::PointerLayoutLoss loss;
    unsigned placements=0, publications=0, reads=0, cancelled=0, released=0;
    const auto publish=[&](PointerViewport v) { ++publications; published=v; };
    const auto child=[&] { ++reads; return PointerViewport{0,0,width(next),height(next)}; };
    check(active.apply(MouseContact::Down,earlier,75,79)==IPAPointerDown,"active contact before failure");
    const auto refuses=[&](PointerViewport fit){
        ++placements;
        check(same(fit,next) && same(published,earlier) && publications==0,
              "false placement must observe old rectangle until it returns");
        return false;
    };
    check(!ipa::place_picture_viewport(next,refuses,publish) && !published.valid() &&
          placements==1 && publications==1,"failed placement did not clear the old rectangle");
    check(!ipa::pointer_input_view(published,true,child).valid() && reads==0,"failed placement accessed stale child");
    check(loss.defer(active) && !loss.defer(active),"only one pending layout loss");
    const auto permits=[&](PointerViewport fit) {
        ++placements;
        check(same(fit,next) && !published.valid() && publications==1,
              "successful placement must see cleared prior rectangle until it returns");
        return true;
    };
    check(ipa::place_picture_viewport(next,permits,publish) && same(published,next) &&
          placements==2 && publications==2,"successful replacement was not committed once");
    check(ipa::pointer_input_view(published,true,child).valid() && reads==1,"restored child unavailable");
    const auto cancel=[&](unsigned phase) {
        check(phase==IPAPointerCancel && !loss.pending && !active.dragging,"cancel must clear state before send");
        ++cancelled;
    };
    const auto release=[&] { check(cancelled==1,"release preceded cancellation"); ++released; };
    loss.finish(active,cancel,release);
    loss.finish(active,cancel,release);
    check(cancelled==1 && released==1,"duplicate cancellation or release");
    const auto never=[&](PointerViewport) { ++placements; return true; };
    check(!ipa::place_picture_viewport({},never,publish) && placements==2 && publications==3 &&
          !published.valid(),"invalid candidate invoked placement or left stale rectangle");
    check(!ipa::pointer_input_view(published,true,child).valid() && reads==1,"invalid placement read old child");
}

int verify_stationary_release() {
    constexpr Layout layout{400,200,0,2.0,8,4,true,{0,0,400,200}};
    constexpr std::pair<unsigned,unsigned> first_cell{3,2}, reflow_cell{2,4};
    constexpr Color first_rgba{255,0,137,85}, reflow_rgba{137,0,188,170};
    unsigned cases=0,reflows=0,held=0;
    for(const auto format:formats) for(const bool reflow:{false,true}) {
        const Preview first(format,8,4), next(format,8,reflow?8:4);
        const auto earlier=fitted(layout,first), candidate=fitted(layout,next);
        check(same(earlier,layout.expected) &&
              same(candidate,reflow?PointerViewport{100,0,300,200}:layout.expected),
              "unexpected concrete fixture rectangles");
        PointerViewport published=earlier;
        PointerContact active;
        unsigned acquisitions=0, placements=0, publications=0, child_reads=0;
        const auto grab=[&]{++acquisitions; return true;};
        const auto child=[&]{++child_reads; return PointerViewport{};};
        const auto sample=[&](MouseContact action) {
            return active.apply(action,ipa::pointer_input_view(published,false,child),150,100,grab);
        };
        const auto down=sample(MouseContact::Down);
        check(down==IPAPointerDown && active.dragging && active.x==3.0/8 && active.y==.5 &&
              first.where(active.x,active.y)==first_cell && first.at(3,2)==first_rgba,
              "stationary initial contact must land on the authored 2:1 cell");
        const auto place=[&](PointerViewport v){
            ++placements;
            check(same(published,earlier) && same(v,candidate) && publications==0 &&
                  active.dragging,"placement must not publish before success or clear the contact");
            return true;
        };
        const auto publish=[&](PointerViewport v){++publications; published=v;};
        check(ipa::place_picture_viewport(candidate,place,publish) && same(published,candidate) &&
              active.dragging && active.x==3.0/8 && active.y==.5,
              "successful layout alone must not advance the active contact");
        const auto up=sample(MouseContact::Up);  // Intentionally no movement sample after reflow.
        const auto where=next.where(active.x,active.y);
        check(up==IPAPointerUp && !active.dragging && acquisitions==1 &&
              placements==1 && publications==1 && child_reads==0,
              "stationary parent release produces one terminal phase without new capture");
        check(active.x==(reflow?.25:3.0/8) && active.y==.5 &&
              where==(reflow?reflow_cell:first_cell) &&
              next.at(where.first,where.second)==(reflow?reflow_rgba:first_rgba),
              "release must map to the authored cell for the newly published rectangle");
        ++cases;
        reflows+=reflow;
        held+=!reflow;
    }
    check(cases==12 && reflows==6 && held==6,"stationary release fixture coverage");
    std::printf("picture-stationary-release-cpu: formats=6 trials=%u geometry_changes=%u unchanged=%u\n",cases,reflows,held);
    std::puts("picture-stationary-release-cpu: down_up_phases=24 rgba_anchors=24 captures=12 moves_supplied=0 child_reads=0");
    return 0;
}

int verify_placement_parity() {
    const auto count=bounded_parity();
    check(count==32774,"insufficient deterministic geometry comparisons");
    fake_placement_transaction();
    std::printf("picture-placement-cpu: legacy_equal=%u random=32768 half_edges=6\n",count);
    std::puts("picture-placement-cpu: fake_failure_clears=1 restore_commits=1 invalid_calls_place=0 stale_child_reads=0 cancel_release=1");
    std::puts("picture-placement-cpu: pure geometry and mock callbacks only; no windows or devices");
    return 0;
}

}

int main(int argc,char** argv) {
    try {
        if (argc==2 && std::strcmp(argv[1],"--verify-placement")==0) return verify_placement_parity();
        if (argc==2 && std::strcmp(argv[1],"--verify-stationary-release")==0) return verify_stationary_release();
        const bool sse2=ipa::capture_preview_detail::rgb10_sse2_enabled;
        if (argc!=2 ||
            (std::strcmp(argv[1],sse2?"--expect-sse2":"--expect-scalar")!=0)) {
            std::fputs("unexpected CPU RGB10 implementation\n",stderr);
            return 2;
        }
        geometry_guards();
        const auto picks=layouts_to_pixels();
        check(picks==726,"unexpected composed parent/child lookup count");
        resize_and_cancel();
        std::printf("picture-preview-cpu: layouts=5 formats=6 pixel_pairs=%u rejected_down=120\n",picks);
        std::puts("picture-preview-cpu: resize=ok stale_child_reads=0 cancel=1 refit=ok geometry_guards=10");
        std::printf("picture-preview-cpu: RGB10=%s self-authored pixels only; no windows or devices\n",
                    sse2?"sse2":"scalar-lut");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr,"picture-preview-cpu: %s\n",error.what());
        return 1;
    }
}
