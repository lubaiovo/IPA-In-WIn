#pragma once
#include <cstdint>
#include <vector>

namespace ipa {
// Packed, top-down BGRA. Timestamps are in 100 ns units on the host monotonic clock.
// A provider can copy these rows into a CVPixelBuffer or request the video-range NV12 planes.
struct CameraFrame {
    unsigned width = 0, height = 0;
    int64_t pts = 0, duration = 0;
    uint64_t number = 0;
    std::vector<uint8_t> bgra;
    std::vector<uint8_t> nv12(bool full_range) const;
    std::vector<uint8_t> video_range() const { return nv12(false); }
};

// The pattern clock is anchored at stream start. A late poll beyond three slots skips frames, never
// hands out a duplicate, and never moves the next frame's deadline.
class CameraPattern {
public:
    explicit CameraPattern(int64_t start, bool hd = false) : start_(start), hd_(hd) {}
    bool read(int64_t now, CameraFrame& frame);
private:
    int64_t start_;
    bool hd_;
    uint64_t next_ = 0;
};
} // namespace ipa
