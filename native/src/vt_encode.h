#pragma once

#include "cf_plist.h"
#include "media_encoder.h"

namespace ipa {
struct SurfaceObject;
namespace vt_encode {

struct Time {
    int64_t value = 0;
    int32_t scale = 0;
    uint32_t flags = 0;
    int64_t epoch = 0;
    bool numeric() const { return scale > 0 && (flags & 0x1d) == 1; }
    double seconds() const { return double(value) / scale; }
};
static_assert(sizeof(Time) == 24);

bool read_nv12(const SurfaceObject&, uint32_t width, uint32_t height, std::vector<uint8_t>& pixels);
std::vector<uint8_t> sample(const HostVideoEncoder::Picture&, uint32_t width, uint32_t height,
                            const Time& pts, const Time& duration);

struct Config {
    HostVideoEncoder::Settings settings;
    CfValue properties = CfValue::dictionary();
    Config();
    static CfValue supported();
    int32_t set(const std::string& name, const CfValue& value);
    HostVideoEncoder::Settings normalized() const;
};

struct Sequence {
    Config config;
    std::unique_ptr<HostVideoEncoder> host;
    uint32_t since_idr = 0;
    Time last_idr{};
    bool prepare();
    // The pixels in NV12. False: this frame cannot be encoded, the next one may.
    bool read(const SurfaceObject&, Time pts, Time duration, std::vector<uint8_t>& nv12);
    bool encode(const std::vector<uint8_t>& nv12, Time pts, Time duration, bool& force,
                std::vector<HostVideoEncoder::Picture>&);
};

} // namespace vt_encode
} // namespace ipa
