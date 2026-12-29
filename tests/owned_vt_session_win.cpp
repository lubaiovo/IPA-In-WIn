// The production C++ decoder worker and session routing with a local
// in-memory stand-in for its receiver and pixel-buffer pool. No guest code,
// devices, native surfaces, or external inputs are used.
#define main unused_owned_h264_entry
#include "owned_h264_lifecycle_win.cpp"
#undef main
#define IPA_VT_LIFECYCLE_PROBE 1
#include "../native/src/vt_paravirt.cpp"
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>

namespace ipa {
// The normal guest buffer mapper is not needed by the in-memory receiver.
bool map_shared_region(GuestMemory&,uint64_t,const char*,SharedRegion&) {std::abort();}
bool unmap_shared_region(GuestMemory&,SharedRegion&) {std::abort();}

struct VideoLifecycleProbe {
    using Connection=VideoToolboxConnection;
    using Message=Connection::Message;
    using Decoder=Connection::Decoder;
    static void queue(Connection& c,uint8_t* buffer,uint64_t size) {
        c.queue_.host=buffer;
        c.queue_.size=size;
    }
    static std::shared_ptr<Decoder> install(const std::shared_ptr<Connection>& c,std::array<uint8_t,16> id) {
        auto d=std::make_shared<Decoder>();
        d->connection=c;
        d->uuid=id;
        d->codec=avc1;
        c->decoders_.emplace(id,d);
        return d;
    }
    static void dispose(Connection& c,const std::array<uint8_t,16>& id) {
        Message m;
        m.uuid=id;
        c.dispose_decoder(std::move(m));
    }
    static void buffer_reply(Connection& c,Message m) {c.route_buffer_reply(std::move(m));}
};
} // namespace ipa

namespace owned_vt_sessions {
using namespace std::chrono_literals;
using Port=ipa::VideoLifecycleProbe;
using Message=Port::Message;
using Decoder=Port::Decoder;
using Id=std::array<uint8_t,16>;
constexpr Id a_id{0x41,1,0,0,3}, b_id{0x42,2,0,0,4};

struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    bool current=false,opened=false;
    void hold() {
        std::unique_lock l(mutex);
        current=true;
        changed.notify_all();
        changed.wait(l,[&]{return opened;});
    }
    void ready() {
        std::unique_lock l(mutex);
        need(changed.wait_for(l,3s,[&]{return current;}),"owned completion reached its barrier");
    }
    void release() {
        std::lock_guard l(mutex);
        opened=true;
        changed.notify_all();
    }
};

struct PauseAfterDecode final : ipa::HostVideoDecoder {
    std::unique_ptr<ipa::HostVideoDecoder> decoder;
    Gate& gate;
    bool paused=false;
    PauseAfterDecode(std::unique_ptr<ipa::HostVideoDecoder> p,Gate& timing):decoder(std::move(p)),gate(timing) {}
    bool decode(const uint8_t* bytes,size_t count,int64_t key,std::vector<Frame>& out,std::string& why) override {
        const auto ok=decoder->decode(bytes,count,key,out,why);
        if(ok && !paused && !out.empty()) {
            paused=true;
            gate.hold();
        }
        return ok;
    }
    bool drain(std::vector<Frame>& out,std::string& why) override {return decoder->drain(out,why);}
    bool deep() const override {return decoder->deep();}
    void flush() override {decoder->flush();}
};

struct OwnedSurface {
    Bytes bytes;
    std::shared_ptr<ipa::SurfaceObject> object;
    unsigned width,height,stride,uv_pitch,uv_offset;
    bool packed;
    explicit OwnedSurface(const Shape shape,bool packed_bgra=false):width(shape.w),height(shape.h),
        stride(packed_bgra?shape.w*4+48:shape.w+16),uv_pitch(shape.w+32),
        uv_offset(stride*shape.h+64),packed(packed_bgra) {
        bytes.assign(packed?stride*shape.h+64:uv_offset+uv_pitch*(shape.h/2)+64,0xa9);
        object=std::make_shared<ipa::SurfaceObject>();
        object->storage=std::make_shared<ipa::SurfaceStorage>();
        object->storage->pixels=bytes.data();
        object->storage->pixel_size=bytes.size();
        auto put=[&](unsigned n,uint32_t v){std::memcpy(object->description.data()+n,&v,4);};
        if (packed) {
            put(0x30,ipa::fourcc("BGRA")); put(0x38,1);
            put(0x20,shape.w); put(0x24,shape.h); put(0x28,stride); put(0x2c,0);
        } else {
            put(0x30,ipa::fourcc("420v")); put(0x38,2);
            put(0x68,shape.w); put(0x6c,shape.h); put(0x74,0); put(0x78,stride);
            put(0xe8,shape.w/2); put(0xec,shape.h/2); put(0xf4,uv_offset); put(0xf8,uv_pitch);
        }
    }
    void verify_picture(Shape shape,unsigned ordinal) const {
        for(unsigned q=0;q<4;++q) {
            const auto y=(q&2)?shape.h*3/4:shape.h/4,x=(q&1)?shape.w*3/4:shape.w/4;
            const auto pixel=bytes[y*stride+x];
            need(std::abs(int(pixel)-int(value(shape,ordinal,q)))<=9,"completion points to its own authored picture");
        }
        const auto pos=uv_offset+(shape.h/4)*uv_pitch+shape.w/2;
        need(std::abs(int(bytes[pos])-int(cb(shape,ordinal)))<=9 &&
             std::abs(int(bytes[pos+1])-int(cr(shape,ordinal)))<=9,"completion points to its own authored UV plane");
        for(unsigned y=0;y<shape.h;++y)
            need(bytes[y*stride+shape.w]==0xa9,"test surface Y padding untouched");
    }
};

struct Session {
    Id id{};
    std::shared_ptr<Decoder> decoder;
    std::shared_ptr<Gate> gate;
    std::thread thread;
    std::atomic<bool> done{false};
    std::atomic<bool> initialized{false};
};

struct Bench {
    ipa::IpcMutex domain;
    std::condition_variable_any notices;
    std::condition_variable done_change;
    std::mutex done_mutex;
    std::vector<uint32_t> storage;
    std::map<uint32_t,std::shared_ptr<OwnedSurface>> surfaces;
    std::shared_ptr<Port::Connection> c;
    std::vector<std::unique_ptr<Session>> sessions;
    unsigned host_faults=0;
    std::string fault_text;

    Bench():storage(16384,0) {
        Port::Connection::Host host;
        host.domain_mutex=&domain;
        host.notify=[&]{notices.notify_all();};
        host.surface=[&](uint32_t sid) {
            auto it=surfaces.find(sid);
            return it==surfaces.end()?std::shared_ptr<ipa::SurfaceObject>{}:it->second->object;
        };
        host.stop=[&](const std::string& why){++host_faults; fault_text=why; notices.notify_all();};
        c=std::make_shared<Port::Connection>(host);
        storage[0]=uint32_t(storage.size()*4-12);
        Port::queue(*c,reinterpret_cast<uint8_t*>(storage.data()),storage.size()*4);
    }
    ~Bench() {
        for(auto& s:sessions) if(s->gate) s->gate->release();
        {
            std::lock_guard l(domain);
            c->close();
            for(auto& s:sessions) s->decoder->stop(); // also guarantee baseline teardown
        }
        for(auto& s:sessions) if(s->thread.joinable()) s->thread.join();
    }
    void signal_state() {
        std::lock_guard lock(done_mutex);
        done_change.notify_all();
    }
    Session& add(const Clip& clip,Id id,bool pause=false,bool start_by_command=false,std::shared_ptr<OwnedSurface> pool={}) {
        auto state=std::make_unique<Session>();
        auto& s=*state;
        s.id=id;
        if(pause) s.gate=std::make_shared<Gate>();
        {
            std::lock_guard lock(domain);
            s.decoder=Port::install(c,id);
            surfaces.emplace(id[0],pool?std::move(pool):std::make_shared<OwnedSurface>(clip.s));
        }
        sessions.push_back(std::move(state));
        s.thread=std::thread([this,&s,&clip,start_by_command]{
            try {
                const Mf local;
                if (start_by_command) verify_inbox_decoder();
                else {
                    auto actual=open(clip);
                    s.decoder->host=s.gate?std::make_unique<PauseAfterDecode>(std::move(actual),*s.gate):std::move(actual);
                }
                s.initialized.store(true);
                signal_state();
                s.decoder->run();
            } catch(const std::exception& e) {
                std::lock_guard lock(domain);
                ++host_faults;
                fault_text=e.what();
                notices.notify_all();
            }
            s.done.store(true);
            signal_state();
        });
        std::unique_lock wait(done_mutex);
        need(done_change.wait_for(wait,3s,[&]{return s.initialized.load() || s.done.load();}) && s.initialized.load(),
             "isolated worker started with its actual software decoder");
        return s;
    }
    void dispose(const Session& s) {
        std::lock_guard lock(domain);
        Port::dispose(*c,s.id);
    }
    bool finished(Session& s,std::chrono::milliseconds within) {
        std::unique_lock lock(done_mutex);
        return done_change.wait_for(lock,within,[&]{return s.done.load();});
    }
    bool pending() {
        return std::atomic_ref<uint32_t>(storage[1]).load()!=std::atomic_ref<uint32_t>(storage[2]).load();
    }
    Message pop_locked() {
        const auto n=std::atomic_ref<uint32_t>(storage[1]).load(std::memory_order_relaxed);
        const auto end=std::atomic_ref<uint32_t>(storage[2]).load(std::memory_order_acquire);
        const auto* entry=reinterpret_cast<const uint8_t*>(storage.data())+12+n;
        uint32_t len;
        std::memcpy(&len,entry,4);
        need(n<end && n+4+len<=end,"ordinary linear test queue messages");
        Message m;
        std::string why;
        const auto ok=Message::parse(entry+4,len,m,why);
        need(ok,"decode only worker-generated messages: "+why);
        std::atomic_ref<uint32_t>(storage[1]).store(n+4+len,std::memory_order_release);
        c->drained();
        return m;
    }
    Message take() {
        std::unique_lock lock(domain);
        need(notices.wait_for(lock,3s,[&]{return pending() || host_faults;}),"wait for expected ordinary notification");
        need(!host_faults,"unexpected host fault: "+fault_text);
        return pop_locked();
    }
    std::vector<Message> current() {
        std::lock_guard lock(domain);
        std::vector<Message> messages;
        while(pending()) messages.push_back(pop_locked());
        return messages;
    }
    void complete(const Message& request) {
        auto response=request.answer(ipa::kGuestReply);
        response.surfaces.push_back(request.uuid[0]);
        response.s32(ipa::key(",err"),0).uuid_param(ipa::key(",uui"),request.uuid);
        std::lock_guard lock(domain);
        Port::buffer_reply(*c,std::move(response));
    }
    void send(Session& s,const Unit& unit,int64_t client_frame,unsigned seq) {
        // One ordinary authored access unit, as used by the in-process
        // decoder worker. No operating system/guest transport is involved.
        Bytes payload;
        ipa::put32(payload,uint32_t(unit.data.size()+16));
        ipa::put32(payload,ipa::fourcc("sbuf"));
        ipa::put32(payload,uint32_t(unit.data.size()+8));
        ipa::put32(payload,ipa::fourcc("sdat"));
        payload.insert(payload.end(),unit.data.begin(),unit.data.end());
        Message msg;
        msg.uuid=s.id; msg.reply=seq; msg.type=ipa::kDecode; msg.flags=ipa::kWantsReply;
        Decoder::Command command{Decoder::Kind::Decode,std::move(msg)};
        command.frame=client_frame;
        command.sample=std::move(payload);
        s.decoder->push(std::move(command));
    }
    void finish(Session& s) {
        Message msg;
        msg.uuid=s.id; msg.reply=9000; msg.type=ipa::kFinish; msg.flags=ipa::kWantsReply;
        s.decoder->push({Decoder::Kind::Finish,std::move(msg)});
    }
    void verify_surface(Session& s,Shape shape,unsigned n) {
        std::lock_guard lock(domain);
        surfaces.at(s.id[0])->verify_picture(shape,n);
    }
    void verify_cancelled_surface(Session& s) {
        std::lock_guard lock(domain);
        const auto& old=surfaces.at(s.id[0])->bytes;
        need(std::all_of(old.begin(),old.end(),[](uint8_t v){return v==0xa9;}),"cancelled frames did not modify the old surface");
    }
};

int64_t frame_id(const Message& m) {
    int64_t result=0;
    need(m.get_s64(ipa::key(",frm"),result),"worker produced its frame identifier");
    return result;
}
void successful_reply(const Message& m,Id id,uint32_t type) {
    int32_t error=-1;
    need(m.uuid==id && m.type==type && (m.flags&ipa::kHostReply) &&
         m.get_s32(ipa::key(",err"),error) && !error,"same-session successful worker reply");
}
Message issue(Bench& b,Session& s,const Clip& clip,int64_t id) {
    b.send(s,clip.units.front(),id,12);
    successful_reply(b.take(),s.id,ipa::kDecode);
    const auto ask=b.take();
    need(ask.type==ipa::kRequestBuffer && ask.uuid==s.id && frame_id(ask)==id,"buffer requested for its own frame");
    return ask;
}
void emitted(Bench& b,Session& s,Shape shape,unsigned image,int64_t id) {
    const auto m=b.take();
    need(m.type==ipa::kEmitFrame && m.uuid==s.id && frame_id(m)==id && m.find(ipa::key(",uui"),"=uui"),
         "successful display notification belongs to the expected live session");
    b.verify_surface(s,shape,image);
}
struct Counts {unsigned bad=0,retired=0,late=0,published=0;};

void finish_and_close(const Clip& clip,Counts& total) {
    Bench b;
    auto& a=b.add(clip,a_id);
    for(unsigned i=0;i<clip.units.size();++i)
        b.send(a,clip.units[i],1000+clip.units[i].ordinal,i+1);
    unsigned sent=0,emitted_count=0;
    while(sent<clip.units.size() || emitted_count<clip.units.size()) {
        const auto m=b.take();
        need(m.uuid==a_id,"only original session before normal finish");
        if(m.type==ipa::kDecode) {
            successful_reply(m,a_id,ipa::kDecode);
            ++sent;
        } else {
            need(m.type==ipa::kRequestBuffer,"ordinary pre-drain image request");
            const auto id=frame_id(m);
            const auto ordinal=clip.units[emitted_count++].ordinal;
            need(id==1000+ordinal,"coding order and original frame ticket");
            b.complete(m);
            emitted(b,a,clip.s,ordinal,id);
        }
    }
    need(b.current().empty(),"every frame was delivered before the finish");
    b.finish(a);
    successful_reply(b.take(),a_id,ipa::kFinish);
    b.dispose(a);
    need(b.finished(a,1000ms),"finished stream disposed normally");
    total.published+=emitted_count;
    std::printf("owned-vt-session-case: normal-finish frames=%u retired=1\n",emitted_count);
}
void waiting_then_reopen(const Clip& old_clip,const Clip& new_clip,Counts& total) {
    Bench b;
    auto& a=b.add(old_clip,a_id);
    const auto old_ask=issue(b,a,old_clip,100);
    b.dispose(a);
    auto& n=b.add(new_clip,b_id);
    const auto new_ask=issue(b,n,new_clip,200);
    need(old_ask.reply==new_ask.reply,"ordinary ticket counters repeat independently in fresh sessions");
    b.complete(old_ask); // the legitimate original reply arrives after its close
    b.complete(new_ask);
    emitted(b,n,new_clip.s,0,200);
    const bool retired=b.finished(a,450ms);
    const auto remaining=b.current();
    need(remaining.empty(),"delayed old buffer reply did not complete the new session");
    b.verify_cancelled_surface(a);
    total.bad+=!retired; total.retired+=retired; ++total.published;
    if(!retired) a.decoder->stop(); // don't let the legacy worker reach its fallback timeout
    b.dispose(n);
    need(b.finished(n,900ms),"new session closes normally");
    std::printf("owned-vt-session-case: close-await-reopen old_retired=%u new_frames=1\n",unsigned(retired));
}
void decoding_then_reopen(const Clip& old_clip,const Clip& new_clip,Counts& total) {
    Bench b;
    auto& a=b.add(old_clip,a_id,true);
    b.send(a,old_clip.units.front(),300,9);
    a.gate->ready();
    b.dispose(a);
    auto& n=b.add(new_clip,b_id);
    const auto new_ask=issue(b,n,new_clip,400);
    b.complete(new_ask);
    emitted(b,n,new_clip.s,0,400);
    a.gate->release();
    const bool retired=b.finished(a,450ms);
    const auto leftovers=b.current();
    unsigned late=0;
    for(const auto& m:leftovers) {
        need(m.uuid==a_id,"new session emitted exactly its own picture");
        ++late;
    }
    b.verify_cancelled_surface(a);
    total.bad+=!retired || late;total.retired+=retired;total.late+=late;++total.published;
    if(!retired) a.decoder->stop();
    b.dispose(n);
    need(b.finished(n,900ms),"new session closes after old completion");
    std::printf("owned-vt-session-case: close-decode-reopen old_retired=%u late_outbound=%u new_frames=1\n",unsigned(retired),late);
}

void run_vt() {
    const Mf local;
    const auto old_clip=encode({96,64,4,1,0});
    const auto new_clip=encode({96,64,4,5,0});
    const auto delayed=encode({96,64,12,2,2});
    Counts total;
    finish_and_close(delayed,total);
    waiting_then_reopen(old_clip,new_clip,total);
    decoding_then_reopen(old_clip,new_clip,total);
    std::printf("owned-vt-session: cases=3 bad=%u retired_cancelled=%u late_outbound=%u published=%u device=0\n",
                total.bad,total.retired,total.late,total.published);
    need(total.bad==0,"normal close must immediately retire a waiting decoder and suppress its later notifications");
}
} // namespace owned_vt_sessions

#include "owned_vt_media_chain.h"
#ifdef IPA_OWNED_AV_JOURNEY
#include "owned_av_session_win.h"
#endif

int main(int argc,char** argv) {
    try {
#ifdef IPA_OWNED_AV_JOURNEY
        if(argc==2 && std::string_view(argv[1])=="--verify-av-session") {
            owned_vt_sessions::av_journey::run();
            return 0;
        }
#endif
        if(argc==2 && std::string_view(argv[1])=="--verify-media-chain") {
            owned_vt_sessions::media_chain::run_chain();
            return 0;
        }
        if(argc!=1) return 2;
        owned_vt_sessions::run_vt();
        return 0;
    } catch(const std::exception& e) {std::fprintf(stderr,"owned-vt-session: %s\n",e.what());return 1;}
}
