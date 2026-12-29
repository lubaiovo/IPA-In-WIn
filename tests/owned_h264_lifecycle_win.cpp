// Self-generated pictures only. Normal HostVideoDecoder and the inbox
// Media Foundation software H.264 transforms; no file/source reader or D3D.
#include "media_decoder.h"
#include "owned_nv12_bgra.h"
#include "owned_nv12_planes.h"
#if defined(IPA_OWNED_H264_WIC)
#include "owned_h264_wic.h"
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Bytes=std::vector<std::uint8_t>;
using Frame=ipa::HostVideoDecoder::Frame;
using Key=std::int64_t;
constexpr auto avc1=std::uint32_t(0x61766331);
constexpr Key frame_ticks=333333,encode_base=2000000;
constexpr GUID inbox_encoder{0x6ca50344,0x051a,0x4ded,{0x97,0x79,0xa4,0x33,0x05,0x16,0x5e,0x35}};

void need(bool ok,std::string why) {
    if (!ok) throw std::runtime_error(std::move(why));
}
void check(HRESULT hr,const char* step) {
    if (FAILED(hr)) {
        char text[112]{};
        std::snprintf(text,sizeof text,"%s HRESULT=0x%08lx",step,static_cast<unsigned long>(hr));
        throw std::runtime_error(text);
    }
}
struct Mf {
    Mf() {
        check(CoInitializeEx(nullptr,COINIT_MULTITHREADED),"COM");
        if (const auto hr=MFStartup(MF_VERSION,MFSTARTUP_NOSOCKET); FAILED(hr)) {
            CoUninitialize();
            check(hr,"MFStartup");
        }
    }
    ~Mf() {MFShutdown(); CoUninitialize();}
};
struct Offer {
    IMFActivate** items=nullptr;
    UINT32 count=0;
    ~Offer() {
        for(UINT32 n=0;n<count;++n) items[n]->Release();
        CoTaskMemFree(items);
    }
};
void verify_inbox_decoder() {
    // Exactly the production selection order, but do not instantiate any
    // other registered transform if the inbox software decoder is not first.
    const MFT_REGISTER_TYPE_INFO type{MFMediaType_Video,MFVideoFormat_H264};
    Offer a;
    check(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER,MFT_ENUM_FLAG_SYNCMFT|MFT_ENUM_FLAG_LOCALMFT|MFT_ENUM_FLAG_SORTANDFILTER,
                   &type,nullptr,&a.items,&a.count),"software decoder registration");
    need(a.count!=0,"no inbox H.264 decoder");
    GUID clsid{};
    check(a.items[0]->GetGUID(MFT_TRANSFORM_CLSID_Attribute,&clsid),"decoder CLSID");
    need(clsid==__uuidof(CMSH264DecoderMFT),"selected software decoder is not the Microsoft inbox decoder");
}

struct Shape {unsigned w,h,n,id,b_frames;};
unsigned value(Shape s,unsigned f,unsigned q) {
    return 36+44*((f+q*3+s.id)%4)+14*((f/4+q+s.id)%3);
}
unsigned cb(Shape s,unsigned f) {return 74+8*((2*f+s.id)%8);}
unsigned cr(Shape s,unsigned f) {return 105+9*((f+s.id*2)%9);}
Bytes pattern(Shape s,unsigned f) {
    Bytes out(std::size_t(s.w)*s.h*3/2);
    for(unsigned y=0;y<s.h;++y) for(unsigned x=0;x<s.w;++x)
        out[y*s.w+x]=std::uint8_t(value(s,f,(x>=s.w/2?1u:0u)+(y>=s.h/2?2u:0u)));
    for(std::size_t n=std::size_t(s.w)*s.h;n<out.size();n+=2) {
        out[n]=std::uint8_t(cb(s,f));
        out[n+1]=std::uint8_t(cr(s,f));
    }
    return out;
}

struct Unit {unsigned ordinal; Bytes data;};
struct Clip {Shape s; Bytes cfg; std::vector<Unit> units; unsigned reordered=0;};
std::vector<Bytes> annex_units(const Bytes& body) {
    std::vector<Bytes> out;
    auto find=[&](std::size_t begin) {
        for(std::size_t n=begin;n+2<body.size();++n) if(!body[n]&&!body[n+1]) {
            if (n+3<body.size()&&!body[n+2]&&body[n+3]==1) return std::pair{n,n+4};
            if (body[n+2]==1) return std::pair{n,n+3};
        }
        return std::pair{body.size(),body.size()};
    };
    auto start=find(0);
    need(start.second<body.size(),"inbox encoder produced Annex B");
    while (start.second<body.size()) {
        const auto next=find(start.second);
        auto end=next.first;
        while(end>start.second && !body[end-1]) --end;
        need(end>start.second,"ordinary encoder NAL payload");
        out.emplace_back(body.begin()+start.second,body.begin()+end);
        start=next;
    }
    return out;
}
void big16(Bytes& dst,std::size_t count) {
    need(count>0 && count<=65535,"ordinary configuration record length");
    dst.push_back(std::uint8_t(count>>8)); dst.push_back(std::uint8_t(count));
}
void add_unit(Bytes& dst,const Bytes& body) {
    const auto n=body.size();
    for(int shift : {24,16,8,0}) dst.push_back(std::uint8_t(n>>shift));
    dst.insert(dst.end(),body.begin(),body.end());
}
ComPtr<IMFMediaType> type(Shape s,const GUID& subtype) {
    ComPtr<IMFMediaType> out;
    check(MFCreateMediaType(&out),"create video media type");
    check(out->SetGUID(MF_MT_MAJOR_TYPE,MFMediaType_Video),"major type");
    check(out->SetGUID(MF_MT_SUBTYPE,subtype),"subtype");
    check(MFSetAttributeSize(out.Get(),MF_MT_FRAME_SIZE,s.w,s.h),"frame size");
    check(MFSetAttributeRatio(out.Get(),MF_MT_FRAME_RATE,30,1),"frame rate");
    check(MFSetAttributeRatio(out.Get(),MF_MT_PIXEL_ASPECT_RATIO,1,1),"pixel aspect");
    check(out->SetUINT32(MF_MT_INTERLACE_MODE,MFVideoInterlace_Progressive),"progressive type");
    return out;
}
ComPtr<IMFSample> sample_with_buffer(DWORD bytes) {
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
    check(MFCreateSample(&sample),"create sample");
    check(MFCreateMemoryBuffer(bytes,&buffer),"create system-memory video buffer");
    check(sample->AddBuffer(buffer.Get()),"attach sample buffer");
    return sample;
}
Bytes contents(IMFSample& s) {
    ComPtr<IMFMediaBuffer> buffer;
    check(s.ConvertToContiguousBuffer(&buffer),"get encoded contiguous buffer");
    BYTE* bytes=nullptr;
    DWORD len=0;
    check(buffer->Lock(&bytes,nullptr,&len),"read encoded packet");
    Bytes result(bytes,bytes+len);
    check(buffer->Unlock(),"unlock encoded packet");
    return result;
}

Clip encode(Shape s) {
    ComPtr<IMFTransform> encoder;
    check(CoCreateInstance(inbox_encoder,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&encoder)),"create inbox software H264 encoder");
    need(GetModuleHandleW(L"mfh264enc.dll")!=nullptr,"inbox encoder module not loaded");
    ComPtr<ICodecAPI> codec;
    check(encoder.As(&codec),"encoder properties");
    VARIANT count{};
    count.vt=VT_UI4;
    count.ulVal=s.b_frames;
    check(codec->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount,&count),"encoder B-frame mode");
    auto compressed=type(s,MFVideoFormat_H264);
    check(compressed->SetUINT32(MF_MT_MPEG2_PROFILE,s.b_frames?eAVEncH264VProfile_Main:eAVEncH264VProfile_Base),"encoder profile");
    check(compressed->SetUINT32(MF_MT_AVG_BITRATE,600000),"encoder bitrate");
    check(encoder->SetOutputType(0,compressed.Get(),0),"encoder output");
    auto raw=type(s,MFVideoFormat_NV12);
    check(raw->SetUINT32(MF_MT_DEFAULT_STRIDE,s.w),"NV12 input stride");
    check(encoder->SetInputType(0,raw.Get(),0),"encoder input");
    check(encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING,0),"encoder begin");
    check(encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0),"encoder start");
    MFT_OUTPUT_STREAM_INFO info{};
    check(encoder->GetOutputStreamInfo(0,&info),"encoder output info");

    Clip out{s,{},{},0};
    struct Encoded { Key pts; Bytes payload; };
    std::vector<Encoded> encoded;
    Bytes sps,pps;
    const auto ingest=[&](std::vector<Bytes> nals,Bytes* payload) {
        bool picture=false;
        for(const auto& n:nals) {
            switch(n.front()&31) {
            case 7: sps=n; break;
            case 8: pps=n; break;
            default:
                if ((n.front()&31)==1 || (n.front()&31)==5) picture=true;
                if (payload) add_unit(*payload,n);
                break;
            }
        }
        return picture;
    };
    ComPtr<IMFMediaType> negotiated;
    check(encoder->GetOutputCurrentType(0,&negotiated),"encoder current output");
    UINT32 header_len=0;
    if (SUCCEEDED(negotiated->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER,&header_len)) && header_len) {
        Bytes header(header_len);
        check(negotiated->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER,header.data(),header_len,nullptr),"encoder SPS/PPS");
        (void)ingest(annex_units(header),nullptr);
    }
    const auto collect=[&] {
        while (true) {
            MFT_OUTPUT_DATA_BUFFER output{};
            ComPtr<IMFSample> sample;
            if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                sample=sample_with_buffer((std::max)(65536ul,info.cbSize));
                output.pSample=sample.Get();
            }
            DWORD status=0;
            const auto hr=encoder->ProcessOutput(0,1,&output,&status);
            if(output.pEvents) output.pEvents->Release();
            if (output.pSample && output.pSample!=sample.Get()) sample.Attach(output.pSample);
            if (hr==MF_E_TRANSFORM_NEED_MORE_INPUT) return;
            check(hr,"encoder output sample");
            need(bool(sample),"nonempty software encoder sample");
            LONGLONG pts=0;
            check(sample->GetSampleTime(&pts),"encoded presentation time");
            Bytes payload;
            need(ingest(annex_units(contents(*sample.Get())),&payload),"ordinary access unit contains its picture");
            encoded.push_back({pts,std::move(payload)});
        }
    };
    for(unsigned n=0;n<s.n;++n) {
        const auto nv=pattern(s,n);
        auto sample=sample_with_buffer(DWORD(nv.size()));
        ComPtr<IMFMediaBuffer> buffer;
        check(sample->GetBufferByIndex(0,&buffer),"get input video bytes");
        BYTE* bytes=nullptr;
        check(buffer->Lock(&bytes,nullptr,nullptr),"lock input bytes");
        std::memcpy(bytes,nv.data(),nv.size());
        check(buffer->Unlock(),"unlock input bytes");
        check(buffer->SetCurrentLength(DWORD(nv.size())),"write input image length");
        check(sample->SetSampleTime(encode_base+n*frame_ticks),"encoder input time");
        check(sample->SetSampleDuration(frame_ticks),"encoder input duration");
        const auto hr=encoder->ProcessInput(0,sample.Get(),0);
        if (hr==MF_E_NOTACCEPTING) {
            collect();
            check(encoder->ProcessInput(0,sample.Get(),0),"encoder input after output");
        } else check(hr,"encoder input");
        collect();
    }
    check(encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM,0),"encoder end");
    check(encoder->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN,0),"encoder drain");
    collect();
    need(encoded.size()==s.n,"one encoded timestamp per generated image");
    const auto anchor=std::min_element(encoded.begin(),encoded.end(),[](auto& x,auto& y){return x.pts<y.pts;})->pts;
    need(anchor>=encode_base && anchor-encode_base<=frame_ticks*(1+s.b_frames),"ordinary encoder reorder lead");
    for (auto& e:encoded) {
        const auto index=(e.pts-anchor+frame_ticks/2)/frame_ticks;
        need(index>=0 && index<s.n && std::abs(e.pts-(anchor+index*frame_ticks))<=8,
             "encoder presentation progression matches the source picture grid");
        const auto n=unsigned(index);
        if (!out.units.empty() && n<out.units.back().ordinal) ++out.reordered;
        out.units.push_back({n,std::move(e.payload)});
    }
    need(sps.size()>=4 && !pps.empty(),"ordinary encoder SPS and PPS present");
    need(out.units.size()==s.n && out.units.front().ordinal==0,"all independently authored images became access units");
    need(bool(out.reordered)==bool(s.b_frames),"actual B-frame coding order is distinct from presentation order");
    std::vector<unsigned> seen(s.n);
    for(const auto& u:out.units) ++seen[u.ordinal];
    need(std::all_of(seen.begin(),seen.end(),[](auto n){return n==1;}),"encoded pictures are unique");
    out.cfg={1,sps[1],sps[2],sps[3],255,225};
    big16(out.cfg,sps.size());
    out.cfg.insert(out.cfg.end(),sps.begin(),sps.end());
    out.cfg.push_back(1);
    big16(out.cfg,pps.size());
    out.cfg.insert(out.cfg.end(),pps.begin(),pps.end());
    std::printf("owned-h264-encode: size=%ux%u frames=%u reordered=%u profile=%u\n",s.w,s.h,s.n,out.reordered,sps[1]);
    return out;
}

std::unique_ptr<ipa::HostVideoDecoder> open(const Clip& clip) {
    verify_inbox_decoder();
    std::string why;
    auto decoder=ipa::HostVideoDecoder::create(avc1,clip.cfg,clip.s.w,clip.s.h,why);
    need(bool(decoder),"normal HostVideoDecoder create: "+why);
    return decoder;
}
struct Totals {
    unsigned phases=0,frames=0,reordered=0,checks=0,before_flush=0;
#if defined(IPA_OWNED_H264_WIC)
    owned_h264_wic::Totals* wic=nullptr;
#endif
};
unsigned verify(Shape s,unsigned ordinal,const Frame& f) {
    need(f.width==s.w && f.height==s.h && f.stride>=s.w &&
         f.luma.size()==std::size_t(f.stride)*f.height && f.chroma.size()==std::size_t(f.stride)*(f.height/2),
         "decoded visible NV12 geometry and stride");
    const auto close=[](unsigned sum,unsigned samples,unsigned code){
        return std::abs(int(sum)-int(samples*code))<=int(samples*9);
    };
    for(unsigned q=0;q<4;++q) {
        const auto x=(q&1)?s.w*3/4:s.w/4,y=(q&2)?s.h*3/4:s.h/4;
        unsigned mid=0;
        for(unsigned dy=0;dy<5;++dy) for(unsigned dx=0;dx<5;++dx)
            mid+=f.luma[(y+dy)*f.stride+x+dx];
        need(close(mid,25,value(s,ordinal,q)),"decoded luma belongs to requested frame");
        const auto last_x=(q&1)?s.w-2:1,last_y=(q&2)?s.h-2:1;
        need(close(f.luma[last_y*f.stride+last_x],1,value(s,ordinal,q)),"visible corner belongs to correct row and clip");
    }
    for(unsigned y : {s.h/8,s.h/2-2}) {
        const auto x=s.w-6;
        const auto where=y*f.stride+x;
        need(close(f.chroma[where],1,cb(s,ordinal)) && close(f.chroma[where+1],1,cr(s,ordinal)),
             "decoded right-side NV12 chroma and channel order");
    }
    return 12;
}
void input(ipa::HostVideoDecoder& decoder,const Unit& u,Key key,std::vector<Frame>& out,const char* phase) {
    std::string why;
    const auto ok=decoder.decode(u.data.data(),u.data.size(),key,out,why);
    need(ok,std::string(phase)+": decode "+std::to_string(u.ordinal)+": "+why);
}
void epoch(ipa::HostVideoDecoder& decoder,const Clip& clip,const char* phase,Key base,bool real_time,Totals& totals) {
    std::map<Key,unsigned> keys;
    std::vector<Frame> out;
    for(unsigned i=0;i<clip.units.size();++i) {
        const auto& u=clip.units[i];
        const Key key=base+(real_time?Key(u.ordinal)*frame_ticks:i);
        keys.emplace(key,u.ordinal);
        input(decoder,u,key,out,phase);
        // As the decoder of an iPhone does it: the picture of an input comes with that input, in coding order.
        need(out.size()==i+1 && out.back().key==key,std::string(phase)+": input "+std::to_string(i)+
             " returns its own picture at once; pictures="+std::to_string(out.size()));
    }
    const auto before=out.size();
    std::string why;
    const auto drained=decoder.drain(out,why);
    need(drained,std::string(phase)+": drain: "+why);
    need(out.size()==clip.s.n,std::string(phase)+": all authored frames including the tail; before="+
         std::to_string(before)+" after="+std::to_string(out.size()));
    std::printf("owned-h264-keys: %s before=%zu after=%zu keys=",phase,before,out.size());
    for(const auto& f:out) std::printf("%lld,",static_cast<long long>(f.key));
    std::puts("");
    unsigned at=0,reordered=0;
    for(const auto& f:out) {
        const auto found=keys.find(f.key);
        need(found!=keys.end() && found->second==clip.units[at].ordinal,
             std::string(phase)+": output key mismatch at "+std::to_string(at)+" key="+std::to_string(f.key));
        reordered+=at && clip.units[at].ordinal<clip.units[at-1].ordinal;
        ++at;
        totals.checks+=verify(clip.s,found->second,f);
#if defined(IPA_OWNED_H264_WIC)
        if (totals.wic) owned_h264_wic::verify(f,*totals.wic);
#endif
        keys.erase(found);
    }
    need(keys.empty(),"each new epoch key consumed once");
    if (clip.s.b_frames) need(reordered>0,std::string(phase)+": coding order differs from presentation order");
    ++totals.phases;
    totals.frames+=unsigned(out.size());
    totals.reordered+=reordered;
    std::printf("owned-h264-phase: %s size=%ux%u stride=%u frames=%zu reordered=%u first=%lld last=%lld\n",phase,clip.s.w,clip.s.h,
        out.front().stride,out.size(),reordered,static_cast<long long>(out.front().key),static_cast<long long>(out.back().key));
}
void lifecycle(Totals& totals) {
    const auto a=encode({96,64,12,1,2});
    auto decoder=open(a);
    epoch(*decoder,a,"first-session-decode-tickets",0,false,totals);
    epoch(*decoder,a,"same-decoder-after-drain",4050000,true,totals);
    {
        std::vector<Frame> before;
        for(unsigned i=0;i<4;++i) input(*decoder,a.units[i],800+i,before,"pre-flush");
        need(before.size()==4,"every picture came out before the flush in the middle of a group");
        totals.before_flush+=unsigned(before.size());
        decoder->flush();
    }
    epoch(*decoder,a,"restart-after-flush",12300000,true,totals);
    decoder.reset();
    const auto b=encode({80,48,8,5,0});
    decoder=open(b);
    epoch(*decoder,b,"second-clip-new-decoder",135,false,totals);
    const auto empty_before=totals.frames;
    std::vector<Frame> empty;
    std::string why;
    const auto ok=decoder->drain(empty,why);
    need(ok && empty.empty() && empty_before==totals.frames,"duplicate drain returns no prior pictures: "+why);
}
// A live stream begins every picture with an access unit delimiter, and goes on with a new IDR without a drain. The
// parameter sets that the decoder adds belong after the delimiter: before it, the IDR came out with the time of its neighbour.
void delimiters(Totals& totals) {
    const auto clip=encode({96,64,12,3,2});
    auto decoder=open(clip);
    std::map<Key,unsigned> keys;
    std::vector<Frame> out;
    for(unsigned i=0;i<3*clip.units.size();++i) {
        auto unit=clip.units[i%clip.units.size()];
        const std::uint8_t delimiter[]={0,0,0,2,9,0xf0};
        unit.data.insert(unit.data.begin(),std::begin(delimiter),std::end(delimiter));
        keys.emplace(i,unit.ordinal);
        input(*decoder,unit,i,out,"access-unit-delimiters");
    }
    std::string why;
    need(decoder->drain(out,why),"access-unit-delimiters: drain: "+why);
    for(const auto& f:out) {
        const auto found=keys.find(f.key);
        need(found!=keys.end(),"access-unit-delimiters: a picture has its own key, not "+std::to_string(f.key));
        totals.checks+=verify(clip.s,found->second,f);
        keys.erase(found);
    }
    need(keys.empty(),"access-unit-delimiters: every picture of three sequences came out once");
    std::printf("owned-h264-delimiters: sequences=3 frames=%zu\n",out.size());
}
void geometry(Totals& totals) {
    const auto a=encode({94,58,8,2,0});
    auto decoder=open(a);
    epoch(*decoder,a,"even-non-macroblock-cropped",200,false,totals);
    decoder.reset();
    const auto b=encode({126,70,9,6,0});
    decoder=open(b);
    epoch(*decoder,b,"different-visible-geometry",900,false,totals);
}
#if defined(IPA_OWNED_H264_WIC)
#include "owned_h264_resize_session.h"
#include "owned_h264_geometry_reopen.h"
#endif
} // namespace

int main(int argc,char** argv) {
    try {
#if defined(IPA_OWNED_H264_WIC)
        if (argc==2 && std::string_view(argv[1])=="--verify-geometry-reopen") {
            verify_geometry_reopen();
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--verify-stop-reopen-resize") {
            verify_stop_reopen_resize();
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--verify-wic-roundtrip") {
            const Mf local_mf;
            owned_h264_wic::Totals wic{};
            Totals totals{};
            totals.wic=&wic;
            lifecycle(totals);
            geometry(totals);
            need(totals.phases==6 && totals.frames==61 && totals.reordered>0 &&
                 wic.frames==totals.frames && wic.row_controls==wic.frames &&
                 wic.channel_controls==wic.frames,"complete decode/WIC coverage");
            std::printf("owned-h264-wic: phases=%u frames=%zu reordered=%u bgr_bytes=%zu sentinels=%zu row_controls=%zu channel_controls=%zu max_reference_error=%u device=0\n",
                        totals.phases,wic.frames,totals.reordered,wic.bytes,wic.sentinels,
                        wic.row_controls,wic.channel_controls,wic.max_reference_error);
            std::printf("owned-h264-resize: frames=%zu image_pixels=%zu margin_pixels=%zu cleared_old=%zu matching_contacts=%zu window=0 gpu=0\n",
                        wic.frames,wic.resize_pixels,wic.resize_margins,wic.resize_cleared,wic.resize_contacts);
            return 0;
        }
#endif
        if (argc==2 && std::string_view(argv[1])=="--verify-nv12-bgra") {
            owned_nv12_bgra::run();
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--verify-nv12-planes") {
            owned_nv12_planes::run();
            return 0;
        }
        if (argc==2 && std::string_view(argv[1])=="--verify-nv12-aperture-reuse") {
            const Mf local_mf;
            const auto clip=encode({94,58,5,4,0});
            verify_inbox_decoder();
            std::string why;
            auto decoder=ipa::HostVideoDecoder::create(avc1,clip.cfg,96,64,why);
            need(bool(decoder),"normal padded coded dimensions: "+why);
            std::vector<Frame> out;
            for(const auto& unit:clip.units) input(*decoder,unit,unit.ordinal,out,"decoded aperture");
            const auto drained=decoder->drain(out,why);
            need(drained && out.size()==clip.s.n,"decoded aperture frame count: "+why);
            std::printf("owned-nv12-coded-aperture: media_type=96x64 decoded=%ux%u stride=%u frames=%zu\n",
                          out.back().width,out.back().height,out.back().stride,out.size());
            if (out.back().width==94 && out.back().height==58)
                owned_nv12_planes::check_coded_aperture(out.back());
            return 0;
        }
        if(argc!=1 && (argc!=2 || std::string_view(argv[1])!="--verify-visible-nv12")) return 2;
        const Mf local_mf;
        Totals totals{};
        if (argc==2) geometry(totals);
        else { lifecycle(totals); delimiters(totals); }
        std::printf("owned-h264: phases=%u frames=%u reordered=%u nv12_checks=%u before_flush=%u source=self-generated d3d=0\n",
                    totals.phases,totals.frames,totals.reordered,totals.checks,totals.before_flush);
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"owned-h264: %s\n",e.what());
        return 1;
    }
}
