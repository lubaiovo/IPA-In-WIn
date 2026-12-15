#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>

namespace ipa {
class GuestMemory;

class AudioOutput {
public:
    static uint32_t default_rate();
    // `queue_ms` is how much sound the stream's buffers hold together.
    uint64_t open(uint64_t rate, uint64_t channels, uint64_t block_frames, bool muted, uint32_t queue_ms = 80);
    bool write(uint64_t stream, GuestMemory& memory, uint64_t address, uint64_t frames,
               const std::atomic<bool>& exiting);
    // Interleaved float samples from a host buffer, for a device whose clock
    // the caller does not own: never waits. Frames that find no free buffer
    // are dropped and counted. When nothing is queued (the start, or after
    // the device ran dry) half of the buffers are queued as silence first, so
    // that late deliveries do not run it dry again at once.
    uint64_t submit(uint64_t stream, const float* samples, uint64_t frames);
    bool close(uint64_t stream);

    std::atomic<uint64_t> submitted_frames{0}, non_silent_frames{0}, played_frames{0};
    std::atomic<uint64_t> empty_queue_refills{0}, dropped_frames{0};
private:
    struct Stream;
    std::mutex mutex_;
    uint64_t next_id_ = 1;
    std::map<uint64_t, std::shared_ptr<Stream>> streams_;
};
}
