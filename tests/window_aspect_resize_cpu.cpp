// Own synthetic screen coordinates only; no HWND, events or input devices.
#include "window_aspect_resize.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>

namespace {
using namespace ipa::window_aspect;
void need(bool okay,const char* message) {
    if (okay) return;
    std::fprintf(stderr,"window aspect geometry: %s\n",message);
    std::exit(1);
}

// Independent old formula for cases whose chosen frame size and all
// intermediate long operations fit. Never called on the extremal cases.
Rect legacy(unsigned id,Metrics m,Rect a) {
    using W=std::int64_t;
    const W border_x=W(m.frame.right)-m.frame.left-m.client_w;
    const W border_y=W(m.frame.bottom)-m.frame.top-m.client_h+m.bar;
    const double p=double(W(a.right)-a.left-border_x),q=double(W(a.bottom)-a.top-border_y);
    double height=q;
    if (id==1||id==2) height=p/m.aspect;
    else if (id!=3&&id!=6) height=(m.aspect*p+q)/(m.aspect*m.aspect+1.);
    height=(std::max)({height,1.,double(m.min_h-border_y),double(m.min_w-border_x)/m.aspect});
    const W w=(std::max)(1L,std::lround(height*m.aspect))+border_x;
    const W h=std::lround(height)+border_y;
    constexpr bool l[]{true,false,false,true,false,false,true,false};
    constexpr bool t[]{false,false,true,true,true,false,false,false};
    return {l[id-1]?std::int32_t(a.right-w):a.left,t[id-1]?std::int32_t(a.bottom-h):a.top,
            l[id-1]?a.right:std::int32_t(a.left+w),t[id-1]?a.bottom:std::int32_t(a.top+h)};
}
void anchors(unsigned id,Rect before,Rect after) {
    switch (id) {
        case 1: case 7: need(after.right==before.right && after.top==before.top,"left/up anchor");break;
        case 2: case 6: case 8: need(after.left==before.left && after.top==before.top,"top left anchor");break;
        case 3: case 5: need(after.left==before.left && after.bottom==before.bottom,"bottom left anchor");break;
        case 4: need(after.right==before.right && after.bottom==before.bottom,"bottom right anchor");break;
        default: need(false,"edge outside independent anchor table");
    }
}
void run_valid() {
    const std::array<Metrics,3> frames{{
        {{100,100,716,580},600,460,20,120,100,2.},
        {{-74,-23,365,491},439,514,0,180,130,1.},
        {{-444,12,-74,621},340,574,36,270,330,1.},
    }};
    unsigned cases=0;
    for (auto frame:frames) for (const double aspect:{.1171875,.46,.5,1.,1.333333333333,2.,8.5})
    for (unsigned id=1;id<=8;++id) for (int x:{-16000,-900,0,1420}) for (int y:{-9000,-600,0})
    for (int w:{32,120,247,886}) for (int h:{35,181,379,771}) {
        const Rect original{x,y,x+w,y+h};
        auto result=original;
        frame.aspect=aspect;
        need(adjust(Edge(id),frame,result) && result==legacy(id,frame,original),"well-defined ordinary legacy result changed");
        anchors(id,original,result);
        ++cases;
    }
    need(cases==32256,"valid geometry case count");
    auto view=frames[0];
    Rect a{-900,-650,-650,-450};
    need(adjust(Edge::TopLeft,view,a) && a==Rect{-917,-616,-650,-450},"negative-corner orthogonal fit");
    view.min_w=217;view.min_h=120;
    Rect b{-1000,-700,-850,-600};
    need(adjust(Edge::Top,view,b) && b==Rect{-1000,-741,-783,-600},"negative top anchor and half-rounding");
    std::printf("window-aspect-cpu: legacy_exact=%u edges=8 negative_goldens=2\n",cases);
}

void run_extremal() {
    constexpr auto high=(std::numeric_limits<std::int32_t>::max)();
    constexpr auto low=(std::numeric_limits<std::int32_t>::min)();
    constexpr Metrics plain{{0,0,300,200},300,200,0,0,0,1.};
    Rect near{low+10,high-100,low+30,high-80};
    auto two=plain;two.aspect=2.;
    need(adjust(Edge::Right,two,near) && near==Rect{low+10,high-100,low+30,high-90},"valid signed anchors rejected");
    Rect wide{low+8,-50,high-1,-30};
    need(adjust(Edge::Top,plain,wide) && wide==Rect{low+8,-50,low+28,-30},"wide ignored axis used narrow subtraction");
    Rect max{0,-10,high,0};
    need(adjust(Edge::Right,plain,max)&&max==Rect{0,-10,high,high-10},"last allowed signed width rejected");

    auto fractional=plain;fractional.aspect=(double(high)+.25)/2.;
    Rect half{0,-1,1,1};
    need(adjust(Edge::Bottom,fractional,half)&&half==Rect{0,-1,high,1},"fraction below the half step not accepted");
    auto tiny=plain;tiny.aspect=1.e-307;
    Rect small_aspect{100,20,200,22};
    need(adjust(Edge::Bottom,tiny,small_aspect)&&small_aspect==Rect{100,20,101,22},"one-pixel width floor lost");
    Rect inverted{100,20,0,50};
    need(adjust(Edge::Right,tiny,inverted)&&inverted==Rect{100,20,101,21},"legacy minimum must recover negative width");
    need(!edge_code_valid(0)&&!edge_code_valid(9)&&!edge_code_valid(UINT64_MAX)&&
         !edge_code_valid((std::uint64_t(1)<<32)|1u)&&edge_code_valid(1)&&edge_code_valid(8),
         "full-width edge validation must happen before narrowing");

    unsigned rejects=0;
    const auto reject=[&](Edge edge,Metrics m,Rect proposal){
        const auto original=proposal;
        need(!adjust(edge,m,proposal) && proposal==original,"failure changed one or both proposal coordinates");
        ++rejects;
    };
    const Rect small{100,100,140,129};
    for (double bad:{0.,-1.,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()}) {
        auto m=plain;m.aspect=bad;reject(Edge::Left,m,small);
    }
    reject(Edge(0),plain,small);
    reject(Edge(9),plain,small);
    reject(Edge::Bottom,plain,{high-40,0,high-10,90}); // right addition unrepresentable.
    reject(Edge::TopLeft,plain,{low,0,low+18,120}); // left subtraction unrepresentable.
    reject(Edge::BottomRight,plain,{0,high-22,198,high-1}); // x would change and fit, but y overflows.
    auto wide_min=two;wide_min.min_h=high;
    reject(Edge::Bottom,wide_min,small); // rounded active width would not fit signed LONG.
    auto bad=plain;bad.bar=-1; reject(Edge::Bottom,bad,small);
    bad=plain;bad.client_w=-1; reject(Edge::Bottom,bad,small);
    fractional.aspect=(double(high)+.5)/2.;
    reject(Edge::Bottom,fractional,{0,-1,1,1});
    need(rejects==13,"atomic geometry rejection case count");
    std::printf("window-aspect-cpu: signed_edge_success=6 unchanged_on_reject=%u full_edge_range_guard=1 device=0\n",rejects);
}
}
int main() {
    run_valid();
    run_extremal();
    return 0;
}
