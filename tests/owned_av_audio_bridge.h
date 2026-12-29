#pragma once
#include <cstdint>
#include <memory>

namespace owned_av_audio {
// Test-only adapter to the production AudioOutput wired to its established
// pure in-process WinMM substitute. None of these methods touches a device.
class Track {
public:
    Track();
    ~Track();
    Track(const Track&)=delete;
    Track& operator=(const Track&)=delete;

    void begin(unsigned frames, std::int16_t marker);
    void feed(unsigned frames);
    void begin_drain();
    bool genuinely_pending();
    void signal_previous_completion();
    unsigned complete_and_retire();
    std::uint64_t completed_frames() const;
    std::uint64_t accepted_frames() const;
    unsigned ignored_old_events() const;
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};
}
