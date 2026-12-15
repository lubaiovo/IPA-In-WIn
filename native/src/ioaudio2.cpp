#include "ioaudio2.h"

#include "cpu.h"
#include "guest_memory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace ipa {
namespace {

constexpr int32_t kIOReturnBadArgument = int32_t(0xe00002c2u), kIOReturnExclusiveAccess = int32_t(0xe00002c5u),
                  kIOReturnNoMemory = int32_t(0xe00002bdu), kIOReturnNotOpen = int32_t(0xe00002cdu),
                  kIOReturnNotReady = int32_t(0xe00002d8u);
constexpr uint64_t kStatusSize = 0x4000; // one guest page

// IOAudio2EngineStatus as HALS_IOA2Engine2 reads and writes it.
struct EngineStatus {
    std::atomic<uint64_t> sample_time, host_time, seed, hal_read, hal_written;
};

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
    stop_locked(lock);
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
    p.set("io buffer frame size", CfValue::number(kRingFrames));
    p.set("input latency", CfValue::number(0));
    p.set("output latency", CfValue::number(0));
    p.set("input safety offset", CfValue::number(0));
    p.set("output safety offset", CfValue::number(0));
    p.set("wants input trap", CfValue::flag(false));
    p.set("wants output trap", CfValue::flag(!shape_.input));
    p.set("supports prewarming", CfValue::flag(false));
    p.set("input streams", shape_.input ? CfValue::array({stream}) : CfValue::array());
    p.set("output streams", shape_.input ? CfValue::array() : CfValue::array({stream}));
    p.set("controls", CfValue::array());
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
           ", \"peak_millionths\": " + std::to_string(peak_millionths.load()) +
           ", \"host_submitted_frames\": " + std::to_string(output.submitted_frames.load()) +
           ", \"host_played_frames\": " + std::to_string(output.played_frames.load()) +
           ", \"host_dropped_frames\": " + std::to_string(output.dropped_frames.load()) +
           ", \"host_empty_queue_refills\": " + std::to_string(output.empty_queue_refills.load()) + "}";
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
    stop_locked(lock);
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
        region = &buffer_, bytes = uint64_t(kRingFrames) * bytes_per_frame(), tag = "ioaudio2:stream";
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
    if (shape_.input) {
        unsupported = "IOAudio2Device " + shape_.uid + ": capture is not implemented (the host has no source for it)";
        return 0;
    }
    if (!output_stream_) {
        // 10 ms buffers: the HAL's cycles are gathered into them. A cycle
        // brings about two at once and WinMM gives finished ones back in
        // batches, so the queue is twice the default: half of it is the
        // silence submit() starts with, the rest takes both.
        output_stream_ = output.open(kRate, kChannels, kRate / 100, mute_, 160);
        if (!output_stream_) {
            unsupported = "IOAudio2Device: the host has no audio output at 48000 Hz";
            return 0;
        }
    }
    running_ = true;
    next_sample_time_ = 0;
    last_left_ = 0;
    clock_ = std::thread([this] { run_clock(); });
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s started\n", shape_.uid.c_str());
    return 0;
}

void IOAudio2Device::stop_locked(std::unique_lock<std::mutex>& lock) {
    if (!running_) return;
    running_ = false;
    wake_.notify_all();
    auto thread = std::move(clock_);
    lock.unlock();
    if (thread.joinable()) thread.join();
    lock.lock();
    if (output_stream_) output.close(output_stream_);
    output_stream_ = 0;
    if (trace_) std::fprintf(stderr, "[ioaudio2] %s stopped: %llu frames delivered, %llu not silent, %llu dropped\n",
                             shape_.uid.c_str(), static_cast<unsigned long long>(delivered_frames.load()),
                             static_cast<unsigned long long>(non_silent_frames.load()),
                             static_cast<unsigned long long>(output.dropped_frames.load()));
}

int32_t IOAudio2Device::stop() {
    std::unique_lock lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    stop_locked(lock);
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
    auto* status = reinterpret_cast<EngineStatus*>(status_.host);
    constexpr uint64_t ticks_per_ring = uint64_t(kRingFrames) * 24000000 / kRate;
    static_assert(uint64_t(kRingFrames) * 24000000 % kRate == 0);
    const uint64_t start_ticks = Cpu::counter_ticks();
    const auto start = std::chrono::steady_clock::now();
    const auto period = std::chrono::nanoseconds(uint64_t(kRingFrames) * 1000000000 / kRate);
    std::unique_lock lock(mutex_);
    status->sample_time.store(0, std::memory_order_relaxed);
    status->host_time.store(start_ticks, std::memory_order_relaxed);
    status->seed.fetch_add(1, std::memory_order_release);
    for (uint64_t wraps = 0; running_; ++wraps) {
        status->sample_time.store(wraps * kRingFrames, std::memory_order_relaxed);
        status->host_time.store(start_ticks + wraps * ticks_per_ring, std::memory_order_release);
        wake_.wait_until(lock, start + period * (wraps + 1), [this] { return !running_; });
    }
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
                              std::string& unsupported) {
    std::lock_guard lock(mutex_);
    if (!owner_) return kIOReturnNotOpen;
    if (input || shape_.input) {
        unsupported = "IOAudio2Device " + shape_.uid + " input cycle";
        return 0;
    }
    if (!running_ || !buffer_.host) return kIOReturnNotReady;
    if (!frames || frames > kRingFrames) return kIOReturnBadArgument;
    if (!stream_active_) return 0;
    // HALS_IOA2Engine2::_WriteToStream_Write put this cycle at its sample
    // time modulo the ring size, in two pieces when it crosses the end.
    std::vector<float> samples(size_t(frames) * kChannels);
    const uint64_t at = sample_time % kRingFrames, first = std::min<uint64_t>(frames, kRingFrames - at);
    constexpr size_t kBytesPerFrame = kChannels * sizeof(float); // an output device has the host format
    std::memcpy(samples.data(), buffer_.host + at * kBytesPerFrame, size_t(first) * kBytesPerFrame);
    if (first < frames)
        std::memcpy(samples.data() + first * kChannels, buffer_.host, size_t(frames - first) * kBytesPerFrame);
    uint64_t audible = 0, rising = 0;
    float peak = 0;
    for (uint64_t f = 0; f < frames; ++f) {
        const float left = samples[f * kChannels], right = samples[f * kChannels + 1];
        audible += left != 0 || right != 0;
        rising += last_left_ < 0 && left >= 0;
        last_left_ = left;
        if (std::isfinite(left)) peak = std::max(peak, std::fabs(left));
        if (std::isfinite(right)) peak = std::max(peak, std::fabs(right));
    }
    if (next_sample_time_ && sample_time != next_sample_time_) {
        ++discontinuities;
        if (trace_) std::fprintf(stderr, "[ioaudio2] %s cycle at %llu (%llu frames) after one that ended at %llu, host time %llu, now %llu\n",
                                 shape_.uid.c_str(), static_cast<unsigned long long>(sample_time),
                                 static_cast<unsigned long long>(frames), static_cast<unsigned long long>(next_sample_time_),
                                 static_cast<unsigned long long>(host_time), static_cast<unsigned long long>(Cpu::counter_ticks()));
    } else if (trace_ && !next_sample_time_)
        std::fprintf(stderr, "[ioaudio2] %s first cycle at %llu (%llu frames), host time %llu, now %llu\n", shape_.uid.c_str(),
                     static_cast<unsigned long long>(sample_time), static_cast<unsigned long long>(frames),
                     static_cast<unsigned long long>(host_time), static_cast<unsigned long long>(Cpu::counter_ticks()));
    next_sample_time_ = sample_time + frames;
    delivered_frames += frames;
    non_silent_frames += audible;
    rising_crossings += rising;
    const auto millionths = uint64_t(std::min(peak, 1000.0f) * 1000000.0f);
    if (millionths > peak_millionths.load(std::memory_order_relaxed)) peak_millionths = millionths; // under mutex_
    output.submit(output_stream_, samples.data(), frames);
    return 0;
}

} // namespace ipa
