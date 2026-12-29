#include "ioaudio2.h"
#include "audio_cycle_timeline.h"

#include "shared_cache.h"
#include "guest_memory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace ipa {
namespace {

constexpr int32_t kIOReturnBadArgument = int32_t(0xe00002c2u), kIOReturnExclusiveAccess = int32_t(0xe00002c5u),
                  kIOReturnNoMemory = int32_t(0xe00002bdu), kIOReturnNotOpen = int32_t(0xe00002cdu),
                  kIOReturnNotReady = int32_t(0xe00002d8u), kIOReturnNoResources = int32_t(0xe00002beu);
// xnu-10002.81.5 iokit/IOKit/IOReturn.h: a registered device whose
// hardware is offline. The Hawking input has a format but no source.
constexpr int32_t kIOReturnOffline = int32_t(0xe00002d7u);
constexpr uint64_t kStatusSize = 0x4000; // one guest page

using audio_clock_detail::EngineStatus;

// CoreAudioBaseTypes.h, as numbers: no Apple header is part of this tree.
constexpr uint32_t kLinearPCM = 0x6c70636d;      // 'lpcm'
constexpr uint32_t kFloatPacked = 0x1 | 0x8;     // kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked
constexpr uint32_t kTerminalSpeaker = 0x73706b72; // 'spkr'

CfValue fixed_rate(uint32_t hz) { return CfValue::number(int64_t(uint64_t(hz) << 32)); }

CfValue format(const IOAudio2Device::Shape& shape, bool range) {
    const uint32_t bytes = shape.channels * uint32_t(sizeof(float));
    auto f = CfValue::dictionary();
    f.set("sample rate", fixed_rate(shape.rate));
    if (range) {
        f.set("min sample rate", fixed_rate(shape.rate));
        f.set("max sample rate", fixed_rate(shape.rate));
    }
    f.set("format ID", CfValue::number(kLinearPCM));
    f.set("format flags", CfValue::number(kFloatPacked));
    f.set("bytes per packet", CfValue::number(bytes));
    f.set("frames per packet", CfValue::number(1));
    f.set("bytes per frame", CfValue::number(bytes));
    f.set("channels per frame", CfValue::number(shape.channels));
    f.set("bits per channel", CfValue::number(32));
    return f;
}

} // namespace

IOAudio2Device::IOAudio2Device(Shape shape) : shape_(std::move(shape)) {}

IOAudio2Device::~IOAudio2Device() {
    std::unique_lock lock(mutex_);
    stop_locked(lock,StopMode::Cancel);
}

CfValue IOAudio2Device::properties() const {
    auto stream = CfValue::dictionary();
    stream.set("stream ID", CfValue::number(kStream));
    stream.set("starting channel", CfValue::number(1));
    // AudioHardwareBase.h: the speaker, or kAudioStreamTerminalTypeUnknown.
    stream.set("terminal type", CfValue::number(shape_.input ? 0 : kTerminalSpeaker));
    stream.set("current format", format(shape_, false));
    stream.set("available formats", CfValue::array({format(shape_, true)}));

    auto p = CfValue::dictionary();
    p.set("IOClass", CfValue::text("IOAudio2Device"));
    p.set("device UID", CfValue::text(shape_.uid));
    p.set("device name", CfValue::text(shape_.name));
    p.set("device manufacturer", CfValue::text("Apple Inc."));
    p.set("sample rate", fixed_rate(shape_.rate));
    // 21D61 AppleEmbeddedAudio reads the I2S clock-domain as a 32-bit
    // word (0xfffffff028b045c4); AppleARMIISAudio publishes it here
    // (0xfffffff02868e738). CoreAudio 0x1b8e3a650, VirtualAudio 0x1b7574.
    if (shape_.clock_domain) p.set("clock domain", CfValue::number(shape_.clock_domain));
    p.set("io buffer frame size", CfValue::number(ring_frames()));
    p.set("input latency", CfValue::number(0));
    p.set("output latency", CfValue::number(0));
    p.set("input safety offset", CfValue::number(0));
    p.set("output safety offset", CfValue::number(0));
    p.set("wants input trap", CfValue::flag(microphone()));
    p.set("wants output trap", CfValue::flag(!shape_.input));
    p.set("supports prewarming", CfValue::flag(false));
    p.set("input streams", shape_.input ? CfValue::array({stream}) : CfValue::array());
    p.set("output streams", shape_.input ? CfValue::array() : CfValue::array({stream}));
    auto controls = CfValue::array();
    if (microphone()) {
        // HALS_IOA2Device::_UpdateControls (21D61 CoreAudio 0x1b8e5aa08)
        // and HALS_IOA2Control (0x1b8ffade4, 0x1b8ffb140). VirtualAudio
        // 0x1e6bec..0x1e6f24 queries 'ssc#' on 'inpt', then requires an
        // internal source (0x44b91c) before it creates the built-in port.
        // D84AP /arm-io/spi3/audio-codec has imic, smic, fmic and
        // lmic, fixed-input-data-selector. Mirror the mono endpoint
        // on the four logical channels. There is no spatial information.
        auto selected = CfValue::array(), sources = CfValue::array();
        for (const auto mic : {0x696d6963, 0x736d6963, 0x666d6963, 0x6c6d6963}) {
            auto source = CfValue::dictionary();
            source.set("value", CfValue::number(mic));
            source.set("name", CfValue::text("Built-in Microphone"));
            selected.items.push_back(CfValue::number(mic));
            sources.items.push_back(std::move(source));
        }
        auto selector = CfValue::dictionary();
        selector.set("control ID", CfValue::number(2)); // local, distinct from kStream
        selector.set("base class", CfValue::number(0x736c6374)); // 'slct', AudioHardwareBase.h
        selector.set("class", CfValue::number(0x64737263)); // 'dsrc'
        selector.set("scope", CfValue::number(0x696e7074)); // 'inpt'
        selector.set("element", CfValue::number(0)); // main
        selector.set("read only", CfValue::flag(true));
        selector.set("multi-selector", CfValue::flag(true)); // 0x1b8ffcb54
        selector.set("value", std::move(selected));
        selector.set("selectors", std::move(sources));
        controls.items.push_back(std::move(selector));
        // VirtualAudio 0x1e76e0..0x1e77a4 reads 'MCCs' to replace its
        // two-channel default. RoutingHandler_Record_N51.cpp:194
        // (0x3a8f9c) rejects a route needing more than that maximum.
        // CoreAudio 0x1b8e63ebc, 0x1b8c87460 and 0x1b8e6257c.
        auto info = CfValue::dictionary();
        info.set("property selector", CfValue::number(0x4d434373)); // 'MCCs'
        info.set("property scope", CfValue::number(0x676c6f62)); // 'glob'
        info.set("property element", CfValue::number(0));
        info.set("registry key", CfValue::text("channel counts"));
        p.set("custom property info", CfValue::array({info}));
        auto counts = CfValue::dictionary();
        counts.set("MaxInputChannelCount", CfValue::number(shape_.channels));
        p.set("channel counts", std::move(counts));
    }
    p.set("controls", std::move(controls));
    std::lock_guard lock(mutex_);
    if (exclusive_owner_) p.set("exclusive access owner", CfValue::number(*exclusive_owner_));
    return p;
}

bool IOAudio2Device::set_property(const std::string& key, const CfValue& value) {
    if (key != "exclusive access owner" || value.type != CfValue::Type::Integer) return false;
    std::lock_guard lock(mutex_);
    exclusive_owner_ = value.integer;
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s exclusive access owner %lld\n", shape_.uid.c_str(),
                             static_cast<long long>(value.integer));
    return true;
}

std::string IOAudio2Device::report() const {
    std::string uid;
    for (const char c : shape_.uid) // the UIDs here are plain names
        if (c != '"' && c != '\\' && static_cast<unsigned char>(c) >= 0x20) uid += c;
    return "{\"uid\": \"" + uid + "\", \"input\": " + (shape_.input ? "true" : "false") +
           ", \"delivered_frames\": " + std::to_string(delivered_frames.load()) +
           ", \"non_silent_frames\": " + std::to_string(non_silent_frames.load()) +
           ", \"rising_crossings\": " + std::to_string(rising_crossings.load()) +
           ", \"discontinuities\": " + std::to_string(discontinuities.load()) +
           ", \"late_frames\": " + std::to_string(late_frames.load()) +
           ", \"peak_millionths\": " + std::to_string(peak_millionths.load()) +
           ", \"host_submitted_frames\": " + std::to_string(output.submitted_frames.load()) +
           ", \"host_played_frames\": " + std::to_string(output.played_frames.load()) +
           ", \"host_dropped_frames\": " + std::to_string(output.dropped_frames.load()) +
           ", \"host_empty_queue_refills\": " + std::to_string(output.empty_queue_refills.load()) +
           ", \"first_cycle_sample_time\": " + std::to_string(first_cycle_sample_time.load()) +
           ", \"first_cycle_delay_ms\": " + std::to_string(first_cycle_delay_ticks.load() / 24000) + "}";
}

int32_t IOAudio2Device::open(uint32_t pid, bool mute, bool trace) {
    std::lock_guard lock(mutex_);
    if (owner_) return kIOReturnExclusiveAccess;
    owner_ = pid;
    mute_ = mute;
    trace_ = trace;
    return 0;
}

void IOAudio2Device::close(GuestMemory& memory) {
    std::unique_lock lock(mutex_);
    stop_locked(lock,StopMode::Cancel);
    if (status_.address) unmap_shared_region(memory, status_);
    if (buffer_.address) unmap_shared_region(memory, buffer_);
    status_ = {};
    buffer_ = {};
    owner_ = 0;
}

int32_t IOAudio2Device::map_memory(GuestMemory& memory, uint32_t type, uint32_t options, uint64_t& address,
                                   uint64_t& size, std::string& unsupported) {
    std::lock_guard lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    // IOUserClient.cpp is_io_connect_map_memory_into_task: without
    // kIOMapAnywhere the mapping goes to the caller's address.
    if (options != 1) {
        unsupported = "IOAudio2Device map options " + std::to_string(options);
        return 0;
    }
    SharedRegion* region = nullptr;
    uint64_t bytes = 0;
    const char* tag = nullptr;
    if (type == 0) region = &status_, bytes = kStatusSize, tag = "ioaudio2:status";
    else if (type == 0x10000000u + kStream)
        region = &buffer_, bytes = uint64_t(ring_frames()) * bytes_per_frame(), tag = "ioaudio2:stream";
    else {
        unsupported = "IOAudio2Device memory type " + std::to_string(type);
        return 0;
    }
    // IOMemoryDescriptor::makeMapping without kIOMapUnique: a mapping of
    // the same memory with the same options in the same task is the one
    // IOMemoryMap again (IOMemoryMap::copyCompatible), which the user client
    // keeps once in its set of mappings. The HAL does map the stream buffer
    // again after a configuration change.
    if (region->address) {
        address = region->address;
        size = bytes;
        return 0;
    }
    if (!map_shared_region(memory, bytes, tag, *region)) return kIOReturnNoMemory;
    if (region == &status_) std::construct_at(reinterpret_cast<EngineStatus*>(status_.host));
    address = region->address;
    size = bytes;
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s mapped %s at 0x%llx (%llu bytes)\n", shape_.uid.c_str(), tag,
                             static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes));
    return 0;
}

// IOUserClient.cpp is_io_connect_unmap_memory_from_task: the mapping of that
// memory type at that address leaves the user client's set and, with the
// set's reference its last, goes away however many times it was asked for;
// kIOReturnBadArgument without one.
int32_t IOAudio2Device::unmap_memory(GuestMemory& memory, uint32_t type, uint64_t address, std::string& unsupported) {
    std::lock_guard lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    SharedRegion* region = type == 0 ? &status_ : type == 0x10000000u + kStream ? &buffer_ : nullptr;
    if (!region || !region->address || region->address != address) return kIOReturnBadArgument;
    if (running_) {
        unsupported = "IOAudio2Device " + shape_.uid + " memory unmapped while its IO runs";
        return 0;
    }
    unmap_shared_region(memory, *region);
    *region = {};
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s unmapped memory type 0x%x\n", shape_.uid.c_str(), type);
    return 0;
}

int32_t IOAudio2Device::perform_config_change(const uint8_t* notification, std::string& unsupported) {
    std::lock_guard lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    if (std::any_of(notification, notification + 32, [](uint8_t b) { return b != 0; })) {
        unsupported = "IOAudio2Device " + shape_.uid + " configuration change with a notification it did not send";
        return 0;
    }
    if (running_) {
        unsupported = "IOAudio2Device " + shape_.uid + " configuration change while its IO runs";
        return 0;
    }
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s configuration change (none of the driver's)\n", shape_.uid.c_str());
    return 0;
}

int32_t IOAudio2Device::start(std::string& unsupported) {
    std::unique_lock lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    if (running_) return 0;
    if (!status_.host || !buffer_.host) return kIOReturnNotReady;
    // 21D61 HALS_IOA2Engine2::_TellHardwareToStart, selector 0.
    // Reject before starting the clock or publishing a new timeline.
    if (shape_.input) {
        if (!microphone()) return kIOReturnOffline;
    } else if (!output_stream_) {
        // A new run must not overlap an older draining stream.
        output.cancel_finish();
        // 10 ms buffers: the HAL's cycles are gathered into them. A cycle
        // brings about two at once and WinMM gives finished ones back in
        // batches. The stream starts with the default 80 ms of silence, and
        // reserve 240 ms more. A pair of 4096-frame HAL cycles can run
        // 171 ms ahead (WebKit), plus WinMM header return granularity.
        // Extra capacity does not add silence or delay the first write.
        output_stream_ = output.open(kRate, kChannels, kRate / 100, mute_, kQueueMs, kPrimeMs);
        if (!output_stream_) {
            unsupported = "IOAudio2Device: the host has no audio output at 48000 Hz";
            return 0;
        }
    }
    // The engine's clock starts below: let the host play from now as well,
    // so that the first cycle's delay does not add to the queue.
    if (output_stream_) output.prime(output_stream_);
    using audio_clock_detail::Steady;
    const auto before = Steady::now();
    const auto host_ticks = mach_ticks();
    const auto after = Steady::now();
    const audio_clock_detail::Epoch epoch{host_ticks, before + (after - before) / 2};
    auto& status = *reinterpret_cast<EngineStatus*>(status_.host);
    const auto launch = audio_clock_detail::try_start_locked(
        status, clock_epoch_, running_, epoch,
        [this] { clock_ = std::thread([this] { run_clock(); }); },
        [this]() noexcept { next_sample_time_.reset(); last_left_ = 0; });
    if (launch != audio_clock_detail::LaunchResult::Started) {
        if (output_stream_) output.close(output_stream_);
        output_stream_ = 0;
        return launch == audio_clock_detail::LaunchResult::NoMemory ? kIOReturnNoMemory : kIOReturnNoResources;
    }
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s started\n", shape_.uid.c_str());
    return 0;
}

void IOAudio2Device::stop_locked(std::unique_lock<std::mutex>& lock,StopMode mode) {
    if (mode==StopMode::Cancel) output.cancel_finish();
    if (!running_) return;
    running_ = false;
    if (const auto capture = std::exchange(capture_, nullptr)) capture->close();
    if (microphone() && buffer_.host)
        std::memset(buffer_.host, 0, size_t(ring_frames()) * bytes_per_frame());
    wake_.notify_all();
    auto thread = std::move(clock_);
    lock.unlock();
    if (thread.joinable()) thread.join();
    lock.lock();
    if (output_stream_) {
        if (mode==StopMode::Drain) output.finish(output_stream_);
        else output.close(output_stream_);
    }
    output_stream_ = 0;
    cycle_samples_.reset();
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s stopped: %llu frames delivered, %llu not silent, %llu dropped\n",
                             shape_.uid.c_str(), static_cast<unsigned long long>(delivered_frames.load()),
                             static_cast<unsigned long long>(non_silent_frames.load()),
                             static_cast<unsigned long long>(output.dropped_frames.load()));
}

int32_t IOAudio2Device::stop() {
    std::unique_lock lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    stop_locked(lock,StopMode::Drain);
    return 0;
}

// The device's clock: a zero time stamp when IO starts and one each time the
// ring wraps. The engine runs at exactly kRate against mach_absolute_time
// (24 MHz), so each stamp is the start plus a whole number of ring periods;
// the thread only has to publish it near that time. The HAL hands the three
// words out as its GetZeroTimeStamp (21D61 CoreAudio HALS_IOA2Engine2,
// 0x1b903bdd4): the seed names the time line and changes only when a new one
// begins, here at each start. A change makes the HAL place its next cycle
// by the time of day again, which skips frames. The sample and host times
// are not written atomically as a pair: a reader whose two reads both fall
// between the two stores takes a mixed stamp, as with any unlocked update.
void IOAudio2Device::run_clock() {
    std::unique_lock lock(mutex_);
    auto status = [this]() -> EngineStatus& { return *reinterpret_cast<EngineStatus*>(status_.host); };
    auto wait = [&](auto deadline) { return wake_.wait_until(lock, deadline, [this] { return !running_; }); };
    if (microphone())
        audio_clock_detail::run_wraps_locked<kInputFrames,kRate>(running_, clock_epoch_, status, wait);
    else
        audio_clock_detail::run_wraps_locked<kRingFrames,kRate>(running_, clock_epoch_, status, wait);
}

int32_t IOAudio2Device::set_stream_active(uint64_t stream, uint64_t active, std::string& unsupported) {
    std::lock_guard lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    if (stream != kStream) return kIOReturnBadArgument;
    if (running_ && bool(active) != stream_active_) {
        unsupported = "IOAudio2Device stream activation while running";
        return 0;
    }
    stream_active_ = active != 0;
    return 0;
}

int32_t IOAudio2Device::do_io(uint64_t input, uint64_t frames, uint64_t sample_time, uint64_t host_time,
                              std::string&) {
    std::lock_guard lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    if (shape_.input && !microphone()) return kIOReturnOffline;
    if (input != uint64_t(shape_.input)) return kIOReturnBadArgument;
    if (!running_ || !buffer_.host) return kIOReturnNotReady;
    if (!frames || frames > ring_frames()) return kIOReturnBadArgument;
    if (!stream_active_) return 0;
    if (shape_.input) {
        // Not in start(): the App can be allowed to listen while its audio session already runs. Without an input the
        // ring has the zeros of stop_locked().
        if (!capture_) capture_ = shape_.record();
        if (capture_ && !capture_->read(buffer_.host, ring_frames(), shape_.channels, sample_time, uint32_t(frames)))
            capture_.reset(); // retired by a power transition or by the App leaving
        if (capture_) late_frames += capture_->late_frames.exchange(0);
        delivered_frames += frames;
        return 0;
    }
    // HALS_IOA2Engine2::_WriteToStream_Write put this cycle at its sample
    // time modulo the ring size, in two pieces when it crosses the end.
    const auto samples=cycle_samples_.read(buffer_.host,sample_time,size_t(frames));
    static_assert(kChannels==2);
    const auto boundary=audio_cycle_timeline::classify(next_sample_time_,sample_time);
    const auto levels=audio_cycle_timeline::measure(boundary,samples,last_left_);
    last_left_=levels.last_left;
    const auto audible=levels.non_silent, rising=levels.rising;
    if (boundary==audio_cycle_timeline::Boundary::Gap) {
        ++discontinuities;
        if (trace_) std::fprintf(stderr, "[ioaudio2] %s cycle at %llu (%llu frames) after one that ended at %llu, host time %llu, now %llu\n",
                                 shape_.uid.c_str(), static_cast<unsigned long long>(sample_time),
                                 static_cast<unsigned long long>(frames), static_cast<unsigned long long>(*next_sample_time_),
                                 static_cast<unsigned long long>(host_time), static_cast<unsigned long long>(mach_ticks()));
    } else if (boundary==audio_cycle_timeline::Boundary::First) {
        first_cycle_sample_time = sample_time;
        const uint64_t now = mach_ticks();
        first_cycle_delay_ticks = audio_clock_detail::elapsed_ticks(clock_epoch_, now);
        if (trace_) std::fprintf(stderr, "[ioaudio2] %s first cycle at %llu (%llu frames), host time %llu, now %llu\n", shape_.uid.c_str(),
                     static_cast<unsigned long long>(sample_time), static_cast<unsigned long long>(frames),
                     static_cast<unsigned long long>(host_time), static_cast<unsigned long long>(mach_ticks()));
    }
    next_sample_time_=audio_cycle_timeline::following(sample_time,frames);
    delivered_frames += frames;
    non_silent_frames += audible;
    rising_crossings += rising;
    const auto millionths = levels.peak_millionths;
    if (millionths > peak_millionths.load(std::memory_order_relaxed)) peak_millionths = millionths; // under mutex_
    output.submit(output_stream_, samples.data(), frames);
    // Opt-in timing/level metadata only. The HAL gives us a cycle's
    // sample and host time in DoIO, while mach_ticks measures arrival.
    // Keep floating-point tails separate from significant audio cycles.
    static const bool trace_cycles = [] {
        const char* value = std::getenv("IPA_TRACE_AUDIO_CYCLES");
        return value && std::strcmp(value, "1") == 0;
    }();
    if (trace_cycles) {
        std::fprintf(stderr, "[audio-cycle] uid=%s sample=%llu ticks=%llu now=%llu frames=%llu nonzero=%llu "
                             "rising=%llu peak_ppm=%llu dropped=%llu refills=%llu\n", shape_.uid.c_str(),
                     (unsigned long long)sample_time, (unsigned long long)host_time,
                     (unsigned long long)mach_ticks(), (unsigned long long)frames,
                     (unsigned long long)audible, (unsigned long long)rising, (unsigned long long)millionths,
                     (unsigned long long)output.dropped_frames.load(), (unsigned long long)output.empty_queue_refills.load());
    }
    return 0;
}

} // namespace ipa
