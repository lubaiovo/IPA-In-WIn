#pragma once

// Opt-in Windows host test. No guest, GPU, filesystem image, or external media.
#include "frame_capture_bmp.h"
#include "picture_layout.h"
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <limits>

namespace owned_h264_wic {
using Microsoft::WRL::ComPtr;
struct Totals {
    std::size_t frames{}, bytes{}, sentinels{}, row_controls{}, channel_controls{};
    unsigned max_reference_error{};
    std::size_t resize_pixels{},resize_margins{},resize_cleared{},resize_contacts{};
};

inline void need(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

inline void check(HRESULT hr, const char* step) {
    if (FAILED(hr)) {
        char message[144]{};
        std::snprintf(message, sizeof message, "%s HRESULT=0x%08lx", step,
                      static_cast<unsigned long>(hr));
        throw std::runtime_error(message);
    }
}


inline void verify_resize(unsigned w,unsigned h,const BYTE* wic_bgr,
                          const std::vector<BYTE>& colours,Totals& sum) {
    // Private memory only. Reuse one backing DIB for the two logical sizes.
    const int cw=int(w*3+21),ch=int(h*3+33);
    using Pixel=std::array<BYTE,4>;
    const Pixel blank{0xDA,0x44,0x87,0xFF};
    const auto descriptor=[](int width,int height) {
        BITMAPINFO d{};
        d.bmiHeader.biSize=sizeof(d.bmiHeader);
        d.bmiHeader.biWidth=width;
        d.bmiHeader.biHeight=-height;
        d.bmiHeader.biPlanes=1;
        d.bmiHeader.biBitCount=32;
        d.bmiHeader.biCompression=BI_RGB;
        return d;
    };
    struct Canvas {
        HDC dc=nullptr;
        HBITMAP bitmap=nullptr;
        HGDIOBJ saved=nullptr;
        ~Canvas() {
            if(saved && saved!=HGDI_ERROR) SelectObject(dc,saved);
            if(bitmap) DeleteObject(bitmap);
            if(dc) DeleteDC(dc);
        }
    } canvas;
    canvas.dc=CreateCompatibleDC(nullptr);
    need(canvas.dc!=nullptr,"private memory resize DC");
    auto canvas_info=descriptor(cw,ch);
    void* storage=nullptr;
    canvas.bitmap=CreateDIBSection(canvas.dc,&canvas_info,DIB_RGB_COLORS,&storage,nullptr,0);
    need(canvas.bitmap && storage,"private resize DIB");
    canvas.saved=SelectObject(canvas.dc,canvas.bitmap);
    need(canvas.saved && canvas.saved!=HGDI_ERROR,"select resize DIB");
    auto* output=static_cast<Pixel*>(storage);
    std::fill_n(output,std::size_t(cw)*ch,blank);
    need(SetStretchBltMode(canvas.dc,COLORONCOLOR)!=0,"GDI resize mode");
    std::vector<Pixel> source(std::size_t(w)*h);
    for(std::size_t i=0;i<source.size();++i)
        source[i]={wic_bgr[i*3],wic_bgr[i*3+1],wic_bgr[i*3+2],255};
    const auto source_info=descriptor(int(w),int(h));
    const double aspect=double(w)/h;
    const auto large=ipa::fit_picture_viewport(int(2*w+10),int(2*h+17),17,aspect);
    const auto compact=ipa::fit_picture_viewport(int(w+11),int(h+8),8,aspect);
    need(large.left==5 && large.top==17 && large.right==5+int(2*w) &&
         large.bottom==17+int(2*h),"exact expanded viewport");
    need(compact.left==5 && compact.top==8 && compact.right==5+int(w) &&
         compact.bottom==8+int(h),"exact resized viewport");
    const auto sample=[&](unsigned x,unsigned y) {
        const auto i=(std::size_t(y)*w+x)*4;
        return Pixel{colours[i],colours[i+1],colours[i+2],255};
    };
    const auto compare=[&](ipa::PointerViewport view,unsigned scale,ipa::PointerViewport prior) {
        const auto rc=StretchDIBits(canvas.dc,view.left,view.top,view.right-view.left,view.bottom-view.top,
                                   0,0,int(w),int(h),source.data(),&source_info,DIB_RGB_COLORS,SRCCOPY);
        need(rc!=0 && rc!=GDI_ERROR && GdiFlush()!=FALSE,"stretch decoded image in memory");
        for(int y=0;y<ch;++y) for(int x=0;x<cw;++x) {
            const bool in=view.contains(x,y);
            const auto want=in ? sample(unsigned(x-view.left)/scale,unsigned(y-view.top)/scale) : blank;
            const auto& actual=output[std::size_t(y)*cw+x];
            need(std::equal(want.begin(),want.begin()+3,actual.begin()),"resized decoded pixels or margin");
            if (in) ++sum.resize_pixels;
            else {
                ++sum.resize_margins;
                if (prior.contains(x,y)) ++sum.resize_cleared;
            }
        }
        for(const auto pt : {std::array{view.left,view.top}, std::array{view.left+int(w*scale/2),view.top+int(h*scale/2)},
                             std::array{view.right-1,view.bottom-1}}) {
            ipa::PointerContact pointer;
            need(pointer.apply(ipa::MouseContact::Down,view,pt[0],pt[1])==IPAPointerDown,"resize contact in viewport");
            const auto intended=sample(unsigned(pointer.x*w),unsigned(pointer.y*h));
            const auto& visible=output[std::size_t(pt[1])*cw+pt[0]];
            need(std::equal(intended.begin(),intended.begin()+3,visible.begin()),"resize contact visual mismatch");
            ++sum.resize_contacts;
        }
    };
    compare(large,2,{});
    // Test-owned painter explicitly clears the old footprint, not a claim
    // about clearing behavior in the actual simulated window compositor.
    for(int y=large.top;y<large.bottom;++y)
        std::fill(output+std::size_t(y)*cw+large.left,output+std::size_t(y)*cw+large.right,blank);
    compare(compact,1,large);
}

inline void verify(const ipa::HostVideoDecoder::Frame& decoded, Totals& sum) {
    constexpr BYTE sentinel=0xA5;
    const auto w=decoded.width, h=decoded.height, pitch=decoded.stride;
    need(w>1 && h>1 && w<=128 && h<=80 && !(w%2) && !(h%2) && pitch>=w &&
         decoded.luma.size()==std::size_t(pitch)*h &&
         decoded.chroma.size()==std::size_t(pitch)*(h/2), "unexpected owned decoded geometry");

    std::vector<BYTE> bgra(std::size_t(w)*h*4,sentinel);
    ipa::video_color::nv12_to_bgra(decoded,w,h,bgra.data(),w*4,{});
    const auto colours=bgra;

    D3D12_RESOURCE_DESC desc{};
    desc.Width=w;
    desc.Height=h;
    desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM;
    const auto header=ipa::prepare_capture_bmp32(desc,bgra);
    need(header.image_bytes==bgra.size(), "BMP encoded extent");
    std::vector<BYTE> bmp(header.bytes.begin(),header.bytes.end());
    bmp.insert(bmp.end(),bgra.begin(),bgra.end());

    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr,TRUE,stream.GetAddressOf()), "BMP stream");
    ULONG wrote=0;
    check(stream->Write(bmp.data(),static_cast<ULONG>(bmp.size()),&wrote), "write BMP stream");
    need(wrote==bmp.size(), "short BMP stream");
    check(stream->Seek(LARGE_INTEGER{},STREAM_SEEK_SET,nullptr), "rewind BMP stream");

    ComPtr<IWICBitmapDecoder> reader;
    check(CoCreateInstance(CLSID_WICBmpDecoder,nullptr,CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(reader.GetAddressOf())), "Windows BMP decoder");
    check(reader->Initialize(stream.Get(),WICDecodeMetadataCacheOnLoad), "decode BMP in memory");
    GUID format{};
    UINT frames=0,width=0,height=0;
    check(reader->GetContainerFormat(&format),"read BMP container");
    check(reader->GetFrameCount(&frames),"read BMP frame count");
    need(IsEqualGUID(format,GUID_ContainerFormatBmp) && frames==1,"one BMP frame");
    ComPtr<IWICBitmapFrameDecode> frame;
    check(reader->GetFrame(0,frame.GetAddressOf()),"open BMP frame");
    check(frame->GetSize(&width,&height),"read BMP size");
    need(width==w && height==h,"BMP visible dimensions");
    ComPtr<IWICFormatConverter> converter;
    check(CoCreateInstance(CLSID_WICDefaultFormatConverter,nullptr,CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(converter.GetAddressOf())),"Windows format converter");
    check(converter->Initialize(frame.Get(),GUID_WICPixelFormat24bppBGR,WICBitmapDitherTypeNone,
                                nullptr,0.0,WICBitmapPaletteTypeCustom),"read BGR24");
    WICPixelFormatGUID converted{};
    check(converter->GetPixelFormat(&converted),"read BGR24 format");
    need(IsEqualGUID(converted,GUID_WICPixelFormat24bppBGR),"exact BGR24 format");

    bool row_control=false,channel_control=false;
    // Compare tight and explicitly padded output. Offset the output pointer to
    // keep canaries at both ends, and don't interpret the BMP high byte as alpha.
    for (const UINT out_pitch : {w*3,w*3+5}) {
        const UINT bytes=out_pitch*h;
        std::vector<BYTE> storage(std::size_t(bytes)+2,sentinel);
        BYTE* pixels=storage.data()+1;
        check(converter->CopyPixels(nullptr,out_pitch,bytes,pixels),"copy decoded pixels");
        need(storage.front()==sentinel && storage.back()==sentinel,"output extent canary");
        sum.sentinels+=2;
        for (UINT y=0; y<h; ++y) {
            for (UINT x=0; x<w; ++x) {
                const auto src=std::size_t(y)*w*4+x*4;
                const auto flipped=std::size_t(h-1-y)*w*4+x*4;
                const auto luma=std::size_t(y)*pitch+x;
                const auto uv=std::size_t(y/2)*pitch+(x&~1u);
                const auto ref=owned_nv12_bgra::reference(
                    decoded.luma[luma],{decoded.chroma[uv],decoded.chroma[uv+1]},false,false);
                need(colours[src+3]==255,"source colour stage produces opaque BGRA");
                for (UINT c=0; c<3; ++c) {
                    const auto actual=pixels[std::size_t(y)*out_pitch+x*3+c];
                    need(actual==colours[src+c],"WIC changed colour byte or visible row order");
                    const auto error=unsigned(std::abs(int(actual)-int(ref[c])));
                    sum.max_reference_error=std::max(sum.max_reference_error,error);
                    need(error<=1,"decoded pixel exceeds independent BT.601 rounding tolerance");
                    row_control|=actual!=colours[flipped+c];
                    channel_control|=actual!=colours[src+2-c];
                    ++sum.bytes;
                }
            }
            for (UINT x=w*3; x<out_pitch; ++x) {
                need(pixels[std::size_t(y)*out_pitch+x]==sentinel,"padded destination row changed");
                ++sum.sentinels;
            }
        }
        if (out_pitch==w*3) verify_resize(w,h,pixels,colours,sum);
    }
    need(row_control && channel_control,"fixture cannot detect an upside-down or swapped image");
    sum.row_controls+=row_control;
    sum.channel_controls+=channel_control;
    ++sum.frames;
}
} // namespace owned_h264_wic
