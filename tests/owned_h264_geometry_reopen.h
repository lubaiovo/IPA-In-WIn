// Independent software-media test: one private memory DIB survives several
// ordinary decoder lifetimes with different visible/coded geometries.
void verify_geometry_reopen() {
    const Mf local_mf;
    const std::array clips{
        encode({96,64,12,1,2}),
        encode({94,58,12,4,2}),
        encode({126,70,12,7,2}),
    };
    constexpr std::array<unsigned,6> sequence{0,1,2,0,2,1};
    constexpr std::array passes{
        ResizePass{2,9,31},ResizePass{1,21,9},
        ResizePass{2,3,20},ResizePass{1,11,53},
    };
    SessionCounts n{};
    owned_h264_wic::Totals wic{};
    unsigned contacts=0,geometry_changes=0,cropped_sessions=0;
    const auto before=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    DWORD active=0;
    {
        SessionDib canvas(n);
        active=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
        if(before || active)
            need(active==before+2,"private shared DIB accounts for exactly two GDI objects");
        ipa::PointerViewport prior{};
        for(unsigned generation=0;generation<sequence.size();++generation) {
            const auto& clip=clips[sequence[generation]];
            auto decoder=open(clip);
            const Key first=40'000'000+generation*7'000'000;
            std::vector<Frame> out;
            for(const auto& u:clip.units)
                input(*decoder,u,first+u.ordinal*frame_ticks,out,"geometry-reopen");
            const auto before_drain=out.size();
            std::string why;
            need(decoder->drain(out,why) && out.size()==clip.s.n && before_drain==out.size(),
                 "different-geometry decoder emits every picture with its input: "+why);
            std::sort(out.begin(),out.end(),[](const Frame& a,const Frame& b){return a.key<b.key;}); // to presentation order
            for(unsigned i=0;i<out.size();++i) {
                need(out[i].key==first+i*frame_ticks,
                     "new geometry/session has no old presentation timestamp");
                verify(clip.s,i,out[i]);
                ++n.frames;
            }
            if(generation) {
                const auto& old=clips[sequence[generation-1]].s;
                need(old.w!=clip.s.w || old.h!=clip.s.h,"fixture changes visible geometry every reopen");
                ++geometry_changes;
            }
            cropped_sessions+=(clip.s.w%16!=0 || clip.s.h%16!=0);
            const unsigned ordinal=(generation*5+1)%clip.s.n;
            const auto& frame=out[ordinal];
            owned_h264_wic::verify(frame,wic);
            const auto source=session_colours(frame);
            for(std::size_t step=0;step<passes.size();++step) {
                const auto [scale,x,bar]=passes[step];
                const int w=int(frame.width)*scale,h=int(frame.height)*scale;
                const auto view=ipa::fit_picture_viewport(w+2*x+1,h+bar,bar,
                                                         double(frame.width)/frame.height);
                need(view.left==x && view.top==bar && view.right==x+w && view.bottom==bar+h &&
                     view.right<=SessionDib::width && view.bottom<=SessionDib::height,
                     "geometry reopen fits exact visible size rather than coded padding");
                if(step==0) {
                    canvas.clear(prior);
                    const auto wrong_source=session_colours(out[(ordinal+1)%clip.s.n]);
                    canvas.present(wrong_source,frame.width,frame.height,view);
                    const auto wrong=canvas.compare(source,frame.width,view,scale,prior);
                    need(wrong.image>0 && wrong.margin==0,
                         "wrong picture control detects content without confusing it with margins");
                    ++n.old_frame_controls;
                }
                if(step==1) {
                    canvas.present(source,frame.width,frame.height,view);
                    const auto wrong=canvas.compare(source,frame.width,view,scale,prior);
                    need(!wrong.image && wrong.margin>0 && wrong.old==wrong.margin,
                         "missing-clear control detects the old larger footprint");
                    ++n.old_area_controls;
                }
                canvas.clear(prior);
                canvas.present(source,frame.width,frame.height,view);
                const auto got=canvas.compare(source,frame.width,view,scale,prior,&n);
                need(!got.image && !got.margin,"geometry reopen leaves wrong pixels or old margins");
                // Memory-only pointer observations, not system input.
                for(const auto point:std::array{
                        std::pair{0u,0u},std::pair{frame.width/2,frame.height/2},
                        std::pair{frame.width-1,frame.height-1}}) {
                    ipa::PointerContact contact;
                    const int px=view.left+int(point.first)*scale;
                    const int py=view.top+int(point.second)*scale;
                    need(contact.apply(ipa::MouseContact::Down,view,px,py)==IPAPointerDown &&
                         std::abs(contact.x*frame.width-point.first)<1e-9 &&
                         std::abs(contact.y*frame.height-point.second)<1e-9 &&
                         contact.apply(ipa::MouseContact::Up,view,px,py)==IPAPointerUp,
                         "same decoded geometry matches memory input coordinates");
                    ++contacts;
                }
                prior=view;
                ++n.presents;
            }
            std::vector<Frame> pending;
            for(unsigned i=0;i<4;++i)
                input(*decoder,clip.units[i],first+6'000'000+i,pending,"geometry-stop-pending");
            need(pending.size()==4,"geometry reopen stops in the middle of a group");
            n.pending_at_stop+=unsigned(pending.size());
            decoder.reset();
            if(before || active)
                need(GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS)==active,
                     "closing a decoder changes the shared memory-canvas GDI baseline");
            ++n.sessions;
        }
    }
    const auto after=GetGuiResources(GetCurrentProcess(),GR_GDIOBJECTS);
    if(before || active) need(after==before,"shared canvas did not release its GDI objects");
    need(n.sessions==6 && n.frames==72 && n.presents==24 && contacts==72 &&
         n.ready==1 && n.destroyed==1 && n.release_errors==0 &&
         n.old_area_controls==6 && n.old_frame_controls==6 && n.pending_at_stop>=6 &&
         geometry_changes==5 && cropped_sessions==4 && wic.frames==6 &&
         n.visible==408320 && n.margins==1508320 && n.cleared==265848,
         "complete different-geometry reopening coverage");
    std::printf("owned-h264-geometry-reopen: sessions=%u frames=%u resizes=%u geometry_changes=%u cropped_sessions=%u image_pixels=%zu margin_pixels=%zu cleared_old=%zu matching_contacts=%u pending_at_stop=%u old_area_controls=%u wrong_picture_controls=%u gdi_open=%u gdi_close=%u release_errors=%u gdi_measured=%u window=0 gpu=0 os_input=0\n",
                n.sessions,n.frames,n.presents,geometry_changes,cropped_sessions,n.visible,n.margins,
                n.cleared,contacts,n.pending_at_stop,n.old_area_controls,n.old_frame_controls,
                n.ready,n.destroyed,n.release_errors,unsigned(before || active));
}
