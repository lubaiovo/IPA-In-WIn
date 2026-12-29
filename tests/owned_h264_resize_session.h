// Included only into the isolated owned H.264 test translation unit.
struct ResizePass {
    int scale,x,bar;
};
constexpr std::array session_passes{
    ResizePass{3,9,31},ResizePass{1,21,9},ResizePass{2,3,20},
    ResizePass{1,11,53},ResizePass{3,2,6},
};
struct SessionCounts {
    std::size_t visible{},margins{},cleared{};
    unsigned sessions{},presents{},old_area_controls{},old_frame_controls{},pending_at_stop{};
    unsigned ready{},destroyed{},release_errors{},frames{};
};
using SessionPixel=std::array<BYTE,4>;
constexpr SessionPixel session_margin{219,39,133,255};

BITMAPINFO session_info(int w,int h) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize=sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth=w;
    bi.bmiHeader.biHeight=-h;
    bi.bmiHeader.biPlanes=1;
    bi.bmiHeader.biBitCount=32;
    bi.bmiHeader.biCompression=BI_RGB;
    return bi;
}

class SessionDib {
public:
    static constexpr int width=330,height=242;
    explicit SessionDib(SessionCounts& count) : counts(count) {
        try {
            dc=CreateCompatibleDC(nullptr);
            need(dc!=nullptr,"open private H.264 session memory DC");
            const auto bi=session_info(width,height);
            void* storage=nullptr;
            dib=CreateDIBSection(dc,&bi,DIB_RGB_COLORS,&storage,nullptr,0);
            need(dib && storage,"open private H.264 session DIB");
            data=static_cast<SessionPixel*>(storage);
            const auto selected=SelectObject(dc,dib);
            need(selected && selected!=HGDI_ERROR,"select private H.264 session DIB");
            previous=selected;
            need(SetStretchBltMode(dc,COLORONCOLOR)!=0,"set memory scale mode");
            std::fill_n(data,std::size_t(width)*height,session_margin);
            ++counts.ready;
            live=true;
        } catch(...) {
            release();
            throw;
        }
    }
    SessionDib(const SessionDib&)=delete;
    SessionDib& operator=(const SessionDib&)=delete;
    ~SessionDib(){release();}

    void clear(ipa::PointerViewport prior) {
        if (!prior.valid()) return;
        for(int y=prior.top;y<prior.bottom;++y)
            std::fill(data+std::size_t(y)*width+prior.left,
                      data+std::size_t(y)*width+prior.right,session_margin);
    }
    void present(const std::vector<SessionPixel>& pixels, unsigned w, unsigned h,
                 ipa::PointerViewport v) {
        const auto bi=session_info(int(w),int(h));
        const auto rc=StretchDIBits(dc,v.left,v.top,v.right-v.left,v.bottom-v.top,0,0,int(w),int(h),
                                   pixels.data(),&bi,DIB_RGB_COLORS,SRCCOPY);
        need(rc!=0 && rc!=GDI_ERROR && GdiFlush()!=FALSE,"GDI draws authored session frame");
    }
    struct Mismatches {std::size_t image{},margin{},old{};};
    Mismatches compare(const std::vector<SessionPixel>& pixels,unsigned w,ipa::PointerViewport view,
                       int scale,ipa::PointerViewport prior,SessionCounts* result=nullptr) const {
        Mismatches mismatch{};
        for(int y=0;y<height;++y) for(int x=0;x<width;++x) {
            const auto& actual=data[std::size_t(y)*width+x];
            const bool inside=view.contains(x,y);
            const auto& want=inside ? pixels[std::size_t((y-view.top)/scale)*w+(x-view.left)/scale] : session_margin;
            const bool different=!std::equal(actual.begin(),actual.begin()+3,want.begin());
            if (inside) {
                mismatch.image+=different;
                if(result) ++result->visible;
            } else {
                mismatch.margin+=different;
                mismatch.old+=different && prior.contains(x,y);
                if(result) {
                    ++result->margins;
                    result->cleared+=prior.contains(x,y);
                }
            }
        }
        return mismatch;
    }
private:
    void release() noexcept {
        if(previous) {
            const auto old=SelectObject(dc,previous);
            counts.release_errors+=!old || old==HGDI_ERROR;
        }
        if(dib) counts.release_errors+=!DeleteObject(dib);
        if(dc) counts.release_errors+=!DeleteDC(dc);
        if(live) ++counts.destroyed;
    }
    SessionCounts& counts;
    HDC dc=nullptr;
    HBITMAP dib=nullptr;
    HGDIOBJ previous=nullptr;
    SessionPixel* data=nullptr;
    bool live=false;
};

std::vector<SessionPixel> session_colours(const Frame& frame) {
    std::vector<SessionPixel> pixels(std::size_t(frame.width)*frame.height);
    ipa::video_color::nv12_to_bgra(frame,frame.width,frame.height,reinterpret_cast<BYTE*>(pixels.data()),
                                  frame.width*4,{});
    return pixels;
}

void verify_stop_reopen_resize() {
    const Mf local_mf;
    const auto clip=encode({96,64,12,1,2});
    SessionCounts n{};
    owned_h264_wic::Totals wic{};
    std::vector<SessionPixel> last_image;
    constexpr unsigned generations=6;
    DWORD gdi_before=0,gdi_after=0,active_first=0;
    for(unsigned generation=0;generation<generations;++generation) {
        // A fresh real software decoder uses the SAME authored bitstream, but
        // strictly disjoint timestamps and a different selected picture.
        auto decoder=open(clip);
        const Key first=8'000'000+generation*6'000'000;
        std::vector<Frame> out;
        for(const auto& u:clip.units) input(*decoder,u,first+u.ordinal*frame_ticks,out,"reopen");
        const auto before_drain=out.size();
        std::string why;
        need(decoder->drain(out,why) && out.size()==clip.s.n && before_drain==out.size(),
             "fresh decoder emits every picture with its input: "+why);
        std::sort(out.begin(),out.end(),[](const Frame& a,const Frame& b){return a.key<b.key;}); // to presentation order
        for(unsigned i=0;i<out.size();++i) {
            need(out[i].key==first+i*frame_ticks,"stale or duplicated decoded picture timestamp");
            verify(clip.s,i,out[i]);
            ++n.frames;
        }
        const auto& frame=out[(generation*5+1)%clip.s.n];
        owned_h264_wic::verify(frame,wic);
        auto source=session_colours(frame);
        {
            const auto count_before=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
            if (!generation) gdi_before=count_before;
            SessionDib canvas(n);
            const auto count_live=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
            if (!generation) active_first=count_live;
            if (gdi_before || active_first)
                need(count_live==gdi_before+2 && count_before==gdi_before,"GDI handle accumulation or absent real buffer");
            ipa::PointerViewport prior{};
            if(!last_image.empty()) {
                const auto same=std::equal(last_image.begin(),last_image.end(),source.begin());
                need(!same,"fixture cannot reveal a stale session picture");
                const auto probe=ipa::fit_picture_viewport(100,75,11,1.5);
                canvas.present(last_image,frame.width,frame.height,probe);
                const auto wrong=canvas.compare(source,frame.width,probe,1,{});
                // Use an exact-size probe; the 96x64 fixture and 100x75
                // canvas leave two columns either side and no extra row.
                need(wrong.image>0 && wrong.margin==0,"old generation negative control must fail image only");
                ++n.old_frame_controls;
                canvas.clear(probe);
            }
            for(std::size_t step=0;step<session_passes.size();++step) {
                const auto [scale,x,bar]=session_passes[step];
                const int w=int(frame.width)*scale,h=int(frame.height)*scale;
                const auto view=ipa::fit_picture_viewport(w+2*x+1,h+bar,bar,double(frame.width)/frame.height);
                need(view.left==x && view.top==bar && view.right==x+w && view.bottom==bar+h &&
                     view.right<=SessionDib::width && view.bottom<=SessionDib::height,
                     "positive resize has the authored aspect and offset");
                if(step==1) {
                    // Deliberately leave the larger prior footprint once
                    // to demonstrate that the exact margin oracle notices.
                    canvas.present(source,frame.width,frame.height,view);
                    const auto wrong=canvas.compare(source,frame.width,view,scale,prior);
                    need(wrong.image==0 && wrong.margin>0 && wrong.old==wrong.margin,
                         "skip-clear negative control must fail old margin only");
                    ++n.old_area_controls;
                }
                canvas.clear(prior);
                canvas.present(source,frame.width,frame.height,view);
                const auto observed=canvas.compare(source,frame.width,view,scale,prior,&n);
                need(!observed.image && !observed.margin,"continuous resize pixels or margins differ");
                prior=view;
                ++n.presents;
            }
        }
        gdi_after=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
        if (gdi_before || active_first)
            need(gdi_after==gdi_before,"Windows GDI handles not back to process baseline");
        // Put real pictures back in flight, then close without calling drain.
        // The next real decoder must never return these timestamps or pixels.
        std::vector<Frame> pending;
        for(unsigned i=0;i<4;++i) input(*decoder,clip.units[i],first+5'000'000+i,pending,"stop pending");
        need(pending.size()==4,"stops in the middle of a group");
        n.pending_at_stop+=unsigned(pending.size());
        decoder.reset();
        last_image=std::move(source);
        ++n.sessions;
    }
    need(n.sessions==generations && n.ready==generations && n.destroyed==generations &&
         n.release_errors==0 && n.frames==generations*clip.s.n && n.presents==generations*session_passes.size() &&
         n.old_area_controls==generations && n.old_frame_controls==generations-1 &&
         n.pending_at_stop>=generations && wic.frames==generations,"complete stop/reopen lifecycle coverage");
    std::printf("owned-h264-reopen: sessions=%u frames=%u resizes=%u image_pixels=%zu margin_pixels=%zu cleared_old=%zu pending_at_stop=%u old_area_controls=%u old_frame_controls=%u gdi_open=%u gdi_close=%u release_errors=%u gdi_measured=%u window=0 gpu=0\n",
                n.sessions,n.frames,n.presents,n.visible,n.margins,n.cleared,n.pending_at_stop,
                n.old_area_controls,n.old_frame_controls,n.ready,n.destroyed,n.release_errors,
                unsigned(gdi_before || active_first));
}
