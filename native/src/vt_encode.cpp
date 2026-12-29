#include "vt_encode.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <array>
#include <cstdio>
#include <cstdlib>

#include "kernel.h"
#include "video_nv12.h"

namespace ipa::vt_encode {
namespace {
constexpr uint32_t tag(const char (&s)[5]) {
    return uint32_t(s[0]) << 24 | uint32_t(s[1]) << 16 | uint32_t(s[2]) << 8 | uint8_t(s[3]);
}

// VideoToolbox 21D61 0x1987e7de4, 0x1987ea2f0 and 0x1987ea534.
// Atom headers are big-endian. The payload of a scalar atom is native
// endian, except CF scalars which are complete binary plists.
struct Writer {
    std::vector<uint8_t> bytes;

    size_t begin(const char (&type)[5]) {
        const size_t at = bytes.size();
        bytes.resize(at + 8);
        std::memcpy(bytes.data() + at + 4, type, 4);
        return at;
    }
    void end(size_t at) {
        const size_t length = bytes.size() - at;
        for (int i = 0; i < 4; ++i) bytes[at+i] = uint8_t(length >> (24 - 8*i));
    }
    void block(const char (&type)[5], const std::vector<uint8_t>& data) {
        const auto at = begin(type);
        bytes.insert(bytes.end(), data.begin(), data.end());
        end(at);
    }
    template<class T> void scalar(const char (&type)[5], const T& value) {
        const auto at = begin(type);
        bytes.resize(at + 8 + sizeof(T));
        std::memcpy(bytes.data() + at + 8, &value, sizeof(T));
        end(at);
    }
    void dictionary(const CfValue& dict) {
        const auto at = begin("dict");
        for (const auto& [k, v] : dict.entries) {
            const auto entry = begin("keyv");
            block("strk", encode_bplist(k));
            if (v.type == CfValue::Type::Dictionary) dictionary(v);
            else if (v.type == CfValue::Type::Data) block("datv", encode_bplist(v));
            else block("bulv", encode_bplist(v));
            end(entry);
        }
        end(at);
    }
};

// Compare an interval rather than subtracting two rounded wall times.
// E.g. 61/60 - 37/60 rounds below 0.4 and would miss a keyframe.
double interval(Time now, Time then) {
    if (now.scale == then.scale && now.value >= then.value)
        return double(uint64_t(now.value) - uint64_t(then.value)) / now.scale;
    const int64_t a = now.value / now.scale, b = then.value / then.scale;
    const double whole = a >= b ? double(uint64_t(a) - uint64_t(b)) : -double(uint64_t(b) - uint64_t(a));
    const int64_t delta = (now.value % now.scale)*then.scale - (then.value % then.scale)*now.scale;
    return whole + double(delta) / (int64_t(now.scale)*then.scale);
}

double number(const CfValue& v) {
    if (v.type == CfValue::Type::Integer) return double(v.integer);
    if (v.type == CfValue::Type::Real && std::isfinite(v.real)) return v.real;
    return -1;
}
} // namespace

std::vector<uint8_t> sample(const HostVideoEncoder::Picture& picture, uint32_t width, uint32_t height,
                            const Time& pts, const Time& duration) {
    Writer w;
    const auto sbuf = w.begin("sbuf");
    if (picture.data.empty()) {
        w.scalar("nsmp", uint32_t(0));
        w.end(sbuf);
        return std::move(w.bytes);
    }
    // No B pictures. Preserve the caller's rational values and invalid duration.
    w.scalar("stia", std::array<Time, 3>{duration, pts, pts});
    w.block("sdat", picture.data);
    w.scalar("nsmp", uint32_t(1));
    w.scalar("ssiz", uint32_t(picture.data.size()));
    const auto format = w.begin("fdsc");
    w.scalar("mdia", tag("vide"));
    w.scalar("vdim", std::array<uint32_t, 2>{width, height});
    w.scalar("codc", tag("avc1"));
    {
        const auto ext = w.begin("extn");
        CfValue config;
        config.type = CfValue::Type::Data;
        config.data = picture.avcc;
        CfValue atoms = CfValue::dictionary();
        atoms.set("avcC", std::move(config));
        w.dictionary(CfValue::dictionary().set("SampleDescriptionExtensionAtoms", std::move(atoms)));
        w.end(ext);
    }
    w.end(format);
    const auto attachments = w.begin("sary");
    const auto array = w.begin("aray");
    CfValue flags = CfValue::dictionary();
    if (!picture.idr) flags.set("NotSync", CfValue::flag(true));
    flags.set("DependsOnOthers", CfValue::flag(!picture.idr));
    flags.set("IsDependedOnByOthers", CfValue::flag(picture.reference));
    w.dictionary(flags);
    w.end(array);
    w.end(attachments);
    w.end(sbuf);
    return std::move(w.bytes);
}

// Read only the visible extent, never pitch padding. Convert full-range
// and RGB sources to the same video-range NV12 accepted by the MFT.
bool read_nv12(const SurfaceObject& surface, uint32_t w, uint32_t h, std::vector<uint8_t>& pixels) {
    const auto& storage = surface.storage;
    if (!storage || !storage->pixels) return false;
    const uint8_t* base = storage->pixels;
    const auto u32 = [&](size_t at) {
        uint32_t v;
        std::memcpy(&v, surface.description.data() + at, 4);
        return v;
    };
    const auto fits = [&](video_nv12::Plane p, uint32_t width, uint32_t rows, uint32_t bytes) {
        return p.width >= width && p.height >= rows && p.pitch >= bytes &&
               p.offset + uint64_t(p.pitch) * (rows-1) + bytes <= storage->pixel_size;
    };
    const uint32_t format = u32(0x30);
    pixels.resize(size_t(w) * h * 3 / 2);
    auto* y = pixels.data();
    auto* uv = y + w*h;
    if (format == tag("420v") || format == tag("420f")) {
        const auto planes = video_nv12::describe(surface.description.data());
        if (u32(0x38) < 2 || !fits(planes.y, w, h, w) || !fits(planes.uv, w/2, h/2, w)) return false;
        const auto copy = [&](video_nv12::Plane p, uint32_t rows, uint8_t* dst, unsigned range) {
            for (unsigned j = 0; j < rows; ++j) {
                const auto* src = base + p.offset + size_t(j) * p.pitch;
                if (format == tag("420v")) std::memcpy(dst, src, w);
                else for (unsigned i = 0; i < w; ++i) dst[i] = uint8_t(16 + (range*src[i]+127)/255);
                dst += w;
            }
        };
        copy(planes.y, h, y, 219);
        copy(planes.uv, h/2, uv, 224);
        return true;
    }
    const video_nv12::Plane rgb{u32(0x20), u32(0x24), u32(0x2c), u32(0x28)};
    if (format != tag("BGRA") || !fits(rgb, w, h, w*4)) return false;
    // Match video_color::nv12_to_bgra's default matrix. Average each
    // group of four pixels before quantizing the two chroma channels.
    const bool hd = h > 576;
    for (unsigned j = 0; j < h; j += 2) {
        for (unsigned i = 0; i < w; i += 2) {
            int u = 0, v = 0;
            for (unsigned row = j; row < j+2; ++row) {
                const auto* src = base + rgb.offset + size_t(row)*rgb.pitch;
                for (unsigned col = i; col < i+2; ++col) {
                    const int b = src[4*col], g = src[4*col+1], r = src[4*col+2];
                    const int luma = hd ? 47*r + 157*g + 16*b : 66*r + 129*g + 25*b;
                    y[row*w+col] = uint8_t(16 + ((luma+128) >> 8));
                    u += hd ? -26*r - 86*g + 112*b : -38*r - 74*g + 112*b;
                    v += hd ? 112*r - 102*g - 10*b : 112*r - 94*g - 18*b;
                }
            }
            *uv++ = uint8_t(128 + ((u+512) >> 10));
            *uv++ = uint8_t(128 + ((v+512) >> 10));
        }
    }
    return true;
}

Config::Config() {
    properties.set("UsingHardwareAcceleratedVideoEncoder", CfValue::flag(false))
              .set("RealTime", CfValue::flag(false))
              .set("AllowFrameReordering", CfValue::flag(false))
              .set("ExpectedFrameRate", CfValue::number(30))
              .set("AverageBitRate", CfValue::number(0))
              .set("MaxKeyFrameInterval", CfValue::number(0))
              .set("MaxKeyFrameIntervalDuration", CfValue::number(0))
              .set("ProfileLevel", CfValue::text("H264_Baseline_AutoLevel"))
              .set("DataRateLimits", CfValue::array());
}

CfValue Config::supported() {
    CfValue result = CfValue::dictionary();
    const Config defaults;
    for (const auto& [k, v] : defaults.properties.entries) {
        CfValue rule = CfValue::dictionary();
        const bool readonly = k.string == "UsingHardwareAcceleratedVideoEncoder";
        rule.set("ReadWriteStatus", CfValue::text(readonly ? "ReadOnly" : "ReadWrite"));
        if (v.type == CfValue::Type::Bool) rule.set("PropertyType", CfValue::text("Boolean"));
        if (v.type == CfValue::Type::Integer) rule.set("PropertyType", CfValue::text("Number"));
        if (v.type == CfValue::Type::String) rule.set("PropertyType", CfValue::text("Enumeration"));
        result.set(k.string, std::move(rule));
    }
    return result;
}

int32_t Config::set(const std::string& name, const CfValue& value) {
    constexpr int unsupported = -12900, readonly = -12901, invalid = -12902;
    if (!properties.find(name)) return unsupported;
    if (name == "UsingHardwareAcceleratedVideoEncoder") return readonly;
    const double n = number(value);
    if (name == "RealTime" || name == "AllowFrameReordering") {
        if (value.type != CfValue::Type::Bool) return invalid;
        // AllowFrameReordering grants permission, it doesn't require B pictures.
        if (name == "RealTime") settings.realtime = value.boolean;
    } else if (name == "ProfileLevel") {
        const auto& level = value.string;
        const auto split = level.rfind("_");
        uint32_t profile = 0;
        size_t offset = 0;
        constexpr std::pair<const char*, uint32_t> profiles[] = {
            {"H264_Baseline_", 66}, {"H264_Main_", 77}, {"H264_High_", 100}
        };
        for (const auto& [prefix, id] : profiles) {
            if (level.starts_with(prefix)) {
                profile = id;
                offset = std::strlen(prefix);
                break;
            }
        }
        if (!profile) return unsupported;
        uint32_t idc = 0;
        if (level.substr(offset) != "AutoLevel") {
            if (split != offset+1 || level.size() != offset+3 ||
                level[offset] < '1' || level[offset] > '5' ||
                level[offset+2] < '0' || level[offset+2] > '3') return unsupported;
            idc = 10*(level[offset]-'0') + level[offset+2]-'0';
            if (idc == 23 || idc == 33 || idc == 43 || idc > 52) return unsupported;
        }
        settings.profile = profile;
        settings.level = idc;
    } else if (name == "DataRateLimits") {
        if (value.type != CfValue::Type::Array || value.items.size() > 4 || value.items.size()%2) return invalid;
        for (size_t i = 0; i < value.items.size(); i += 2) {
            const double bytes = number(value.items[i]), seconds = number(value.items[i+1]);
            if (bytes < 1 || bytes > UINT32_MAX || bytes != std::floor(bytes) || seconds <= 0) return invalid;
            if (8 * bytes / seconds < 1000 || seconds > 3600) return unsupported;
        }
    } else if (name == "ExpectedFrameRate") {
        if (n < 0 || n > 240 || (n && n < .001)) return invalid;
        settings.fps1000 = n ? uint32_t(std::round(n * 1000)) : 30000;
    } else if (name == "MaxKeyFrameIntervalDuration") {
        if (n < 0) return invalid;
    } else {
        if (n < 0 || n > INT32_MAX || n != std::floor(n)) return invalid;
        if (name == "AverageBitRate") settings.bitrate = uint32_t(n);
    }
    properties.set(name, value);
    return 0;
}

HostVideoEncoder::Settings Config::normalized() const {
    auto s = settings;
    if (!s.bitrate) s.bitrate = std::clamp(s.width*s.height*5, 128000u, 50000000u);
    const auto& limits = properties.find("DataRateLimits")->items;
    // The rate control aims below each limit and may burst no more than its
    // bytes. A picture that still exceeds one is delivered: dropping it would
    // break the pictures that refer to it, and an error would end the recording.
    for (size_t i = 0; i < limits.size(); i += 2) {
        const double bytes = number(limits[i]);
        s.bitrate = uint32_t(std::min(double(s.bitrate), 8 * bytes / number(limits[i+1])));
        s.buffer = s.buffer ? std::min(s.buffer, uint32_t(bytes)) : uint32_t(bytes);
    }
    return s;
}

bool Sequence::prepare() {
    if (!host) {
        host = HostVideoEncoder::create(config.normalized());
        if (host && std::getenv("IPA_TRACE_VT_ENCODER"))
            std::fprintf(stderr, "[vt] AVC %ux%u %s\n", config.settings.width, config.settings.height,
                         host->hardware() ? "hardware" : "software");
    }
    return bool(host);
}

// On a device the encoder reads a surface after the command buffers already
// committed that write it. Wait for them as IOSurfaceLock does, even when the
// App encodes from a scheduled handler.
static bool settle(const SurfaceObject& surface) {
    const auto object = surface.storage ? surface.storage->pixel_object : nullptr;
    if (!object) return false;
    std::shared_ptr<SurfaceReadback> writer;
    {
        std::lock_guard lock(object->mutex);
        writer = object->surface_readback;
    }
    try {
        if (writer) writer->finish(*object);
    } catch (const std::exception& e) { // the graphics device is gone
        std::fprintf(stderr, "[vt] waiting for the pixels to encode: %s\n", e.what());
        return false;
    }
    return true;
}

bool Sequence::read(const SurfaceObject& surface, Time pts, Time duration, std::vector<uint8_t>& nv12) {
    const auto& s = config.settings;
    return s.width && std::abs(pts.seconds()) <= 9e11 && (!duration.numeric() || duration.seconds() <= 9e11) &&
           settle(surface) && read_nv12(surface, s.width, s.height, nv12);
}

bool Sequence::encode(const std::vector<uint8_t>& nv12, Time pts, Time duration, bool& force,
                      std::vector<HostVideoEncoder::Picture>& pictures) {
    const auto& s = config.settings;
    if (!prepare()) return false;
    const auto& props = config.properties;
    const auto frames = uint32_t(number(*props.find("MaxKeyFrameInterval")));
    const double seconds = number(*props.find("MaxKeyFrameIntervalDuration"));
    if (last_idr.numeric()) {
        force |= (frames && since_idr >= frames) || last_idr.epoch != pts.epoch ||
                 (seconds && interval(pts, last_idr) >= seconds);
    }
    const double dt = duration.numeric() && duration.value > 0 ? duration.seconds() : 1000.0/s.fps1000;
    const auto time = std::llround(pts.seconds()*1e7), ticks = std::max(1LL, std::llround(dt*1e7));
    if (!host->encode(nv12, time, ticks, force, pictures) ||
        (host->hardware() && force && !pictures.front().idr)) {
        if (!host->hardware()) return false;
        std::fprintf(stderr, "[vt] hardware encoder could not deliver AVC, restarting in software\n");
        pictures.clear();
        host = HostVideoEncoder::create(config.normalized(), true);
        if (!host || !host->encode(nv12, time, ticks, false, pictures)) return false;
        last_idr = {};
    }
    if (force || !last_idr.numeric()) {
        last_idr = pts;
        since_idr = 0;
    }
    ++since_idr;
    return true;
}

} // namespace ipa::vt_encode
