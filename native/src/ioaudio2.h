#pragma once

#include "audio_output.h"
#include "cf_plist.h"
#include "surface_memory.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace ipa {

class GuestMemory;

// The host side of an IOAudio2Device and of its IOAudio2DeviceUserClient.
// The audio HAL in audiomxd (21D61 CoreAudio HALS_IOA2Manager) finds
// IOAudio2Device services, reads their property table and drives them
// through the user client; HALS_IOA2Device then is the HAL device that
// VirtualAudio routes to by UID.
//
// On an iPhone the devices are IOAudio2Devices that AppleEmbeddedAudio makes
// for the "audio-data" nodes of the device tree. The ones here are this
// virtual machine's own, so their property values (float samples, buffer
// size, no controls) describe what is implemented here, not the parts of a
// phone. An output device plays on the host's sound card. An input device has
// no source on the host: it can be opened, described and mapped, and starting
// its IO stops the guest.
//
// What 21D61 CoreAudio uses, by its code:
//   properties       HALS_IOA2UCDevice (0x1b8d2f9bc..), HALS_IOA2Device::
//                    _UpdateStreams, HALS_IOA2Stream::BuildFormatList and
//                    GetCurrentHWFormat, create_mcp_engine. Sample rates are
//                    32.32 fixed point numbers.
//   memory type 0    IOAudio2EngineStatus (MapEngineStatus 0x1b8d312e0):
//                    +0 sample time, +8 host time and +16 seed of the last
//                    zero time stamp (HALS_IOA2Engine2::GetZeroTimeStamp
//                    0x1b903bdd4 reads the three until two reads agree; the
//                    seed changes only when a new time line begins);
//                    +24 and +32 are written by the HAL only.
//   0x10000000+id    the stream's IO buffer (_MapIOBuffers 0x1b8e5b5e4), a
//                    ring of "io buffer frame size" frames that
//                    _WriteToStream_Write (0x1b903b5d8) fills at
//                    sample time modulo that size.
//   selector 0, 1    start and stop IO, no arguments (_TellHardwareToStart
//                    0x1b903bb4c; 10 and 11 with flags are for a device that
//                    "supports prewarming").
//   selector 3       PerformConfigChange with a 32-byte IOAudio2Notification
//                    (0x1b8d311d8), see perform_config_change().
//   selector 6       SetStreamActive(stream ID, active) (0x1b8d2fe80).
//   set properties   "exclusive access owner" = pid or -1 on the service
//                    (hog mode; VirtualAudio takes it on every device).
//   trap 0           DoIO (0x1b8d30d34) after each output cycle when the
//                    device "wants output trap": is input, frame count, and
//                    the cycle's sample time and host time as two words each.
class IOAudio2Device {
public:
    // The output format that goes to the host, the ring size of every stream
    // and the ID of a device's one stream.
    static constexpr uint32_t kRate = 48000, kChannels = 2, kRingFrames = 16384, kStream = 1;

    struct Shape {
        std::string uid, name;
        bool input = false;
        uint32_t rate = kRate, channels = kChannels;
    };
    explicit IOAudio2Device(Shape shape);
    ~IOAudio2Device();

    const std::string& uid() const { return shape_.uid; }
    // The registry property table, as IORegistryEntryCreateCFProperties
    // returns it.
    CfValue properties() const;
    // IORegistryEntry::setProperties for one key. The HAL takes and gives up
    // hog mode by writing the owner's pid, or -1, as "exclusive access owner"
    // (IORegistryEntrySetCFProperty). False: a key or value this device does
    // not take.
    bool set_property(const std::string& key, const CfValue& value);

    // The user client. All return an IOReturn; a non-empty `unsupported`
    // means the request is one this device does not implement and the caller
    // stops the guest with that text. The device has one client at a time.
    int32_t open(uint32_t pid, bool mute, bool trace);
    void close(GuestMemory&);
    int32_t map_memory(GuestMemory&, uint32_t type, uint32_t options, uint64_t& address, uint64_t& size,
                       std::string& unsupported);
    int32_t unmap_memory(GuestMemory&, uint32_t type, uint64_t address, std::string& unsupported);
    // Selector 3 with the 32-byte IOAudio2Notification of a configuration
    // change. The HAL stops IO and unmaps the stream buffers, makes this
    // call for the driver to apply the change, then reads the registry
    // properties and maps the buffers again (21D61 CoreAudio HALS_IOA2Device::
    // HandleConfigChange, 0x1b8e594f0). A change the HAL makes on its own
    // (PerformNonDriverConfigChange) carries a zeroed notification: nothing
    // for the driver to apply. This device requests no changes itself, so
    // any other notification is one it never sent.
    int32_t perform_config_change(const uint8_t* notification, std::string& unsupported);
    int32_t start(std::string& unsupported);
    int32_t stop();
    int32_t set_stream_active(uint64_t stream, uint64_t active, std::string& unsupported);
    int32_t do_io(uint64_t input, uint64_t frames, uint64_t sample_time, uint64_t host_time, std::string& unsupported);

    // What the HAL delivered to an output device, for the report: frames,
    // those that were not silence, the times the first channel went from
    // negative to not negative (a tone's frequency, with the frame count),
    // the cycles that did not begin where the one before ended, and the
    // largest magnitude in millionths of full scale.
    std::atomic<uint64_t> delivered_frames{0}, non_silent_frames{0}, rising_crossings{0}, discontinuities{0},
        peak_millionths{0};
    std::string report() const; // a JSON object
    AudioOutput output;

private:
    void run_clock();
    void stop_locked(std::unique_lock<std::mutex>&);

    uint32_t bytes_per_frame() const { return shape_.channels * uint32_t(sizeof(float)); }

    const Shape shape_;
    mutable std::mutex mutex_;
    std::optional<int64_t> exclusive_owner_; // "exclusive access owner", once written
    std::condition_variable wake_;
    uint32_t owner_ = 0; // pid of the task that holds the user client
    bool mute_ = false, trace_ = false, running_ = false, stream_active_ = true;
    SharedRegion status_, buffer_;
    uint64_t output_stream_ = 0; // AudioOutput stream
    uint64_t next_sample_time_ = 0; // where the next cycle begins if it follows the last; 0 before the first
    float last_left_ = 0;
    std::thread clock_;
};

} // namespace ipa
