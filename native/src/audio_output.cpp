#include "audio_output.h"
#include "audio_pcm16.h"
#include "audio_packets.h"
#include "audio_drain.h"
#include "audio_queue_budget.h"
#include "audio_write_gate.h"
#include "audio_direct_slot.h"
#include "guest_memory.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmsystem.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace ipa {
using Microsoft::WRL::ComPtr;

uint32_t AudioOutput::default_rate() {
    if (test_clock) return 48000;
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) return 0;
    uint32_t rate = 0;
    {
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        ComPtr<IAudioClient> client;
        WAVEFORMATEX* format = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                       IID_PPV_ARGS(&enumerator))) &&
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) &&
            SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(client.GetAddressOf()))) &&
            SUCCEEDED(client->GetMixFormat(&format))) rate = format->nSamplesPerSec;
        CoTaskMemFree(format);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return rate;
}

struct AudioOutput::Stream {
    using Clock = std::chrono::steady_clock;
    Clock::time_point tail{};
    struct Packet {
        Clock::time_point due{};
        WAVEHDR header{};
        std::vector<int16_t> pcm;
        bool queued = false;
    };
    uint32_t rate, channels, capacity;
    size_t silence = 0; // buffers of silence a start queues
    bool muted, started = false, heard = false;
    std::mutex writer;
    std::atomic<bool> closing{false};
    HWAVEOUT device = nullptr;
    HANDLE event = nullptr;
    std::vector<Packet> packets;
    std::vector<float> input;
    audio_packet_detail::SilencePrime priming; // writer lock, shared by prime and submit
    Packet* filling = nullptr; // submit(): the buffer being filled
    bool filling_audible = false; // carried through partial submissions, retries and finish()
    uint32_t filled = 0;       // its frames
    std::chrono::steady_clock::time_point sample_start{};
    uint64_t sample_frames = 0;

    Stream(uint32_t hz, uint32_t count, uint32_t frames, bool mute, audio_queue_budget::Budget budget)
        : rate(hz), channels(count), capacity(frames), silence(budget.silence), muted(mute),
          // Keep the planned number of buffers available for batched completions.
          packets(budget.packets), input(size_t(count) * frames) {}
    ~Stream() {
        if (device) {
            waveOutReset(device);
            for (auto& p : packets)
                if (p.header.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(device, &p.header, sizeof p.header);
            waveOutClose(device);
        }
        if (event) CloseHandle(event);
    }
    bool write_device(Packet& packet,uint32_t frames,bool direct_audible=false) {
        packet.header.dwBufferLength=DWORD(size_t(frames)*channels*sizeof(int16_t));
        // A muted tone probe must not even open the Windows speaker. Keep
        // the normal queue and backpressure, retiring packets in real time.
        if (test_clock) {
            tail = std::max(tail, Clock::now()) + std::chrono::nanoseconds(uint64_t(frames) * 1000000000 / rate);
            packet.due = tail;
        } else if (waveOutWrite(device,&packet.header,sizeof packet.header)!=MMSYSERR_NOERROR) return false;
        // Like non_silent_frames, measure the source before muting. Timestamp
        // driver acceptance, not a partial buffer or a failed write.
        if (!heard && (direct_audible || (&packet == filling && filling_audible))) {
            heard = true;
            LARGE_INTEGER ticks{}, rate{};
            QueryPerformanceCounter(&ticks);
            QueryPerformanceFrequency(&rate);
            std::fprintf(stderr, "[audio-first] audible_qpc_us=%lld\n",
                         static_cast<long long>(ticks.QuadPart / rate.QuadPart * 1000000 +
                                                ticks.QuadPart % rate.QuadPart * 1000000 / rate.QuadPart));
        }
        return true;
    }
    void collect(std::atomic<uint64_t>& played) {
        const auto now = test_clock ? Clock::now() : Clock::time_point{};
        for (auto& p : packets) {
            if (p.queued && (test_clock ? p.due <= now : (p.header.dwFlags & WHDR_DONE) != 0)) {
                played += p.header.dwBufferLength / (channels * sizeof(int16_t));
                p.queued = false;
            }
        }
    }
};

uint64_t AudioOutput::open(uint64_t rate, uint64_t channels, uint64_t block_frames, bool muted, uint32_t queue_ms,
                           uint32_t silence_ms) {
    if (channels != 1 && channels != 2) return 0;
    const auto budget = audio_queue_budget::checked(rate, block_frames, queue_ms, silence_ms);
    if (!budget) return 0;
    auto s = std::make_shared<Stream>(uint32_t(rate), uint32_t(channels), uint32_t(block_frames), muted, *budget);
    s->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!s->event) return 0;
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM, WORD(channels), DWORD(rate), DWORD(rate * channels * 2),
                     WORD(channels * 2), 16, 0};
    const auto status = test_clock ? MMSYSERR_NOERROR : waveOutOpen(&s->device, WAVE_MAPPER, &fmt, DWORD_PTR(s->event), 0, CALLBACK_EVENT);
    if (status != MMSYSERR_NOERROR) {
        std::fprintf(stderr, "[audio] waveOutOpen failed (%u) at %llu Hz\n", status, rate);
        return 0;
    }
    for (auto& p : s->packets) {
        p.pcm.resize(s->input.size());
        p.header.lpData = reinterpret_cast<char*>(p.pcm.data());
        p.header.dwBufferLength = DWORD(p.pcm.size() * sizeof(int16_t));
        if (!test_clock && waveOutPrepareHeader(s->device, &p.header, sizeof p.header) != MMSYSERR_NOERROR) return 0;
    }
    std::lock_guard lock(mutex_);
    const auto id = next_id_++;
    std::fprintf(stderr, "[audio] opened %s output at %llu Hz, %llu channel(s), %llu frames, %zu buffers%s\n",
                 test_clock ? "test clock" : "Windows", rate, channels, block_frames, s->packets.size(), muted ? " (muted)" : "");
    streams_.emplace(id, std::move(s));
    return id;
}

bool AudioOutput::write(uint64_t id, GuestMemory& memory, uint64_t address, uint64_t frames,
                        const std::atomic<bool>& exiting) {
    std::shared_ptr<Stream> s;
    {
        std::lock_guard lock(mutex_);
        auto it = streams_.find(id);
        if (it == streams_.end()) return false;
        s = it->second;
    }
    std::lock_guard lock(s->writer);
    if (!frames || frames > s->capacity) return false;
    const auto stopped = [&] { return s->closing || exiting; };
    while (!stopped()) {
        s->collect(played_frames);
        // Direct-only streams do not prefill. If this stream already began
        // priming, don't let a direct writer take one of the missing slots.
        if (s->priming.pending()) {
            bool refilling=s->started && !audio_packet_detail::has_output(std::span(s->packets));
            if (!s->priming.finish(std::span(s->packets),s->capacity,s->silence,
                    [&](Stream::Packet& packet,uint32_t count) {
                        if (stopped() || !s->write_device(packet,count)) return false;
                        if (refilling) ++empty_queue_refills;
                        refilling=false;
                        return true;
                    })) return false;
        }
        auto* it = audio_direct_slot::first_free(std::span(s->packets), s->filling);
        if (!it) {
            if (WaitForSingleObject(s->event, test_clock ? 1 : 30) == WAIT_FAILED) return false;
            continue;
        }
        const bool drained = s->started && std::none_of(s->packets.begin(), s->packets.end(),
                                                       [](const auto& packet) { return packet.queued; });
        const auto count = size_t(frames) * s->channels;
        uint64_t audible=0;
        if (!audio_write_gate::submit(stopped,[&] {
            if (!memory.read(address, s->input.data(), count * sizeof(float)))
                throw std::invalid_argument("unreadable output samples");
            audible=audio_pcm16(s->input.data(),it->pcm.data(),size_t(frames),s->channels,s->muted||silenced);
        },[&] {
            return s->write_device(*it,uint32_t(frames),audible != 0);
        })) return false;
        it->queued = true;
        const auto now = std::chrono::steady_clock::now();
        if (!s->started) s->sample_start = now;
        s->sample_frames += frames;
        const double seconds = std::chrono::duration<double>(now - s->sample_start).count();
        if (seconds >= 10) {
            std::fprintf(stderr, "[audio] %.2f s of samples submitted in %.2f s\n",
                         double(s->sample_frames) / s->rate, seconds);
            s->sample_start = now;
            s->sample_frames = 0;
        }
        s->started = true;
        if (drained) ++empty_queue_refills;
        submitted_frames += frames;
        non_silent_frames += audible;
        return true;
    }
    return false;
}

uint64_t AudioOutput::submit(uint64_t id, const float* samples, uint64_t frames) {
    std::shared_ptr<Stream> s;
    {
        std::lock_guard lock(mutex_);
        auto it = streams_.find(id);
        if (it == streams_.end()) return 0;
        s = it->second;
    }
    std::lock_guard lock(s->writer);
    if (s->closing) return 0;
    s->collect(played_frames);
    const auto result=audio_packet_detail::submit(std::span(s->packets),s->capacity,s->channels,s->muted||silenced,
        s->silence,s->priming,s->started,s->filling,s->filled,samples,frames,[&](Stream::Packet& packet,uint32_t count) {
            return s->write_device(packet,count);
        },[&] { s->collect(played_frames); },&s->filling_audible);
    if (result.refilled) ++empty_queue_refills;
    submitted_frames+=result.accepted;
    non_silent_frames+=result.audible;
    dropped_frames+=result.dropped;
    return result.accepted;
}

bool AudioOutput::prime(uint64_t id) {
    std::shared_ptr<Stream> s;
    {
        std::lock_guard lock(mutex_);
        auto it = streams_.find(id);
        if (it == streams_.end()) return false;
        s = it->second;
    }
    std::lock_guard lock(s->writer);
    if (s->closing) return false;
    s->collect(played_frames);
    // Explicit priming is not counted as a refill, even when resumed.
    return audio_packet_detail::prime_if_idle(std::span(s->packets),s->capacity,s->silence,
        s->priming,s->filling,[&](Stream::Packet& packet,uint32_t count) {
            return s->write_device(packet,count);
        });
}

std::shared_ptr<AudioOutput::Stream> AudioOutput::take_stream(uint64_t id) {
    std::shared_ptr<Stream> s;
    {
        std::lock_guard lock(mutex_);
        auto it = streams_.find(id);
        if (it == streams_.end()) return {};
        s = std::move(it->second);
        streams_.erase(it);
    }
    s->closing = true;
    SetEvent(s->event);
    return s;
}

bool AudioOutput::close(uint64_t id) {
    auto s=take_stream(id);
    if (!s) return false;
    std::lock_guard lock(s->writer);
    s->collect(played_frames);
    return true;
}

void AudioOutput::cancel_finish_locked() {
    if (!finishing_.joinable()) return;
    finishing_.request_stop();
    finishing_.join();
}
void AudioOutput::cancel_finish() {
    std::lock_guard lock(finish_mutex_);
    cancel_finish_locked();
}

bool AudioOutput::finish(uint64_t id) {
    auto s=take_stream(id);
    if (!s) return false;
    std::lock_guard lock(finish_mutex_);
    cancel_finish_locked();
    try {
        finishing_=std::jthread([this,s](std::stop_token stop) {
            namespace drain=audio_drain_detail;
            using Clock=std::chrono::steady_clock;
            // IOCore has a bounded 320 ms queue. Never hold guest/IPC locks
            // while waiting for driver completions, or wait on a stuck driver.
            std::stop_callback wake(stop,[handle=s->event]{SetEvent(handle);});
            std::lock_guard writer(s->writer);
            const auto deadline=Clock::now()+std::chrono::milliseconds(750);
            const auto outcome=drain::run(std::span(s->packets),s->filling,s->filled,
                [&](Stream::Packet& packet,uint32_t count){return s->write_device(packet,count);},
                [&]{s->collect(played_frames);},[&]{return stop.stop_requested();},[&] {
                    const auto remaining=deadline-Clock::now();
                    if (remaining<=Clock::duration::zero()) return drain::Notice::Timeout;
                    const auto ms=std::chrono::ceil<std::chrono::milliseconds>(remaining);
                    switch (WaitForSingleObject(s->event,test_clock ? 1 : DWORD(ms.count()))) {
                    case WAIT_OBJECT_0: return drain::Notice::Signal;
                    case WAIT_TIMEOUT: return test_clock ? drain::Notice::Signal : drain::Notice::Timeout;
                    default: return drain::Notice::Failed;
                    }
                });
            switch (outcome) {
            case drain::Outcome::TailRefused: std::fputs("[audio] output refused the final PCM packet\n",stderr); break;
            case drain::Outcome::TimedOut: std::fputs("[audio] output drain timed out\n",stderr); break;
            case drain::Outcome::WaitFailed: std::fputs("[audio] output drain wait failed\n",stderr); break;
            default: break;
            }
        });
        return true;
    } catch (const std::system_error&) {
        std::fputs("[audio] could not start final output drain\n",stderr);
    } catch (const std::bad_alloc&) {
        std::fputs("[audio] could not allocate final output drain\n",stderr);
    }
    // Scheduling failed: collect real completions, then use the old reset
    // path. Do not let a host worker allocation failure fault the guest.
    std::lock_guard writer(s->writer);
    s->collect(played_frames);
    return false;
}
}
