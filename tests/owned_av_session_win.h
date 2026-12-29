#pragma once
#include "owned_av_audio_bridge.h"

// One in-process host-lifecycle controller drives the real worker and real
// audio queue. Its gates are deliberately not a device clock or an IPA runner.
namespace owned_vt_sessions {
namespace av_journey {

enum class Event {
    Start, SampleInput, QueueBeforeDrain, BothFinishing, StaleAudioIgnored,
    AudioTailPlayed, AudioClosed, VideoTailPublished, VideoFinishReplied, VideoClosed, Closed
};
using E=Event;

struct JointResult {
    media_chain::Totals video;
    unsigned pcm_words=0, phases=0, tails_audio=0, tails_video=0;
};

void coordinated(Bench& b,owned_av_audio::Track& audio,const Clip& clip,const std::vector<Frame>& reference,
                 const std::shared_ptr<OwnedSurface>& pool,Id id,Key base,unsigned tail,std::int16_t tone,
                 bool audio_first,JointResult& total) {
    const bool reopened=audio_first;
    need(b.current().empty(),"no previous video receipts at session start");
    need(clip.s.n==12 && clip.units.size()==clip.s.n && reference.size()==clip.s.n && clip.reordered,
         "normal reordered 30 Hz clip for the unified host test");
    constexpr unsigned audio_per_frame=1600; // 48 kHz / 30 Hz
    const unsigned sample_count=clip.s.n*audio_per_frame+tail;
    const auto prior=audio.accepted_frames();
    const auto played=audio.completed_frames();
    std::vector<E> journal;

    audio.begin(sample_count,tone);
    auto& s=b.add(clip,id,false,true,pool);
    media_chain::start(b,s,clip,{clip.s.w,clip.s.h,6,false});
    ++total.video.starts;
    journal.push_back(E::Start);

    // Intake is interleaved by one session controller. Audio uses its own
    // sample clock and video keeps authored PTS despite coding reordering.
    unsigned submitted=0,acked=0,shown=0;
    for(const auto& u:clip.units) {
        audio.feed(audio_per_frame);
        b.send(s,u,base+u.ordinal*frame_ticks,600+submitted++);
        ++total.video.queued;
    }
    audio.feed(tail);
    need(audio.accepted_frames()==prior+sample_count && audio.completed_frames()==played,
         "same duration grid and unplayed PCM are part of this active session");
    journal.push_back(E::SampleInput);
    while(acked<submitted || shown+1<submitted) {
        const auto msg=b.take();
        if (msg.type==ipa::kDecode) media_chain::recv_ack(msg,s.id,600+acked++,total.video);
        else {
            const auto next=base+shown*frame_ticks;
            const auto previous=media_chain::snapshot(b,s);
            b.complete(media_chain::request(msg,s.id,next));
            media_chain::present(b,s,reference.at(shown++),next,previous,false,total.video);
        }
    }
    need(shown+1==submitted && b.current().empty() && !s.done.load(),"body ended with one genuinely deferred video frame");
    journal.push_back(E::QueueBeforeDrain);

    audio.begin_drain();
    b.finish(s);
    const auto last=base+shown*frame_ticks;
    const auto ask=media_chain::request(b.take(),s.id,last);
    need(audio.genuinely_pending() && b.current().empty() && !s.done.load(),
         "both real workers have tails pending before either substitute releases completion");
    journal.push_back(E::BothFinishing);
    if (reopened) {
        const auto pixels=media_chain::snapshot(b,s);
        audio.signal_previous_completion();
        need(audio.genuinely_pending() && b.current().empty() && media_chain::snapshot(b,s)==pixels,
             "late old PCM event disturbed neither new PCM nor the new video");
        journal.push_back(E::StaleAudioIgnored);
    }

    const auto finish_audio=[&] {
        const auto words=audio.complete_and_retire();
        need(words==sample_count*2 && audio.completed_frames()==played+sample_count+8*480,
             "normal audio drain releases exactly this stereo stream and its eight priming packets");
        total.pcm_words+=words;
        ++total.tails_audio;
        journal.push_back(E::AudioTailPlayed);
        journal.push_back(E::AudioClosed);
    };
    const auto finish_video=[&] {
        const auto previous=media_chain::snapshot(b,s);
        b.complete(ask);
        media_chain::present(b,s,reference.at(shown++),last,previous,false,total.video);
        journal.push_back(E::VideoTailPublished);
        successful_reply(b.take(),s.id,ipa::kFinish);
        journal.push_back(E::VideoFinishReplied);
        b.dispose(s);
        need(b.finished(s,1000ms) && b.current().empty() && shown==clip.s.n,
             "normal video receipt came after its own final frame and before worker release");
        ++total.tails_video;
        journal.push_back(E::VideoClosed);
    };

    if (audio_first) {
        finish_audio();
        need(!s.done.load() && b.current().empty(),"audio alone must not finish the joint session");
        finish_video();
    } else {
        finish_video();
        need(audio.genuinely_pending(),"video alone must not complete the pending audio in this session");
        finish_audio();
    }
    journal.push_back(E::Closed);
    auto expected=std::vector{E::Start,E::SampleInput,E::QueueBeforeDrain,E::BothFinishing};
    if (reopened) expected.push_back(E::StaleAudioIgnored);
    const std::array a{E::AudioTailPlayed,E::AudioClosed};
    const std::array v{E::VideoTailPublished,E::VideoFinishReplied,E::VideoClosed};
    const auto append=[&](const auto& e){expected.insert(expected.end(),e.begin(),e.end());};
    if (audio_first) {append(a);append(v);} else {append(v);append(a);}
    expected.push_back(E::Closed);
    need(journal==expected,"integrated host stop/reopen changed its documented test sequence");
    ++total.phases;
    std::printf("owned-av-phase: %s frames=%u first=%lld last=%lld pcm_frames=%u tail_packet=%u ordered_events=%zu\n",
                audio_first?"reopened-audio-first":"initial-video-first",shown,static_cast<long long>(base),
                static_cast<long long>(last),sample_count,tail,journal.size());
}

void run() {
    const Mf local;
    const auto a=encode({96,64,12,2,2});
    const auto n=encode({96,64,12,5,2});
    const auto original=media_chain::expected_video(a,{96,64,6,false});
    const auto updated=media_chain::expected_video(n,{96,64,6,false});
    auto reused=std::make_shared<OwnedSurface>(a.s,true);
    Bench b;
    owned_av_audio::Track audio;
    JointResult t;
    coordinated(b,audio,a,original,reused,a_id,12000000,137,2048,false,t);
    // Reenter with the same host objects and buffer pool right after both
    // actual workers retire. No per-component reinitialization of the host.
    coordinated(b,audio,n,updated,reused,b_id,81000000,103,12288,true,t);
    {
        std::lock_guard lock(b.domain);
        need(b.surfaces.at(a_id[0]).get()==b.surfaces.at(b_id[0]).get(),"both video sessions used the same owned pool");
    }
    need(t.phases==2 && t.video.starts==2 && t.video.queued==24 && t.video.acked==24 &&
         t.video.emitted==24 && t.tails_video==2 && t.tails_audio==2 && t.pcm_words==77280 &&
         audio.accepted_frames()==38640 && audio.completed_frames()==46320 &&
         audio.ignored_old_events()==1 && t.video.bgra==24*96*64*4,
         "all joined normal host media evidence was actually exercised");
    std::printf("owned-av-session: sessions=2 shared_host=1 shared_video_pool=1 queued=24 acked=24 video_frames=24 "
                "video_tails=2 pcm_tails=2 pcm_words=%u checked_bgra_channels=%u late_audio_isolated=1 "
                "real_audio_endpoint=0 real_video_surface=0\n",t.pcm_words,t.video.bgra);
}
}
}
