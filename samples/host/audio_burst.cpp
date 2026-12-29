// The 21D61 WebKit playback trace delivers 4096-frame output cycles
// with the end of the current cycle up to 170 ms ahead of the clock.
// Exercise the actual muted WinMM stream without running the whole guest.
#include "ioaudio2.h"
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
    using Device = ipa::IOAudio2Device;
    using namespace std::chrono_literals;
    constexpr auto frames = 4096u;
    const bool baseline = argc == 2 && std::string(argv[1]) == "--baseline";
    const auto capacity = baseline ? 240u : Device::kQueueMs;
    ipa::AudioOutput output;
    std::vector<float> samples(Device::kChannels * frames, 0.125f);
    const auto id = output.open(Device::kRate, Device::kChannels, Device::kRate / 100,
                                true, capacity, Device::kPrimeMs);
    if (!id || !output.prime(id)) return 1;
    const auto first = output.submit(id, samples.data(), frames);
    const auto second = output.submit(id, samples.data(), frames);
    std::this_thread::sleep_for(350ms);
    if (!output.close(id)) return 2;
    const auto submitted = output.submitted_frames.load();
    const auto dropped = output.dropped_frames.load();
    const auto played = output.played_frames.load();
    std::printf("capacity_ms=%u prime_ms=%u first=%llu second=%llu submitted=%llu played=%llu dropped=%llu\n",
                capacity, Device::kPrimeMs, first, second, submitted, played, dropped);
    return first == frames && second == frames && submitted == frames * 2 && !dropped &&
           output.non_silent_frames == submitted && played >= submitted && !output.empty_queue_refills ? 0 : 3;
}
