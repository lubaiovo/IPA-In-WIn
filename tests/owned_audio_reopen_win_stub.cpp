// An independent local WinMM substitute for the normal AudioOutput entry.
// Only process-owned Win32 events are real. No WinMM library is linked.
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace device_stub {
using namespace std::chrono_literals;
using Pcm=std::int16_t;
constexpr unsigned sample_rate=48000,channels=2,packet_frames=480,prime_packets=8;
using Samples=std::vector<Pcm>;
void need(bool ok,const char* why) {if (!ok) throw std::runtime_error(why);}
void must(bool ok,const char* why) {
    if (!ok) { std::fprintf(stderr,"device substitute invariant: %s\n",why); std::abort(); }
}
struct Block { WAVEHDR* header; Samples samples; bool silence; };
struct Device {
    HANDLE event{},late_event{};
    std::deque<Block> queued;
    Samples sent,played;
    std::vector<unsigned> submissions;
    unsigned epochs=0,finished_waits=0,resets=0,abandoned=0,abandoned_silent_frames=0,timeout=0,rejected=0;
    bool closed=false,release=false,reject_tail=false;
    ~Device() {if(late_event) CloseHandle(late_event);}
};
struct Lab {
    std::mutex mutex;
    std::condition_variable change;
    std::vector<std::unique_ptr<Device>> devices;
} lab;
Device& find(HWAVEOUT h) {
    for (auto& p:lab.devices)
        if (reinterpret_cast<HWAVEOUT>(p.get())==h) {
            must(!p->closed,"no API use after close");
            return *p;
        }
    std::abort();
}
Device& find_event(HANDLE h) {
    for(auto& p:lab.devices) if(!p->closed && p->event==h) return *p;
    std::abort();
}
MMRESULT WINAPI open(LPHWAVEOUT out,UINT id,LPCWAVEFORMATEX f,DWORD_PTR event,DWORD_PTR,DWORD flags) {
    must(id==WAVE_MAPPER && flags==CALLBACK_EVENT && f->nChannels==channels &&
         f->nSamplesPerSec==sample_rate && f->wBitsPerSample==16,"normal requested studio output");
    auto p=std::make_unique<Device>();
    p->event=reinterpret_cast<HANDLE>(event);
    must(DuplicateHandle(GetCurrentProcess(),p->event,GetCurrentProcess(),&p->late_event,0,FALSE,DUPLICATE_SAME_ACCESS)!=0,
         "duplicate owned event for a delayed old notification");
    std::lock_guard lock(lab.mutex);
    must(std::none_of(lab.devices.begin(),lab.devices.end(),[](const auto& d){return !d->closed;}),
         "old device released before starting a new session");
    *out=reinterpret_cast<HWAVEOUT>(p.get());
    lab.devices.push_back(std::move(p));
    lab.change.notify_all();
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI prepare(HWAVEOUT h,LPWAVEHDR header,UINT bytes) {
    std::lock_guard lock(lab.mutex);
    (void)find(h);
    must(bytes==sizeof(WAVEHDR) && header->lpData && header->dwBufferLength==packet_frames*channels*sizeof(Pcm),
         "normal owned header");
    header->dwFlags|=WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI write(HWAVEOUT h,LPWAVEHDR header,UINT bytes) {
    std::lock_guard lock(lab.mutex);
    auto& d=find(h);
    must(bytes==sizeof(WAVEHDR) && header->dwBufferLength && header->dwBufferLength%(channels*sizeof(Pcm))==0 &&
         (header->dwFlags&WHDR_PREPARED) && !(header->dwFlags&WHDR_INQUEUE),"no duplicate submission");
    const auto frames=unsigned(header->dwBufferLength/(channels*sizeof(Pcm)));
    must(frames<=packet_frames,"no bytes beyond the prepared owned packet");
    Samples data(frames*channels);
    std::memcpy(data.data(),header->lpData,header->dwBufferLength);
    const bool silence=std::all_of(data.begin(),data.end(),[](Pcm v){return v==0;});
    if (!silence && frames<packet_frames && d.reject_tail) {
        ++d.rejected;
        lab.change.notify_all();
        return MMSYSERR_ERROR;
    }
    if (!silence) {
        d.sent.insert(d.sent.end(),data.begin(),data.end());
        d.submissions.push_back(frames);
    }
    header->dwFlags=(header->dwFlags&~WHDR_DONE)|WHDR_INQUEUE;
    d.queued.push_back({header,std::move(data),silence});
    lab.change.notify_all();
    return MMSYSERR_NOERROR;
}
void return_headers(Device& d,bool played) {
    for (const auto& b:d.queued) {
        const auto bytes=b.samples.size()*sizeof(Pcm);
        must(b.header->dwBufferLength==bytes && std::memcmp(b.header->lpData,b.samples.data(),bytes)==0,
             "prepared bytes remained intact while in flight");
        if (played && !b.silence) d.played.insert(d.played.end(),b.samples.begin(),b.samples.end());
        if (!played && !b.silence) d.abandoned+=unsigned(b.samples.size()/channels);
        if (!played && b.silence) d.abandoned_silent_frames+=unsigned(b.samples.size()/channels);
        b.header->dwFlags=(b.header->dwFlags&~WHDR_INQUEUE)|WHDR_DONE;
    }
    d.queued.clear();
}
MMRESULT WINAPI reset(HWAVEOUT h) {
    std::lock_guard lock(lab.mutex);
    auto& d=find(h);
    ++d.resets;
    return_headers(d,false);
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI unprepare(HWAVEOUT h,LPWAVEHDR header,UINT bytes) {
    std::lock_guard lock(lab.mutex);
    (void)find(h);
    must(bytes==sizeof(WAVEHDR) && !(header->dwFlags&WHDR_INQUEUE),"shutdown returned every prepared buffer");
    header->dwFlags&=~WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI close(HWAVEOUT h) {
    std::lock_guard lock(lab.mutex);
    auto& d=find(h);
    must(d.queued.empty() && d.resets==1,"close owns completed or reset buffers exactly once");
    d.closed=true;
    lab.change.notify_all();
    return MMSYSERR_NOERROR;
}
DWORD WINAPI wait(HANDLE handle,DWORD millis) {
    Device* d;
    {
        std::lock_guard lock(lab.mutex);
        d=&find_event(handle);
        must(millis>0 && millis<=750,"bounded owned event wait");
        ++d->epochs;
        lab.change.notify_all();
    }
    const auto res=::WaitForSingleObject(handle,millis);
    {
        std::lock_guard lock(lab.mutex);
        must(!d->closed,"close joins the waiting worker first");
        if (res==WAIT_OBJECT_0 && d->release) {
            return_headers(*d,true);
            d->release=false;
        }
        if (res==WAIT_TIMEOUT) ++d->timeout;
        ++d->finished_waits;
        lab.change.notify_all();
    }
    return res;
}
// These paths are forbidden in the probe, not merely unused by convention.
HRESULT WINAPI no_com(LPVOID,DWORD) {std::abort();}
HRESULT WINAPI no_device(REFCLSID,LPUNKNOWN,DWORD,REFIID,LPVOID*) {std::abort();}
} // namespace device_stub

#define waveOutOpen device_stub::open
#define waveOutPrepareHeader device_stub::prepare
#define waveOutWrite device_stub::write
#define waveOutReset device_stub::reset
#define waveOutUnprepareHeader device_stub::unprepare
#define waveOutClose device_stub::close
#define WaitForSingleObject device_stub::wait
#define CoInitializeEx device_stub::no_com
#define CoCreateInstance device_stub::no_device
#include "../native/src/audio_output.cpp"
#undef waveOutOpen
#undef waveOutPrepareHeader
#undef waveOutWrite
#undef waveOutReset
#undef waveOutUnprepareHeader
#undef waveOutClose
#undef WaitForSingleObject
#undef CoInitializeEx
#undef CoCreateInstance

bool ipa::GuestMemory::read(uint64_t,void*,size_t) const { std::abort(); }

namespace {
using namespace device_stub;
struct Mark {
    unsigned frames;
    Pcm marker;
    Samples pcm() const {
        Samples out(frames*channels);
        for (unsigned f=0;f<frames;++f) {
            out[2*f]=Pcm(marker+int((f%7)*32));
            out[2*f+1]=Pcm(-marker-int((f%5)*64)-16);
        }
        return out;
    }
};
struct Session {
    Device* device;
    uint64_t stream;
};
template<class Pred>
void eventually(Pred p,const char* why) {
    std::unique_lock lock(lab.mutex);
    need(lab.change.wait_for(lock,3s,p),why);
}
Session push(ipa::AudioOutput& output,Mark mark,bool explicit_prime=false) {
    const auto id=output.open(sample_rate,channels,packet_frames,false,320,80);
    need(id!=0,"normal AudioOutput open with substitute");
    Device* device;
    {
        std::lock_guard lock(lab.mutex);
        device=lab.devices.back().get();
    }
    if(explicit_prime) need(output.prime(id),"explicit usual prefill");
    auto values=mark.pcm();
    std::vector<float> input;
    for (auto w:values) input.push_back(float(w)/32768.f);
    need(output.submit(id,input.data(),mark.frames)==mark.frames,"normal PCM submission");
    return {device,id};
}
void await_worker(Session s) {
    // take_stream itself signals the auto-reset event once. Verify a second
    // waiter is reached without any progress from that wakeup.
    eventually([&]{return s.device->epochs>=2;},"worker returns to waiting after the initial wakeup");
}
void complete(Session s) {
    {
        std::lock_guard lock(lab.mutex);
        must(!s.device->closed,"only an open session can complete");
        s.device->release=true;
    }
    need(SetEvent(s.device->late_event)!=0,"post substitute completion for this session only");
    eventually([&]{return s.device->closed;},"completion is followed by normal host close");
}

struct Evidence {unsigned sessions=0,words=0,late_events=0,timeouts=0,cancels=0;};
void verify(Evidence& proof,Session s,Mark mark,unsigned sent,unsigned played,unsigned reset,unsigned refused=0) {
    std::lock_guard lock(lab.mutex);
    const auto& d=*s.device;
    const auto all=mark.pcm();
    need(d.closed && d.resets==1 && d.queued.empty() && d.reject_tail==(refused!=0) && d.rejected==refused,
         "session has no owned live output or duplicate shutdown");
    need(d.sent.size()==sent*channels && d.played.size()==played*channels && d.abandoned==reset,
         "submitted, completed and cancelled counts belong to this session");
    need(std::equal(d.sent.begin(),d.sent.end(),all.begin()) &&
         std::equal(d.played.begin(),d.played.end(),all.begin()),"separate old/new PCM identity and original channel order");
    if (sent%packet_frames)
        need(d.submissions.back()==sent%packet_frames,"short final packet did not include stale padding");
    ++proof.sessions; proof.words+=unsigned(d.played.size());
}
constexpr Mark old_sound{617,2048},new_sound{137,12288};
void begin_finish(ipa::AudioOutput& output,Session s) {
    need(output.finish(s.stream),"normal stop schedules asynchronous drain");
    need(output.submit(s.stream,nullptr,0)==0 && !output.prime(s.stream),"old stream no longer accepts writes");
    await_worker(s);
}
void new_session(ipa::AudioOutput& output,Evidence& proof,const Session* stale=nullptr) {
    const auto next=push(output,new_sound,true);
    begin_finish(output,next);
    if (stale) {
        unsigned epoch;
        {
            std::lock_guard lock(lab.mutex);
            epoch=next.device->finished_waits;
        }
        need(SetEvent(stale->device->late_event)!=0,"inject delayed old-session notification");
        {
            std::unique_lock lock(lab.mutex);
            need(!lab.change.wait_for(lock,25ms,[&]{return next.device->finished_waits!=epoch;}),
                 "a stale completion must not wake the new session");
            need(next.device->played.empty() && !next.device->closed,"stale notification did not complete new output");
        }
        ++proof.late_events;
    }
    complete(next);
    verify(proof,next,new_sound,new_sound.frames,new_sound.frames,0);
}

void completed_then_reopen(Evidence& proof) {
    ipa::AudioOutput output;
    const auto old=push(output,old_sound);
    begin_finish(output,old);
    complete(old);
    output.cancel_finish(); // join the completed predecessor, as IOAudio2 starts
    verify(proof,old,old_sound,617,617,0);
    new_session(output,proof,&old);
    constexpr unsigned queued=prime_packets*packet_frames;
    need(output.submitted_frames==754 && output.played_frames==2*queued+754,"natural completions counted once");
    std::puts("owned-audio-reopen-case: graceful-then-reopen old_played=617 new_played=137");
}
void immediate_reopen(Evidence& proof) {
    ipa::AudioOutput output;
    const auto old=push(output,old_sound,true);
    begin_finish(output,old);
    // IOAudio2::start cancels a pending predecessor before opening the new
    // stream. Force the old worker to be waiting, rather than timing a race.
    output.cancel_finish();
    verify(proof,old,old_sound,617,0,617);
    new_session(output,proof,&old);
    need(output.submitted_frames==754 && output.played_frames==prime_packets*packet_frames+137,
         "reset of the predecessor was not reported as played");
    ++proof.cancels;
    std::puts("owned-audio-reopen-case: immediate-reopen old_reset=617 new_played=137");
}
void active_cancel_then_reopen(Evidence& proof) {
    ipa::AudioOutput output;
    const auto old=push(output,old_sound);
    need(output.close(old.stream),"ordinary active cancellation");
    verify(proof,old,old_sound,480,0,480);
    new_session(output,proof,&old);
    need(output.submitted_frames==754 && output.played_frames==prime_packets*packet_frames+137,
         "active abort did not flush or count the staged old tail");
    ++proof.cancels;
    std::puts("owned-audio-reopen-case: active-cancel old_tail_sent=0 new_played=137");
}
void destructor_interrupts(Evidence& proof) {
    auto output=std::make_unique<ipa::AudioOutput>();
    const auto old=push(*output,old_sound);
    begin_finish(*output,old);
    output.reset(); // actual implicit destructor and jthread stop callback
    verify(proof,old,old_sound,617,0,617);
    ipa::AudioOutput next;
    new_session(next,proof,&old);
    ++proof.cancels;
    std::puts("owned-audio-reopen-case: object-exit old_reset=617 new_played=137");
}
void timeout_then_reopen(Evidence& proof) {
    ipa::AudioOutput output;
    const auto old=push(output,old_sound);
    begin_finish(output,old);
    eventually([&]{return old.device->closed;},"bounded drain expires without any completion");
    need(old.device->timeout==1,"normal timeout notifies exactly once before closing");
    verify(proof,old,old_sound,617,0,617);
    output.cancel_finish();
    new_session(output,proof,&old);
    ++proof.timeouts;
    std::puts("owned-audio-reopen-case: drain-timeout old_reset=617 new_played=137");
}
void refusal_then_reopen(Evidence& proof) {
    ipa::AudioOutput output;
    const auto old=push(output,old_sound);
    {
        std::lock_guard lock(lab.mutex);
        old.device->reject_tail=true;
    }
    begin_finish(output,old);
    complete(old);
    output.cancel_finish();
    verify(proof,old,old_sound,480,480,0,1);
    new_session(output,proof,&old);
    need(output.submitted_frames==754 && output.played_frames==2*prime_packets*packet_frames+617,
         "refused tail does not claim playback and earlier control does finish");
    std::puts("owned-audio-reopen-case: tail-refusal old_played=480 new_played=137");
}
} // namespace

#ifdef IPA_OWNED_AV_JOURNEY
#include "owned_av_audio_bridge.h"

namespace owned_av_audio {
struct Track::Impl {
    ipa::AudioOutput output;
    Session current{};
    Device* previous=nullptr;
    Mark mark{};
    std::vector<float> input;
    unsigned cursor=0, late=0;
    bool draining=false;
};

Track::Track():p_(std::make_unique<Impl>()) {}
Track::~Track()=default;
void Track::begin(unsigned frames,std::int16_t marker) {
    auto& p=*p_;
    need(!p.current.device && !p.draining && frames>packet_frames && frames%packet_frames,
         "normal partial PCM tail in a fresh session");
    // 600 ms of room, including eight 10 ms silent blocks and the short
    // generated audio. No elapsed hardware playback is needed for intake.
    p.current.stream=p.output.open(sample_rate,channels,packet_frames,false,600,80);
    need(p.current.stream!=0,"could not start coordinated host audio");
    {
        std::lock_guard lock(lab.mutex);
        p.current.device=lab.devices.back().get();
        need(p.current.device!=p.previous,"same AudioOutput must obtain a new owned queue");
    }
    p.mark={frames,marker};p.cursor=0;
    p.input.clear();
    for(auto w:p.mark.pcm()) p.input.push_back(float(w)/32768.f);
    need(p.output.prime(p.current.stream),"normal prefill across the coordinated session");
}
void Track::feed(unsigned frames) {
    auto& p=*p_;
    need(!p.draining && p.current.device && frames && frames<=p.mark.frames-p.cursor,"coordinated PCM chunk bounds");
    need(p.output.submit(p.current.stream,p.input.data()+p.cursor*channels,frames)==frames,"lost a coordinated PCM chunk");
    p.cursor+=frames;
}
void Track::begin_drain() {
    auto& p=*p_;
    need(p.current.device && !p.draining && p.cursor==p.mark.frames,"normal audio finish after complete sample intake");
    {
        std::lock_guard lock(lab.mutex);
        const auto& device=*p.current.device;
        const auto complete_count=p.mark.frames-p.mark.frames%packet_frames;
        need(device.sent.size()==complete_count*channels && !device.submissions.empty() &&
             device.submissions.back()==packet_frames,"short PCM tail must await the real finish path");
    }
    begin_finish(p.output,p.current);
    p.draining=true;
    need(genuinely_pending(),"audio tail was not awaiting its own completion");
}
bool Track::genuinely_pending() {
    auto& p=*p_;
    std::lock_guard lock(lab.mutex);
    if (!p.draining || !p.current.device) return false;
    const auto& d=*p.current.device;
    return !d.closed && d.played.empty() && d.sent.size()==p.mark.frames*channels &&
           !d.submissions.empty() && d.submissions.back()==p.mark.frames%packet_frames;
}
void Track::signal_previous_completion() {
    auto& p=*p_;
    need(p.previous && genuinely_pending(),"old event goes to a later session with pending audio");
    unsigned seen;
    {
        std::lock_guard lock(lab.mutex);
        need(p.previous->closed,"the original PCM was already drained and closed");
        seen=p.current.device->finished_waits;
    }
    need(SetEvent(p.previous->late_event)!=0,"signal a process-owned previous audio completion");
    {
        std::unique_lock lock(lab.mutex);
        need(!lab.change.wait_for(lock,25ms,[&]{return p.current.device->finished_waits!=seen;}),
             "old completion woke or released the fresh audio session");
    }
    need(genuinely_pending(),"old audio signal released any new samples");
    ++p.late;
}
unsigned Track::complete_and_retire() {
    auto& p=*p_;
    need(genuinely_pending(),"test cannot complete audio without its final packet queued");
    complete(p.current);
    p.output.cancel_finish(); // join the drained worker without cancelling any samples
    Evidence proof;
    verify(proof,p.current,p.mark,p.mark.frames,p.mark.frames,0);
    p.previous=p.current.device;
    p.current={};
    p.draining=false;
    return proof.words;
}
std::uint64_t Track::completed_frames() const {return p_->output.played_frames.load();}
std::uint64_t Track::accepted_frames() const {return p_->output.submitted_frames.load();}
unsigned Track::ignored_old_events() const {return p_->late;}
}
#else
int main() {
    try {
        Evidence proof;
        completed_then_reopen(proof);
        immediate_reopen(proof);
        active_cancel_then_reopen(proof);
        destructor_interrupts(proof);
        timeout_then_reopen(proof);
        refusal_then_reopen(proof);
        std::printf("owned-audio-reopen: cases=6 sessions=%u checked_stereo_words=%u late_events=%u timeouts=%u cancels=%u real_audio_api=0\n",
                    proof.sessions,proof.words,proof.late_events,proof.timeouts,proof.cancels);
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"owned-audio-reopen: %s\n",e.what());
        return 1;
    }
}
#endif
