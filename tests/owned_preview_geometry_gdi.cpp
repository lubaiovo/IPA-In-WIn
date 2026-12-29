// Windows in-memory presentation control: no HWND, monitor, OS input or guest.
#include <Windows.h>
#include "picture_layout.h"
#include <array>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using Colour=std::array<unsigned char,4>;
using View=ipa::PointerViewport;
constexpr Colour blank{0xDA,0x44,0x87,0xFF};

struct Shape {
    int cw,ch,bar,iw,ih,period;
    double screen_aspect;
    View expected;
};
constexpr std::array shapes{
    Shape{220,140,20,12,6,1,1.5,{20,35,200,125}},
    Shape{144,236,20,6,12,1,2./3.,{18,20,126,236}},
    Shape{197,145,23,2,2,1,1.,{37,23,159,145}},
    Shape{8,9,3,8,4,2,2./3.,{2,5,6,7}},
};
void need(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
bool equal(View a,View b) {
    return a.left==b.left && a.top==b.top && a.right==b.right && a.bottom==b.bottom;
}
Colour authored(int x,int y,int period) {
    x/=period;
    y/=period;
    return {static_cast<unsigned char>(17+x*9+y*3),static_cast<unsigned char>(29+x*2+y*11),
            static_cast<unsigned char>(103+x*8+y*4),255};
}
BITMAPINFO info(int w,int h) {
    BITMAPINFO d{};
    d.bmiHeader.biSize=sizeof(d.bmiHeader);
    d.bmiHeader.biWidth=w;
    d.bmiHeader.biHeight=-h;
    d.bmiHeader.biPlanes=1;
    d.bmiHeader.biBitCount=32;
    d.bmiHeader.biCompression=BI_RGB;
    return d;
}
struct MemoryPicture {
    HDC dc{};
    HBITMAP bitmap{};
    HGDIOBJ placeholder{};
    Colour* pixels{};
    MemoryPicture(int w,int h) {
        try {
            dc=CreateCompatibleDC(nullptr);
            need(dc!=nullptr,"create private memory DC");
            const auto d=info(w,h);
            void* bytes=nullptr;
            bitmap=CreateDIBSection(dc,&d,DIB_RGB_COLORS,&bytes,nullptr,0);
            need(bitmap!=nullptr && bytes!=nullptr,"create top-down memory DIB");
            pixels=static_cast<Colour*>(bytes);
            const auto selected=SelectObject(dc,bitmap);
            need(selected && selected!=HGDI_ERROR,"select private DIB");
            placeholder=selected;
        } catch (...) {
            clean();
            throw;
        }
    }
    void clean() noexcept {
        if(placeholder) SelectObject(dc,placeholder);
        if(bitmap) DeleteObject(bitmap);
        if(dc) DeleteDC(dc);
    }
    ~MemoryPicture() {clean();}
    MemoryPicture(const MemoryPicture&)=delete;
    MemoryPicture& operator=(const MemoryPicture&)=delete;
};
struct Counts {unsigned image{},blank{},touch{};};
void run(const Shape& shape,Counts& n) {
    const auto fit=ipa::fit_picture_viewport(shape.cw,shape.ch,shape.bar,
                                             shape.screen_aspect,double(shape.iw)/shape.ih);
    need(equal(fit,shape.expected),"fitted rectangle differs from authored geometry");
    MemoryPicture target(shape.cw,shape.ch);
    std::fill_n(target.pixels,shape.cw*shape.ch,blank);
    std::vector<Colour> source(shape.iw*shape.ih);
    for(int y=0;y<shape.ih;++y) for(int x=0;x<shape.iw;++x)
        source[y*shape.iw+x]=authored(x,y,shape.period);
    const auto d=info(shape.iw,shape.ih);
    need(SetStretchBltMode(target.dc,COLORONCOLOR)!=0,"set GDI copy scale mode");
    const int fw=fit.right-fit.left, fh=fit.bottom-fit.top;
    const auto rc=StretchDIBits(target.dc,fit.left,fit.top,fw,fh,0,0,shape.iw,shape.ih,
                               source.data(),&d,DIB_RGB_COLORS,SRCCOPY);
    need(rc!=0 && rc!=GDI_ERROR && GdiFlush()!=FALSE,"ordinary GDI memory presentation");
    for(int y=0;y<shape.ch;++y) for(int x=0;x<shape.cw;++x) {
        const bool visible=fit.contains(x,y);
        const auto expected=visible
            ? authored((x-fit.left)*shape.iw/fw,(y-fit.top)*shape.ih/fh,shape.period)
            : blank;
        const auto& rendered=target.pixels[y*shape.cw+x];
        need(std::equal(expected.begin(),expected.begin()+3,rendered.begin()),
             "GDI pixel differs from authored scale, channel order or border");
        if (visible) ++n.image; else ++n.blank;
    }
    for(const auto point : {std::array{fit.left,fit.top},
                            std::array{fit.left+fw/2,fit.top+fh/2},
                            std::array{fit.right-1,fit.bottom-1}}) {
        ipa::PointerContact pointer;
        const int x=point[0],y=point[1];
        need(pointer.apply(ipa::MouseContact::Down,fit,x,y)==IPAPointerDown,
             "in-memory contact did not hit the displayed pixel");
        const auto sample=authored(int(pointer.x*shape.iw),int(pointer.y*shape.ih),shape.period);
        const auto& drawn=target.pixels[y*shape.cw+x];
        need(std::equal(sample.begin(),sample.begin()+3,drawn.begin()),"contact hit different displayed content");
        ++n.touch;
    }
    ipa::PointerContact pointer;
    for(const auto point : {std::array{fit.right,fit.top},std::array{fit.left,fit.bottom},
                            std::array{fit.left-1,fit.top},std::array{fit.left,fit.top-1}})
        need(!pointer.apply(ipa::MouseContact::Down,fit,point[0],point[1]),"margin or exclusive edge accepted");
}
}
int main() {
    try {
        Counts n{};
        for(const auto& shape:shapes) run(shape,n);
        need(!ipa::fit_picture_viewport(20,10,10,1.0).valid() &&
             !ipa::fit_picture_viewport(20,10,-1,1.0).valid() &&
             !ipa::fit_picture_viewport(20,10,0,0.0).valid(),"invalid layout returned a viewport");
        std::printf("owned-gdi-preview: cases=%zu image_pixels=%u margin_pixels=%u matching_contacts=%u edge_rejections=%zu invalid_layouts=3 window=0 os_input=0 gpu=0\n",
                    shapes.size(),n.image,n.blank,n.touch,shapes.size()*4);
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"owned-gdi-preview: %s\n",e.what());
        return 1;
    }
}
