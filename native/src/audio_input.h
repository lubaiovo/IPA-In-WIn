#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace ipa {

// A bounded mono FIFO between the endpoint's packets and the HAL's cycles.
// Only the thread serving the input trap touches the mapped buffer. Copying
// happens before the trap returns, including silence for any missing frames.
//
// Opening a recording endpoint takes as long as its driver likes, and the
// audio service must not wait for that with the device locked. So all of it
// happens on a thread of its own, which nobody waits for: until the endpoint
// runs, and when there is none, the service reads silence.
class AudioInput : public std::enable_shared_from_this<AudioInput> {
public:
    static constexpr uint32_t kRate = 48000;
    static constexpr uint32_t kCapacity = kRate / 5;
    static constexpr uint32_t kLate = kRate / 10, kEarly = kRate / 50;
    struct Source {
        virtual ~Source() = default;
        virtual long start(AudioInput&) = 0; // an HRESULT
        virtual bool poll(AudioInput&) = 0;
        virtual bool reroute() const { return false; }
    };
    using Factory = std::unique_ptr<Source> (*)();
    // On the thread of the input. The endpoint is open between `opened` and `closed`.
    struct Events {
        std::function<void()> opened, closed;
        std::function<void(long)> failed; // once, although it tries again
    };
    // Frames of silence read between two frames of the endpoint, because its packet was late.
    std::atomic<uint64_t> late_frames{0};

    static std::shared_ptr<AudioInput> open(Factory factory, Events events = {}) {
        auto input = std::make_shared<AudioInput>();
        try {
            std::thread([input, factory, events = std::move(events)] { input->run(factory, events); }).detach();
        } catch (const std::system_error&) {
            return {};
        }
        return input;
    }
    // Nothing is read from the endpoint any more, and its thread closes it at once.
    void close() {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        size_ = 0;
        samples_.fill(0);
        wake_.notify_one();
    }

    bool stopping() {
        std::lock_guard lock(mutex_);
        return stopping_;
    }

    // A silent WASAPI packet has a duration but no readable sample data.
    // On overrun discard the oldest frames to bound the recording delay.
    void packet(const uint8_t* data, uint32_t frames, bool discontinuity) {
        std::lock_guard lock(mutex_);
        if (stopping_) return;
        if (discontinuity) restart();
        if (frames > kCapacity) {
            if (data) data += size_t(frames - kCapacity) * sizeof(float);
            frames = kCapacity;
        }
        discard(std::max(size_ + frames, kCapacity) - kCapacity);
        for (uint32_t i = 0; i < frames; ++i) {
            float value = 0;
            if (data) std::memcpy(&value, data + i * sizeof(float), sizeof(float));
            samples_[(first_ + size_++) % kCapacity] = value;
        }
    }

    bool read(uint8_t* ring, uint32_t capacity, uint32_t channels, uint64_t sample_time, uint32_t frames) {
        std::lock_guard lock(mutex_);
        if (stopping_) {
            std::memset(ring, 0, size_t(capacity) * channels * sizeof(float));
            return false;
        }
        // The endpoint's clock is not the device's: what gathers over the minutes would become a delay.
        if (size_ > frames + kLate) discard(size_ - frames - kEarly);
        // Packets come every 10 ms or so and are fetched by a thread that sleeps. Begin with as much in hand as after a
        // discard: a recording that reads each packet as it comes has silence in it whenever one is late.
        if (!ready_) ready_ = size_ >= std::min(frames + kEarly, kCapacity);
        auto offset = uint32_t(sample_time % capacity);
        for (uint32_t i = 0; i < frames; ++i) {
            float value = 0;
            if (ready_ && size_) {
                value = samples_[first_];
                discard(1);
                late_frames += std::exchange(silent_, 0);
                heard_ = true;
            } else if (heard_) ++silent_;
            for (uint32_t j = 0; j < channels; ++j)
                std::memcpy(ring + (size_t(offset) * channels + j) * sizeof(float), &value, sizeof(float));
            if (++offset == capacity) offset = 0;
        }
        return true;
    }

private:
    void restart() {
        size_ = 0;
        silent_ = 0;
        heard_ = ready_ = false;
    }
    void discard(uint32_t frames) {
        first_ = (first_ + frames) % kCapacity;
        size_ -= frames;
    }
    bool stops(std::chrono::milliseconds after) {
        std::unique_lock lock(mutex_);
        return wake_.wait_for(lock, after, [&] { return stopping_; });
    }
    // The COM objects live entirely on this thread. An endpoint that is
    // missing, or goes away, may come back: a headset that is plugged in.
    void run(Factory factory, const Events& events) {
        bool told = false;
        for (std::chrono::milliseconds pause{0}; !stops(pause);) {
            pause = std::chrono::seconds(1);
            long error = -1;
            {
                std::unique_ptr<Source> source;
                try {
                    source = factory();
                    if (source) error = source->start(*this);
                } catch (const std::bad_alloc&) {}
                if (stopping()) return;
                if (!error) {
                    if (events.opened) events.opened();
                    while (!stops(std::chrono::milliseconds(5)) && !source->reroute() && source->poll(*this)) {}
                    // A replacement is available now. Keep the normal
                    // retry interval if opening the new endpoint fails.
                    if (source->reroute()) pause = std::chrono::milliseconds(0);
                    // Retire unread samples before Stop or a reconnect can
                    // block. The next endpoint has a different time line.
                    std::lock_guard lock(mutex_);
                    restart();
                    samples_.fill(0);
                }
            }
            if (!error) {
                if (events.closed) events.closed();
            } else if (!std::exchange(told, true) && events.failed) events.failed(error);
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::array<float, kCapacity> samples_{};
    uint32_t first_ = 0, size_ = 0;
    uint64_t silent_ = 0;
    bool heard_ = false, ready_ = false;
};

std::unique_ptr<AudioInput::Source> default_microphone(); // of the PC
std::unique_ptr<AudioInput::Source> tone_source();        // tests: 1 kHz, and nothing of the PC is opened

} // namespace ipa
