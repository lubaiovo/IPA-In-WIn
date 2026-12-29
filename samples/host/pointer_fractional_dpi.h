#pragma once

// Owned offline fixtures: physical client coordinates, never an HWND or OS input.
#include "picture_layout.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <stdexcept>

namespace owned_pointer_dpi {
using ipa::MouseContact;
using ipa::PointerContact;
using ipa::PointerViewport;

struct Point { int x, y; };
struct Size { int width, height; };
struct Fit {
    int dpi;
    Size client_px;
    int bar_px;
    PointerViewport picture_px;
};
struct Profile {
    const char* name;
    Size client_dip;
    Size screen;
    Size drawable; // width 0 means no override, just as in the host
    std::array<Fit,5> fits;
};

// Fixed reference rectangles worked out using pixel rounding and centered
// integer margins. Odd pixels and title heights at .5 DIPs are intentional.
constexpr Profile profiles[]{
    {"portrait", {571,868}, {390,844}, {}, {{
        { 96,{ 571, 868},38,{ 93,38,477, 868}},
        {120,{ 714,1085},48,{117,48,596,1085}},
        {144,{ 857,1302},57,{141,57,716,1301}},
        {168,{ 999,1519},67,{164,67,835,1519}},
        {192,{1142,1736},76,{187,76,954,1736}}
    }}},
    {"landscape", {931,537}, {844,390}, {}, {{
        { 96,{ 931, 537},38,{0, 72, 931, 502}},
        {120,{1164, 671},48,{0, 90,1164, 628}},
        {144,{1397, 806},57,{0,108,1397, 754}},
        {168,{1629, 940},67,{0,127,1629, 880}},
        {192,{1862,1074},76,{0,145,1861,1005}}
    }}},
    {"wide-drawable", {731,833}, {390,844}, {16,9}, {{
        { 96,{ 731, 833},38,{182,332, 549, 538}},
        {120,{ 914,1041},48,{227,415, 686, 673}},
        {144,{1097,1250},57,{273,498, 824, 808}},
        {168,{1279,1458},67,{318,581, 961, 943}},
        {192,{1462,1666},76,{363,664,1098,1077}}
    }}},
};

inline void check(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }
inline int width(PointerViewport v) { return v.right-v.left; }
inline int height(PointerViewport v) { return v.bottom-v.top; }
inline bool same(PointerViewport a, PointerViewport b) {
    return a.left==b.left && a.top==b.top && a.right==b.right && a.bottom==b.bottom;
}
inline int physical(int dip, int dpi) { return (dip*dpi+48)/96; }
inline double aspect(Size s) { return static_cast<double>(s.width)/s.height; }

struct Layout {
    PointerViewport published{}, child{};
    unsigned reads=0, placements=0;
    void update(const Profile& p, const Fit& f, bool collapse=false) {
        const auto w=physical(p.client_dip.width,f.dpi), h=physical(p.client_dip.height,f.dpi);
        const auto bar=physical(38,f.dpi);
        check(w==f.client_px.width && h==f.client_px.height && bar==f.bar_px,"fixture pixel size or caption rounding");
        const auto candidate=ipa::fit_picture_viewport(w,collapse ? bar : h,bar,aspect(p.screen),
                                                       p.drawable.width ? aspect(p.drawable) : 0.0);
        check(same(candidate,collapse ? PointerViewport{} : f.picture_px),"fitted picture differs from reference");
        const auto old=published;
        const auto count=placements;
        const bool placed=ipa::place_picture_viewport(candidate,[&](PointerViewport v){
            check(same(old,published),"published viewport changed before placement finished");
            child={0,0,width(v),height(v)};
            ++placements;
            return true;
        },[&](PointerViewport v){ published=v; });
        check(placed==!collapse && placements==count+unsigned(!collapse) &&
              same(published,candidate),"expected fit and publication");
    }
    Point receiving(bool on_child, Point parent) const {
        if (!on_child) return parent;
        return {parent.x-published.left,parent.y-published.top};
    }
    PointerViewport view(bool on_child) {
        const auto before=reads;
        const auto v=ipa::pointer_input_view(published,on_child,[&]{ ++reads; return child; });
        check(reads==before+unsigned(on_child && published.valid()),"parent or stale child read");
        return v;
    }
};

inline void verify_position(const PointerContact& contact, PointerViewport expected, Point pixel) {
    constexpr double noise=1e-10; // compute the coordinate back in pixels, not via the host division
    check(std::abs(contact.x*width(expected)-(pixel.x-expected.left))<noise &&
          std::abs(contact.y*height(expected)-(pixel.y-expected.top))<noise,"wrong client-to-picture point");
}
inline Point relative_pixel(PointerViewport v, int x16, int y16) {
    return {v.left+(width(v)*x16+8)/16,v.top+(height(v)*y16+8)/16};
}
inline Point synthetic_origin(int dpi) { return {-905+(dpi-96)/6,47-(dpi-96)/8}; }

inline int verify() {
    unsigned fits=0, receiver_layouts=0, taps=0, rejected=0, stationary=0, changed=0, drags=0, restored=0;
    const char* profile=nullptr;
    int first=0,second=0;
    try {
        for (const auto& p:profiles) {
            profile=p.name;
            for (const auto& f:p.fits) {
                first=f.dpi; second=0;
                Layout layout;
                layout.update(p,f);
                ++fits;
                for (const bool child:{false,true}) {
                    second=0;
                    ++receiver_layouts;
                    PointerContact contact;
                    unsigned acquired=0;
                    const auto acquire=[&]{ ++acquired; return true; };
                    const auto send=[&](MouseContact action, Point at){
                        const auto where=layout.receiving(child,at);
                        return contact.apply(action,layout.view(child),where.x,where.y,acquire);
                    };
                    const auto v=f.picture_px;
                    const auto center=relative_pixel(v,8,8);
                    const Point outside[]{ {v.left-1,center.y},{center.x,v.top-1},{v.right,center.y},
                                            {center.x,v.bottom},{center.x,f.bar_px-1} };
                    for (const auto at:outside) {
                        check(send(MouseContact::Down,at)==0 && !contact.dragging && !acquired,
                              "caption or exclusive picture margin started a contact");
                        ++rejected;
                    }
                    const auto tap=[&](Point at){
                        check(send(MouseContact::Down,at)==IPAPointerDown && contact.dragging,"tap down");
                        verify_position(contact,v,at);
                        check(send(MouseContact::Up,at)==IPAPointerUp && !contact.dragging,"tap up");
                        verify_position(contact,v,at);
                        ++taps;
                    };
                    tap({v.left,v.top});
                    tap({v.right-1,v.bottom-1});
                    for (int y:{1,3,8,11,15}) for (int x:{1,3,8,11,15}) {
                        const auto at=relative_pixel(v,x,y);
                        tap(at);
                        check(std::abs(16*contact.x-x)<=8.0/width(v)+1e-12 &&
                              std::abs(16*contact.y-y)<=8.0/height(v)+1e-12,"DPI sample exceeded half-pixel quantization");
                    }
                    check(acquired==27,"capture acquired only once per tap");

                    check(send(MouseContact::Down,center)==IPAPointerDown,"press before collapse");
                    layout.update(p,f,true);
                    const auto old_reads=layout.reads;
                    check(!layout.view(child).valid() && old_reads==layout.reads,"collapse kept stale geometry");
                    ipa::PointerLayoutLoss loss;
                    check(loss.defer(contact),"active contact did not record layout loss");
                    layout.update(p,f);
                    unsigned ends=0, releases=0;
                    auto end=[&](unsigned phase) {
                        check(!contact.dragging && phase==IPAPointerCancel,"collapse did not cancel before emit");
                        ++ends;
                    };
                    auto release=[&]{ check(ends==1,"collapse released before end"); ++releases; };
                    loss.finish(contact,end,release);
                    loss.finish(contact,end,release);
                    check(ends==1 && releases==1 && send(MouseContact::Up,center)==0 &&
                          send(MouseContact::Down,center)==IPAPointerDown &&
                          send(MouseContact::Up,center)==IPAPointerUp,"restored layout could not take the next click");
                    ++restored;

                    for (const auto& to:p.fits) {
                        if (f.dpi==to.dpi) continue;
                        second=to.dpi;
                        const auto before_capture=acquired;
                        const auto a=synthetic_origin(f.dpi), b=synthetic_origin(to.dpi);
                        const auto original=relative_pixel(v,6,7);
                        const Point unchanged_on_screen{a.x+original.x-b.x,a.y+original.y-b.y};
                        check(send(MouseContact::Down,original)==IPAPointerDown,"stationary start");
                        verify_position(contact,v,original);
                        const auto down_x=contact.x, down_y=contact.y;
                        layout.update(p,to);
                        check(send(MouseContact::Up,unchanged_on_screen)==IPAPointerUp && !contact.dragging,
                              "stationary release without a move was lost");
                        verify_position(contact,to.picture_px,unchanged_on_screen);
                        changed+=unsigned(std::abs(down_x-contact.x)>1e-6 || std::abs(down_y-contact.y)>1e-6);
                        ++stationary;

                        layout.update(p,f);
                        check(send(MouseContact::Down,original)==IPAPointerDown,"drag start");
                        const auto old_x=contact.x, old_y=contact.y;
                        layout.update(p,to);
                        const auto next=to.picture_px;
                        const Point outside_drag{next.right+11,next.top-9};
                        check(send(MouseContact::Move,outside_drag)==IPAPointerMove && contact.dragging &&
                              contact.x>1 && contact.y<0,"captured move outside after DPI change");
                        verify_position(contact,next,outside_drag);
                        const auto reentry=relative_pixel(next,6,7);
                        check(send(MouseContact::Up,reentry)==IPAPointerUp && !contact.dragging,"release after reentry");
                        verify_position(contact,next,reentry);
                        check(std::abs(contact.x-old_x)<=.5/width(v)+.5/width(next)+1e-12 &&
                              std::abs(contact.y-old_y)<=.5/height(v)+.5/height(next)+1e-12,
                              "same target shifted more than one quantization per layout");
                        check(send(MouseContact::Up,reentry)==0,"duplicate release");
                        check(acquired==before_capture+2,"a reflow reacquired or lost pointer capture");
                        ++drags;
                        layout.update(p,f);
                    }
                }
            }
        }
        check(fits==15 && receiver_layouts==30 && taps==810 && rejected==150 && stationary==120 &&
              changed==120 && drags==120 && restored==30,"incomplete offline matrix");
        std::printf("owned-fractional-dpi: layouts=%u receivers=%u taps=%u rejected=%u stationary_reflows=%u remapped=%u drag_reflows=%u collapse_recovery=%u\n",
                    fits,receiver_layouts,taps,rejected,stationary,changed,drags,restored);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"owned-fractional-dpi: %s DPI=%d->%d: %s\n",profile,first,second,e.what());
        return 13;
    }
}
} // namespace owned_pointer_dpi
