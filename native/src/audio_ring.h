#pragma once
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <stdexcept>

namespace ipa {
// Only the active cycle is copied; its span lasts until the next copy/reset.
// IOAudio2 supplies a single reader under the device mutex, and the submission
// path copies PCM synchronously rather than retaining the returned pointer.
template<std::size_t RingFrames,unsigned Channels>
class AudioRingScratch {
    static_assert(RingFrames>0 && std::has_single_bit(RingFrames) && (Channels==1 || Channels==2));
public:
    static void read_into(const uint8_t* ring,uint64_t sample_time,std::size_t frames,float* output) {
        if (!frames) return;
        if (!ring || !output || frames>RingFrames) throw std::invalid_argument("audio ring view");
        const auto at=std::size_t(sample_time%RingFrames), first=std::min(frames,RingFrames-at);
        constexpr std::size_t bytes=Channels*sizeof(float);
        std::memcpy(output,ring+at*bytes,first*bytes);
        if (first<frames) std::memcpy(output+first*Channels,ring,(frames-first)*bytes);
    }

    std::span<const float> read(const uint8_t* ring,uint64_t sample_time,std::size_t frames) {
        if (!frames) return {};
        if (!ring || frames>RingFrames) throw std::invalid_argument("audio ring view");
        if (frames>capacity_) {
            const auto capacity=std::bit_ceil(frames);
            buffer_=std::make_unique_for_overwrite<float[]>(capacity*Channels);
            capacity_=capacity;
        }
        read_into(ring,sample_time,frames,buffer_.get());
        return {buffer_.get(),frames*Channels};
    }

    std::size_t capacity() const noexcept { return capacity_; }
    void reset() noexcept { buffer_.reset(); capacity_=0; }

private:
    std::unique_ptr<float[]> buffer_;
    std::size_t capacity_=0;
};
} // namespace ipa
