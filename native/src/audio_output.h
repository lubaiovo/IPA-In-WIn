#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace ipa {
class GuestMemory;

class AudioOutput {
public:
    static uint32_t default_rate();
    // Set once before starting any guest threads, only for muted tone tests.
    static inline bool test_clock = false;
    // Set for every stream once the window is closed: the App still runs for a moment, to save.
    static inline std::atomic<bool> silenced{false};
    // `queue_ms` is how much sound the stream's buffers hold together;
    // `silence_ms` how much of it submit() and prime() start with (0: half).
    uint64_t open(uint64_t rate, uint64_t channels, uint64_t block_frames, bool muted, uint32_t queue_ms = 80,
                  uint32_t silence_ms = 0);
    bool write(uint64_t stream, GuestMemory& memory, uint64_t address, uint64_t frames,
               const std::atomic<bool>& exiting);
    // Interleaved float samples from a host buffer, for a device whose clock
    // the caller does not own: never waits. Frames that find no free buffer
    // are dropped and counted. When nothing is queued (the start, or after
    // the device ran dry) silence_ms of buffers are queued as silence first, so
    // that late deliveries do not run it dry again at once. If the writer
    // refuses a silence packet, the next call resumes the pending prefill.
    uint64_t submit(uint64_t stream, const float* samples, uint64_t frames);
    // Starts playing that silence now, for a device whose clock starts now:
    // the delay to the first delivery is then taken from the silence instead
    // of being added to the queue (which would fill up by that much).
    bool prime(uint64_t stream);
    bool close(uint64_t stream); // cancel without waiting for playback
    // Stop intake and let the accepted audio finish on a bounded worker.
    // Ownership changes and restart may cancel the retiring output.
    bool finish(uint64_t stream);
    void cancel_finish();

    std::atomic<uint64_t> submitted_frames{0}, non_silent_frames{0}, played_frames{0};
    // An already started stream that accepted another packet after emptying.
    // Queue accounting only: this does not measure an audible gap.
    std::atomic<uint64_t> empty_queue_refills{0}, dropped_frames{0};
private:
    struct Stream;
    std::shared_ptr<Stream> take_stream(uint64_t stream);
    void cancel_finish_locked();
    std::mutex mutex_;
    uint64_t next_id_ = 1;
    std::map<uint64_t, std::shared_ptr<Stream>> streams_;
    std::mutex finish_mutex_;
    // Destroy/join before streams and their playback counters.
    std::jthread finishing_;
};
}
