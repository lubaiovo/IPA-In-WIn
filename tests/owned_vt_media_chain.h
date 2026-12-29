#pragma once
// Included by the isolated session probe after its process-owned host stand-ins.
namespace owned_vt_sessions {
namespace media_chain {
constexpr Id third_id{0x43,3,0,0,5};
constexpr Key a_time=12000000,b_time=69000000,c_time=380000000;

struct Settings {
    unsigned w,h,matrix;
    bool legacy_colr;
};
Bytes describe(const Clip& clip,Settings s) {
    Bytes image(86,0);
    const auto field16=[&](unsigned at,unsigned v){
        image[at]=uint8_t(v>>8); image[at+1]=uint8_t(v);
    };
    const auto field32=[&](unsigned at,uint32_t v){
        for(unsigned n=0;n<4;++n) image[at+n]=uint8_t(v>>(24-8*n));
    };
    field32(4,avc1);
    field16(14,1); // one local sample description
    field16(32,s.w); field16(34,s.h);
    field32(36,72u<<16); field32(40,72u<<16);
    field16(48,1); field16(82,24); field16(84,65535);
    const auto atom=[&](uint32_t type,const Bytes& body) {
        ipa::put32(image,uint32_t(body.size()+8)); ipa::put32(image,type);
        image.insert(image.end(),body.begin(),body.end());
    };
    atom(ipa::fourcc("avcC"),clip.cfg);
    Bytes color;
    ipa::put32(color,s.legacy_colr?ipa::fourcc("nclc"):ipa::fourcc("nclx"));
    const auto primaries=uint8_t(s.matrix);
    color.insert(color.end(),{0,primaries,0,1,0,uint8_t(s.matrix)});
    if(!s.legacy_colr) color.push_back(0); // normal limited-range fixture
    atom(ipa::fourcc("colr"),color);
    field32(0,uint32_t(image.size()));
    return image;
}
void start(Bench& b,Session& s,const Clip& clip,Settings config) {
    Message m;
    m.uuid=s.id; m.type=ipa::kStart; m.flags=ipa::kWantsReply; m.reply=501;
    m.add(ipa::key(",fds"),"=fds",describe(clip,config));
    s.decoder->push({Decoder::Kind::Start,std::move(m)});
    auto attrs=b.take();
    ipa::CfValue root;
    need(attrs.type==ipa::kBufferAttributes && attrs.uuid==s.id &&
         attrs.get_plist(ipa::key(",pba"),root),"worker negotiated ordinary video buffers");
    const auto* w=root.find("Width");
    const auto* h=root.find("Height");
    const auto* formats=root.find("PixelFormatType");
    using Type=ipa::CfValue::Type;
    need(w && w->type==Type::Integer && w->integer==config.w && h && h->type==Type::Integer && h->integer==config.h &&
         formats && formats->type==Type::Array && formats->items.size()==2 &&
         formats->items[0].type==Type::Integer && formats->items[0].integer==ipa::fourcc("420v") &&
         formats->items[1].type==Type::Integer && formats->items[1].integer==ipa::fourcc("BGRA"),
         "normal advertised coded extent and limited-range/pixel formats");
    const auto ack=b.take();
    successful_reply(ack,s.id,ipa::kStart);
    need(ack.reply==501,"start acknowledgment belongs to this session");
}

std::vector<Frame> expected_video(const Clip& clip,Settings config) {
    verify_inbox_decoder();
    std::string why;
    auto d=ipa::HostVideoDecoder::create(avc1,clip.cfg,config.w,config.h,why);
    need(bool(d),"reference underlying decoder instance: "+why);
    std::vector<Frame> f;
    for(const auto& u:clip.units) input(*d,u,1500000+Key(u.ordinal)*frame_ticks,f,"separate reference decode");
    const auto ok=d->drain(f,why);
    need(ok && f.size()==clip.s.n,"software reference frames: "+why);
    std::sort(f.begin(),f.end(),[](const Frame& a,const Frame& b){return a.key<b.key;}); // to presentation order
    for(unsigned n=0;n<f.size();++n) {
        need(f[n].key==1500000+Key(n)*frame_ticks,"reference temporal order");
        (void)verify(clip.s,n,f[n]); // match original generator's pattern, not a device capture
    }
    return f;
}
struct Totals {
    unsigned starts=0,queued=0,acked=0,emitted=0,cancelled=0,late=0,shared=0;
    unsigned nv12=0,bgra=0,black=0,guards=0,matrix_points=0,previous_bytes_changed=0;
};

void present(Bench& b,Session& s,const Frame& original,Key ticket,const Bytes& previous,
             bool use709,Totals& totals) {
    const auto done=b.take();
    std::array<uint8_t,16> pixel_token{};
    int32_t error=-1;
    need(done.type==ipa::kEmitFrame && done.uuid==s.id && frame_id(done)==ticket &&
         done.get_uuid(ipa::key(",uui"),pixel_token) && pixel_token==s.id &&
         done.get_s32(ipa::key(",err"),error) && !error,"completed pixels and time belong to the same live session");
    std::lock_guard lock(b.domain);
    const auto& sink=*b.surfaces.at(s.id[0]);
    const auto& pixels=sink.bytes;
    need(previous.size()==pixels.size(),"same owned output memory recycled");
    std::vector<bool> active(pixels.size());
    const auto check=[&](unsigned offset,uint8_t expected,unsigned allowance,bool alpha=false) {
        need(offset<pixels.size() && !active[offset],"unique visible output byte");
        active[offset]=true;
        if (pixels[offset]!=previous[offset]) ++totals.previous_bytes_changed;
        need(std::abs(int(pixels[offset])-int(expected))<=int(allowance),
             alpha?"opaque BGRA alpha":"host delivered the correct byte to its fixed video format and position");
    };
    if (!sink.packed) {
        for(unsigned y=0;y<sink.height;++y) for(unsigned x=0;x<sink.width;++x) {
            const bool live=x<original.width && y<original.height;
            check(y*sink.stride+x,live?original.luma[y*original.stride+x]:16,0);
            totals.black+=!live;
            ++totals.nv12;
        }
        for(unsigned y=0;y<sink.height/2;++y) for(unsigned x=0;x<sink.width;++x) {
            const bool live=x<original.width && y<original.height/2;
            check(sink.uv_offset+y*sink.uv_pitch+x,live?original.chroma[y*original.stride+x]:128,0);
            totals.black+=!live;
            ++totals.nv12;
        }
    } else {
        need(original.width==sink.width && original.height==sink.height,"BGRA negotiated for its full visible frame");
        for(unsigned y=0;y<sink.height;++y) for(unsigned x=0;x<sink.width;++x) {
            const auto yv=original.luma[y*original.stride+x];
            const auto at=(y/2)*original.stride+2*(x/2);
            const owned_nv12_bgra::Chroma uv{original.chroma[at],original.chroma[at+1]};
            const auto want=owned_nv12_bgra::reference(yv,uv,false,use709);
            const auto wrong=owned_nv12_bgra::reference(yv,uv,false,!use709);
            bool strong_difference=false;
            for(unsigned k=0;k<4;++k) {
                check(y*sink.stride+4*x+k,want[k],k==3?0:1,k==3);
                strong_difference|=std::abs(int(want[k])-int(wrong[k]))>1;
                ++totals.bgra;
            }
            totals.matrix_points+=strong_difference;
        }
    }
    for(unsigned at=0;at<pixels.size();++at) if(!active[at]) {
        need(pixels[at]==previous[at],"host writes preserve destination row padding, middle gap and suffix");
        ++totals.guards;
    }
    ++totals.emitted;
}
Bytes snapshot(Bench& b,const Session& s) {
    std::lock_guard lock(b.domain);
    return b.surfaces.at(s.id[0])->bytes;
}
Message request(const Message& m,Id id,Key time) {
    need(m.uuid==id && m.type==ipa::kRequestBuffer && frame_id(m)==time,"pixel request is tied to the expected authored time");
    return m;
}
void recv_ack(const Message& m,Id id,unsigned seq,Totals& t) {
    successful_reply(m,id,ipa::kDecode);
    need(m.reply==seq,"queued decode acknowledgments kept their order");
    ++t.acked;
}

void aperture_session(Bench& b,const Clip& clip,const std::vector<Frame>& ref,Totals& t) {
    constexpr Settings config{96,64,6,false};
    auto& s=b.add(clip,a_id,false,true,std::make_shared<OwnedSurface>(Shape{96,64,0,0,0}));
    start(b,s,clip,config);
    ++t.starts;
    unsigned submitted=0,acked=0,displayed=0;
    for(const auto& u:clip.units) {
        b.send(s,u,a_time+u.ordinal*frame_ticks,600+submitted++);
        ++t.queued;
    }
    while(acked<submitted || displayed<submitted) {
        const auto m=b.take();
        if (m.type==ipa::kDecode) recv_ack(m,s.id,600+acked++,t);
        else {
            const auto before=snapshot(b,s);
            const auto ordinal=clip.units[displayed++].ordinal; // in coding order
            const auto time=a_time+ordinal*frame_ticks;
            b.complete(request(m,s.id,time));
            present(b,s,ref[ordinal],time,before,false,t);
        }
    }
    need(acked==submitted && displayed==submitted && b.current().empty(),"coded aperture delivered every frame before the finish");
    b.finish(s);
    successful_reply(b.take(),s.id,ipa::kFinish);
    b.dispose(s);
    need(b.finished(s,1000ms),"normally finished decoder released");
    std::printf("owned-vt-media-phase: aperture-nv12 queued=%u before_finish=%u first=%lld\n",
                submitted,displayed,static_cast<long long>(a_time));
}
Message one(Bench& b,Session& s,const Clip& clip,unsigned index,Key timeline,Totals& t) {
    const auto& u=clip.units.at(index);
    need(u.ordinal==index,"reopen fixtures are in low-latency coding order");
    const auto time=timeline+index*frame_ticks;
    b.send(s,u,time,700+index); ++t.queued;
    recv_ack(b.take(),s.id,700+index,t);
    return request(b.take(),s.id,time);
}
void packed_sessions(Bench& b,const Clip& before,const Clip& after,const std::vector<Frame>& ref_a,
                     const std::vector<Frame>& ref_b,Totals& t) {
    auto pool=std::make_shared<OwnedSurface>(before.s,true);
    auto& old=b.add(before,b_id,false,true,pool);
    start(b,old,before,{before.s.w,before.s.h,1,true}); // QuickTime nclc BT.709 at an SDR small size
    ++t.starts;
    unsigned reported=0;
    for(;reported<3;++reported) {
        const auto ask=one(b,old,before,reported,b_time,t);
        const auto previous=snapshot(b,old);
        b.complete(ask);
        present(b,old,ref_a[reported],b_time+reported*frame_ticks,previous,true,t);
    }
    const auto pending=one(b,old,before,reported,b_time,t);
    b.dispose(old);
    ++t.cancelled;

    auto& fresh=b.add(after,third_id,false,true,pool);
    start(b,fresh,after,{after.s.w,after.s.h,6,false}); // ISO nclx BT.601 in the same packed pool
    ++t.starts;
    {
        std::lock_guard lock(b.domain);
        need(b.surfaces.at(old.id[0]).get()==b.surfaces.at(fresh.id[0]).get(),"reuse the same packed surface across sessions");
        ++t.shared;
    }
    for(unsigned i=0;i<after.units.size();++i) {
        const auto ask=one(b,fresh,after,i,c_time,t);
        const auto previous=snapshot(b,fresh);
        if(i==reported) {
            need(pending.reply==ask.reply && pending.uuid!=ask.uuid,"fresh thread has a separate session and repeated local numbering");
            b.complete(pending); // only the legitimate old, already issued request
            {
                std::unique_lock lock(b.domain);
                need(!b.notices.wait_for(lock,30ms,[&]{return b.pending() || b.host_faults;}),
                     "the delayed old reply cannot complete a new frame");
            }
            need(snapshot(b,fresh)==previous,"delayed old completion never writes to the recycled pool");
            ++t.late;
        }
        b.complete(ask);
        present(b,fresh,ref_b[i],c_time+i*frame_ticks,previous,false,t);
    }
    b.finish(fresh);
    successful_reply(b.take(),fresh.id,ipa::kFinish);
    b.dispose(fresh);
    need(b.finished(old,1000ms) && b.finished(fresh,1000ms) && b.current().empty(),
         "both ordinary session workers retired without unmatched output");
    std::printf("owned-vt-media-phase: quicktime-bgra queued=4 delivered=3 cancelled=1 first=%lld\n",static_cast<long long>(b_time));
    std::printf("owned-vt-media-phase: iso-bgra queued=%zu delivered=%zu late_isolated=1 first=%lld\n",after.units.size(),
                after.units.size(),static_cast<long long>(c_time));
}
void run_chain() {
    const Mf local;
    const auto first=encode({94,58,12,1,2});
    const auto second=encode({80,48,6,2,0});
    const auto third=encode({80,48,6,5,0});
    const auto expected_first=expected_video(first,{96,64,6,false});
    const auto expected_second=expected_video(second,{80,48,1,true});
    const auto expected_third=expected_video(third,{80,48,6,false});
    Bench b;
    Totals t;
    aperture_session(b,first,expected_first,t);
    packed_sessions(b,second,third,expected_second,expected_third,t);
    need(t.starts==3 && t.queued==22 && t.acked==22 && t.emitted==21 &&
         t.cancelled==1 && t.late==1 && t.shared==1 && t.nv12==12*96*64*3/2 &&
         t.black==12*1038 && t.bgra==9*80*48*4 && t.matrix_points>100 &&
         t.previous_bytes_changed>1000,"all integrated checks and deterministic controls exercised");
    std::printf("owned-vt-media-chain: sessions=%u queued=%u acked=%u emitted=%u cancelled=%u late_isolated=%u "
                "shared_pool=%u nv12_bytes=%u bgra_channels=%u black=%u untouched=%u matrix_points=%u changed=%u device=0\n",
                t.starts,t.queued,t.acked,t.emitted,t.cancelled,t.late,t.shared,t.nv12,t.bgra,t.black,t.guards,
                t.matrix_points,t.previous_bytes_changed);
}
} // namespace media_chain
} // namespace owned_vt_sessions
