// Replace the WASAPI input translation unit with a source of known bytes.
// No real recording endpoint is linked into this executable.
#include "audio_input.h"
#include "audio_input_route.h"
#include "guest_memory.h"
#include "ioaudio2.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>

using ipa::AudioInput;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

#define CHECK(...) do { if (!(__VA_ARGS__)) { std::printf("line %d: %s\n", __LINE__, #__VA_ARGS__); std::exit(1); } } while (0)

static std::atomic<int> starts, ends, packets, opened, closed, failed;

struct Fake : AudioInput::Source {
    bool sent = false;
    ~Fake() override { ++ends; }
    long start(AudioInput&) override { ++starts; return 0; }
    bool poll(AudioInput& input) override {
        if (!std::exchange(sent, true)) {
            const float values[] = {.25f, -.5f, .75f};
            input.packet(reinterpret_cast<const uint8_t*>(values), 3, false);
            input.packet(nullptr, 1 + AudioInput::kEarly, false); // enough for a cycle of four
            ++packets;
        }
        return true;
    }
};
struct Missing final : Fake { long start(AudioInput&) override { ++starts; return -5; } };
struct Lost final : Fake {
    bool poll(AudioInput& input) override {
        Fake::poll(input); // unplug with unread samples
        return false;
    }
};
struct Slow final : Fake {
    long start(AudioInput& input) override { std::this_thread::sleep_for(400ms); return Fake::start(input); }
};

static Microsoft::WRL::ComPtr<ipa::AudioInputRoute> old_route;
struct Changing final : Fake {
    Microsoft::WRL::ComPtr<ipa::AudioInputRoute> route = Microsoft::WRL::Make<ipa::AudioInputRoute>();
    long start(AudioInput& input) override {
        if (!starts) old_route = route;
        return Fake::start(input);
    }
    bool reroute() const override { return route->changed(); }
    bool poll(AudioInput& input) override {
        if (starts == 1) return Fake::poll(input);
        if (!std::exchange(sent, true)) {
            float marker = -.125f;
            input.packet(reinterpret_cast<const uint8_t*>(&marker), 1, false);
            ++packets;
        }
        return true;
    }
};

template<typename T> std::unique_ptr<AudioInput::Source> make() { return std::make_unique<T>(); }
static AudioInput::Events events() {
    return {[] { ++opened; }, [] { ++closed; }, [](long error) { CHECK(error == -5); ++failed; }};
}
template<typename F> static bool within(std::chrono::milliseconds limit, F done) {
    for (const auto end = Clock::now() + limit; Clock::now() < end; std::this_thread::sleep_for(2ms)) if (done()) return true;
    return done();
}
static void reset() { starts = ends = packets = opened = closed = failed = 0; }

static void device() {
    using ipa::IOAudio2Device;
    reset();
    ipa::GuestMemory memory;
    bool allowed = false;
    int asked = 0;
    IOAudio2Device device({"Codec", "Codec", true, AudioInput::kRate, 4, [&]() -> std::shared_ptr<AudioInput> {
        ++asked;
        return allowed ? AudioInput::open(make<Fake>, events()) : nullptr;
    }});
    uint64_t status, data, size;
    std::string error;
    CHECK(!device.open(1, true, false));
    CHECK(!device.map_memory(memory, 0, 1, status, size, error));
    CHECK(!device.map_memory(memory, 0x10000000 + IOAudio2Device::kStream, 1, data, size, error));
    CHECK(error.empty() && size == IOAudio2Device::kRingFrames * 4 * sizeof(float));
    const auto time = IOAudio2Device::kRingFrames - 1;
    auto check = [&](bool silent) {
        std::array<float, 16> samples;
        CHECK(memory.read(data + size - 16, samples.data(), 16));
        CHECK(memory.read(data, samples.data() + 4, 48));
        const float expected[] = {.25f, -.5f, .75f, 0};
        for (int i = 0; i < 16; ++i) CHECK(samples[i] == (silent ? 0 : expected[i / 4]));
    };
    CHECK(device.do_io(1, 4, time, 0, error) == int32_t(0xe00002d8u)); // not started
    CHECK(!device.start(error) && !asked);
    CHECK(device.do_io(0, 4, time, 0, error) == int32_t(0xe00002c2u));
    // Not allowed: the cycles go on and are silent. Allowed while it runs: from then on they are not.
    CHECK(!device.do_io(1, 4, time, 0, error) && asked == 1 && !starts);
    check(true);
    allowed = true;
    CHECK(!device.do_io(1, 4, time - 4, 0, error));
    CHECK(within(2s, [] { return packets == 1; }));
    CHECK(!device.do_io(1, 4, time, 0, error) && asked == 2);
    check(false);
    CHECK(!device.stop());
    check(true);
    CHECK(within(2s, [] { return ends == 1 && closed == 1; }));
    CHECK(!device.start(error) && !device.do_io(1, 4, time, 0, error) && asked == 3);
    device.close(memory);
    CHECK(within(2s, [] { return starts == ends && opened == closed; }));
    CHECK(error.empty() && !memory.region_at(data) && !memory.region_at(status));
    puts("capture guest mapping verified");
}

// No guest service is involved here. Drive the two IOAudio2 user clients
// in interleaved cycles across ring wrap, including input loss and resume.
static void duplex() {
    using Device = ipa::IOAudio2Device;
    constexpr uint32_t domain = 0x6d61696e; // D84AP I2S 'main'
    ipa::AudioOutput::test_clock = true;
    ipa::GuestMemory memory;
    std::shared_ptr<AudioInput> source;
    bool suspended = false;
    Device mic({"Codec", "Codec", true, 48000, 4, [&]() -> std::shared_ptr<AudioInput> {
        if (suspended) return {};
        return source = std::make_shared<AudioInput>();
    }, domain});
    Device speaker({"Speaker", "Speaker", false, 48000, 2, {}, domain});
    CHECK(!Device({"Speaker", "Speaker"}).properties().find("clock domain"));
    std::string error;
    auto start = [&](Device& device) {
        auto properties = device.properties();
        auto clock = properties.find("clock domain");
        CHECK(clock && clock->integer == domain);
        uint64_t status, data, size;
        CHECK(!device.open(1, true, false));
        CHECK(!device.map_memory(memory, 0, 1, status, size, error));
        CHECK(!device.map_memory(memory, 0x10000000 + Device::kStream, 1, data, size, error));
        CHECK(!device.start(error) && error.empty());
        return data;
    };
    auto input = start(mic), output = start(speaker);
    uint64_t time = Device::kRingFrames - 120;
    // Past the silence a recording begins with, so that every cycle here has the packet sent for it.
    const auto begin = [&] {
        CHECK(!mic.do_io(1, 1, 0, 0, error) && source && !source->stopping());
        source->packet(nullptr, 1 + AudioInput::kEarly, false);
        CHECK(!mic.do_io(1, 1, 0, 0, error) && !mic.do_io(1, AudioInput::kEarly, 0, 0, error));
    };
    begin();
    uint32_t frames = 0;
    std::array<float, 960> mono;
    for (unsigned count : {240, 480, 960, 240, 480, 960}) {
        if (frames == 1680) {
            suspended = true;
            source->close();
        }
        if (frames == 1920) {
            suspended = false;
            begin();
        }
        for (unsigned i = 0; i < count; ++i) mono[i] = i % 48 < 24 ? -.25f : .25f;
        source->packet(reinterpret_cast<const uint8_t*>(mono.data()), count, false);
        CHECK(!mic.do_io(1, count, time, 0, error));
        for (unsigned i = 0; i < count; ++i) {
            float values[4];
            const auto slot = (time + i) % Device::kRingFrames;
            CHECK(memory.read(input + 16 * slot, values, sizeof(values)));
            for (float value : values) CHECK(value == (suspended ? 0.f : mono[i]));
            const float stereo[] = {mono[i], mono[i]};
            CHECK(memory.write(output + 8 * slot, stereo, sizeof(stereo)));
        }
        CHECK(!speaker.do_io(0, count, time, 0, error));
        frames += count;
        time += count;
    }
    CHECK(speaker.delivered_frames == frames && speaker.non_silent_frames == frames);
    CHECK(speaker.rising_crossings == frames / 48 && !speaker.discontinuities && !speaker.output.dropped_frames);
    CHECK(!mic.late_frames);
    CHECK(!mic.stop() && source->stopping());
    CHECK(!speaker.stop());
    mic.close(memory);
    speaker.close(memory);
    CHECK(error.empty());
    puts("duplex rings verified");
}

int main() {
    duplex();
    device();

    reset();
    auto input = AudioInput::open(make<Fake>, events());
    CHECK(within(2s, [] { return packets == 1; }));
    std::array<float, 16> ring;
    ring.fill(-1);
    auto bytes = reinterpret_cast<uint8_t*>(ring.data());
    // Nothing yet: the next packet may be late. With 20 ms more than asked for it starts, at the first frame.
    input->read(bytes, 8, 2, UINT64_MAX - 1, 5);
    CHECK((ring == std::array<float, 16>{0,0,0,0,0,0,-1,-1,-1,-1,-1,-1,0,0,0,0}));
    input->packet(nullptr, 1, false);
    input->read(bytes, 8, 2, UINT64_MAX - 1, 5);
    CHECK((ring == std::array<float, 16>{.75f,.75f,0,0,0,0,-1,-1,-1,-1,-1,-1,.25f,.25f,-.5f,-.5f}));
    // More than fits: the oldest go. More than 100 ms behind: only the last 20 ms remain.
    std::vector<float> history(AudioInput::kCapacity + 1);
    for (size_t i = 0; i < history.size(); ++i) history[i] = float(i);
    input->packet(reinterpret_cast<const uint8_t*>(history.data()), uint32_t(history.size()), false);
    input->read(bytes, 8, 1, 0, 2);
    const auto first = float(AudioInput::kCapacity + 1 - AudioInput::kEarly - 2);
    CHECK(ring[0] == first && ring[1] == first + 1);
    input->read(bytes, 8, 1, 0, 2);
    CHECK(ring[0] == first + 2);
    // Once it runs a packet may be as late as that. Silence counts as late only between two frames.
    input->read(bytes, 8, 1, 0, 8);
    CHECK(ring[7] == first + 11 && !input->late_frames);
    while (ring[7] && ring[7] != float(AudioInput::kCapacity)) input->read(bytes, 8, 1, 0, 8);
    CHECK(!input->late_frames);
    input->packet(reinterpret_cast<const uint8_t*>(history.data() + 1), 3, false);
    input->read(bytes, 8, 1, 0, 4);
    CHECK(ring[0] == 1 && ring[2] == 3 && !ring[3]);
    const auto late = input->late_frames.load();
    input->packet(reinterpret_cast<const uint8_t*>(history.data() + 4), 1, false);
    input->read(bytes, 8, 1, 0, 1);
    CHECK(ring[0] == 4 && input->late_frames == late + 1);
    input->packet(nullptr, 1, true); // discontinuity
    input->read(bytes, 8, 1, 0, 2);
    CHECK(ring[0] == 0 && ring[1] == 0);
    // After close() nothing of the last recording can be read.
    input->packet(reinterpret_cast<const uint8_t*>(history.data()), 8, false);
    input->close();
    input->close();
    input->packet(reinterpret_cast<const uint8_t*>(history.data()), 8, false);
    ring.fill(-1);
    input->read(bytes, 4, 4, 0, 4);
    CHECK((ring == std::array<float, 16>{}));
    CHECK(within(2s, [] { return ends == 1 && closed == 1; }) && opened == 1 && !failed);

    // A new default, but the original endpoint has not been unplugged.
    // Unread samples must not precede the marker on the new endpoint.
    reset();
    input = AudioInput::open(make<Changing>, events());
    CHECK(within(2s, [] { return packets == 1; }));
    old_route->OnDefaultDeviceChanged(eRender, eMultimedia, L"speaker");
    old_route->OnDefaultDeviceChanged(eCapture, eCommunications, L"headset");
    CHECK(!old_route->changed());
    old_route->OnDefaultDeviceChanged(eCapture, eMultimedia, L"usb");
    CHECK(within(800ms, [] { return packets == 2; }));
    CHECK(opened == 2 && closed == 1 && ends == 1);
    old_route->OnDefaultDeviceChanged(eCapture, eMultimedia, nullptr);
    input->packet(nullptr, AudioInput::kEarly + 3, false);
    input->read(bytes, 8, 1, 0, 4);
    CHECK(ring[0] == -.125f && !ring[1] && !ring[2] && !ring[3]);
    input->close();
    CHECK(within(2s, [&] { return input.use_count() == 1; }) && starts == 2 && ends == 2 && closed == 2);
    old_route.Reset();
    puts("capture default change verified");

    // The caller never waits for a driver, not to open and not to close it.
    reset();
    const auto begin = Clock::now();
    input = AudioInput::open(make<Slow>, events());
    input->read(bytes, 4, 4, 0, 4);
    input->close();
    CHECK(Clock::now() - begin < 200ms && !starts);
    CHECK(within(2s, [&] { return input.use_count() == 1; }) && starts == ends && !opened && !closed);

    // Neither a missing endpoint nor a lost one ends it: both are tried again, and the failure is told once.
    for (const bool lost : {false, true}) {
        reset();
        input = AudioInput::open(lost ? make<Lost> : make<Missing>, events());
        if (lost) {
            CHECK(within(2s, [] { return closed >= 1; }));
            ring.fill(-1);
            CHECK(input->read(bytes, 4, 4, 0, 4));
            CHECK((ring == std::array<float, 16>{}));
        }
        CHECK(within(4s, [] { return ends >= 3; }));
        CHECK(lost ? opened >= 3 && !failed : !opened && failed == 1);
        input->close();
        CHECK(within(2s, [&] { return input.use_count() == 1; }) && opened == closed && starts == ends);
    }
    puts("capture fake verified");
}
