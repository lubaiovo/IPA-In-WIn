#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace ipa {

// One no-reorder transform per session. Create, feed and
// release it on the session's worker (including the COM apartment).
struct HostVideoEncoder {
    struct Settings {
        uint32_t width = 0, height = 0;
        uint32_t bitrate = 0, fps1000 = 30000, profile = 66, level = 0;
        uint32_t buffer = 0; // bytes the rate control may burst, 0 for its own choice
        bool realtime = false;
    };

    struct Picture {
        std::vector<uint8_t> avcc, data;
        bool idr = false, reference = false;
    };

    static bool available();
    static std::unique_ptr<HostVideoEncoder> create(const Settings&, bool software_only = false);
    virtual bool hardware() const = 0;
    virtual ~HostVideoEncoder() = default;
    virtual bool encode(std::span<const uint8_t> nv12, int64_t time, int64_t duration,
                        bool force, std::vector<Picture>& out) = 0;
    virtual bool drain(std::vector<Picture>& out) = 0;
    // Between two pictures, without a new sequence.
    virtual bool set_bitrate(uint32_t bits_per_second) = 0;
};

} // namespace ipa
