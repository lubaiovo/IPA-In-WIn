#include "vt_paravirt.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>
#include <span>
#include <thread>
#include <utility>

#include "cf_plist.h"
#include "guest_memory.h"
#include "kernel.h"
#include "media_decoder.h"
#include "video_color.h"
#include "video_nv12.h"
#include "vt_encode.h"

namespace ipa {
namespace {

constexpr uint32_t fourcc(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 | uint8_t(s[3]);
}

std::string fourcc_text(uint32_t v) {
    std::string s;
    for (int shift = 24; shift >= 0; shift -= 8) {
        const char c = char(v >> shift);
        s.push_back(c >= 32 && c < 127 ? c : '?');
    }
    return s;
}

// Message types (VideoToolbox 21D61 ParavirtualizedVideoDecoder_*,
// vtLoadParavirtualizedVideoDecoders and the decoder's host-message block
// 0x198815af0).
// vtLoadParavirtualizedVideoDecoders builds 'decs' at 0x1987d9528.
constexpr uint32_t kListDecoders = fourcc("decs"), kCreate = fourcc("+dec"), kDispose = fourcc("-dec"),
    kStart = fourcc("dsta"), kStartTiles = fourcc("dsts"), kDecode = fourcc("dfrm"), kFinish = fourcc("dfin"),
    kInvalidate = fourcc("dinv"), kCopyProperty = fourcc("dcop"), kSetProperty = fourcc("dset"),
    kSupportedProperties = fourcc("dsup");
// VTParavirtualizedJPEGSessionCreate (0x198850f04) asks for the host JPEG
// capabilities; its reply carries ',err' and, on success, ',jca'.
constexpr uint32_t kJPEGCapabilities = fourcc("jcap");
// vtLoadParavirtualizedVideoEncoders (VideoToolbox+0x249bcc) sends 'encs'
// with ',ver' and reads the array ',enc' (entries like those of 'decs') and ',ver'.
constexpr uint32_t kListEncoders = fourcc("encs");
constexpr uint32_t kRequestBuffer = fourcc("Dbuf"), kEmitFrame = fourcc("Demt"), kBufferAttributes = fourcc("Dpba");
// Header flags: a request that expects a reply; a host reply (dispatch
// block 0x1989863ec tests bit 2); a guest reply (CreateReplyAndByteStream
// with flags 8); more parts of this request follow (DecodeFrame 0x1988172b0).
constexpr uint32_t kWantsReply = 1, kHostReply = 4, kGuestReply = 8, kMoreParts = 0x10;
// VTErrors.h
constexpr int32_t kPropertyNotSupported = -12900, kCouldNotFindDecoder = -12906, kBadData = -12909,
    kUnsupportedDataFormat = -12910, kMalfunction = -12911;
// VTDecodeFrameFlags / VTDecodeInfoFlags.
constexpr uint32_t kAsynchronous = 1, kDoNotOutputFrame = 2, kFrameDropped = 2;
// IOReturn.h
constexpr int32_t kIOReturnBadArgument = int32_t(0xe00002c2u), kIOReturnNoMemory = int32_t(0xe00002bdu),
    kIOReturnNotOpen = int32_t(0xe00002cdu);
// The guest dequeues into a 0x4000-byte buffer (0x21e1168c4..0x21e1169e4).
constexpr size_t kMaxHostMessage = 0x4000;
constexpr uint64_t kQueueRegion = 0x40000;

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
void put32(std::vector<uint8_t>& out, uint32_t v) { for (int s = 24; s >= 0; s -= 8) out.push_back(uint8_t(v >> s)); }
void put64(std::vector<uint8_t>& out, uint64_t v) { for (int s = 56; s >= 0; s -= 8) out.push_back(uint8_t(v >> s)); }

std::string uuid_text(const std::array<uint8_t, 16>& u) {
    char s[40];
    std::snprintf(s, sizeof s, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2],
                  u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    return s;
}

} // namespace

struct VideoToolboxConnection::Message {
    uint32_t type = 0, flags = 0;
    std::array<uint8_t, 16> uuid{};
    uint64_t reply = 0;
    struct Param {
        uint32_t key;
        std::array<uint8_t, 4> tag;
        std::vector<uint8_t> value;
    };
    std::vector<Param> params;
    std::vector<uint32_t> surfaces;

    Message answer(uint32_t reply_flags) const {
        Message r;
        r.type = type;
        r.flags = reply_flags;
        r.uuid = uuid;
        r.reply = reply;
        return r;
    }
    const Param* find(uint32_t key, const char (&tag)[5]) const {
        for (const auto& p : params)
            if (p.key == key && std::memcmp(p.tag.data(), tag, 4) == 0) return &p;
        return nullptr;
    }
    Param* find(uint32_t key, const char (&tag)[5]) {
        return const_cast<Param*>(std::as_const(*this).find(key, tag));
    }
    Message& add(uint32_t key, const char (&tag)[5], std::vector<uint8_t> value) {
        Param p{key, {}, std::move(value)};
        std::memcpy(p.tag.data(), tag, 4);
        params.push_back(std::move(p));
        return *this;
    }
    Message& s32(uint32_t key, int32_t v) { std::vector<uint8_t> b; put32(b, uint32_t(v)); return add(key, "=s32", b); }
    Message& u32(uint32_t key, uint32_t v) { std::vector<uint8_t> b; put32(b, v); return add(key, "=u32", b); }
    Message& s64(uint32_t key, int64_t v) { std::vector<uint8_t> b; put64(b, uint64_t(v)); return add(key, "=s64", b); }
    Message& plist(uint32_t key, const CfValue& v) { return add(key, "=pls", encode_bplist(v)); }
    Message& uuid_param(uint32_t key, const std::array<uint8_t, 16>& u) {
        return add(key, "=uui", std::vector<uint8_t>(u.begin(), u.end()));
    }
    bool get_s32(uint32_t key, int32_t& v) const {
        const auto* p = find(key, "=s32");
        if (!p || p->value.size() != 4) return false;
        v = int32_t(be32(p->value.data()));
        return true;
    }
    bool get_u32(uint32_t key, uint32_t& v) const {
        const auto* p = find(key, "=u32");
        if (!p || p->value.size() != 4) return false;
        v = be32(p->value.data());
        return true;
    }
    bool get_s64(uint32_t key, int64_t& v) const {
        const auto* p = find(key, "=s64");
        if (!p || p->value.size() != 8) return false;
        v = int64_t(uint64_t(be32(p->value.data())) << 32 | be32(p->value.data() + 4));
        return true;
    }
    bool get_plist(uint32_t key, CfValue& v) const {
        const auto* p = find(key, "=pls");
        if (!p) return false;
        if (p->value.empty()) { v = CfValue{}; return true; } // FigCreateCFDataFromCFPropertyList(NULL)
        std::string why;
        return decode_bplist(p->value.data(), p->value.size(), v, why);
    }
    bool get_uuid(uint32_t key, std::array<uint8_t, 16>& u) const {
        const auto* p = find(key, "=uui");
        if (!p || p->value.size() != 16) return false;
        std::memcpy(u.data(), p->value.data(), 16);
        return true;
    }

    // 'vtpv': size, type, then type, flags, guest UUID, reply identifier
    // (big-endian) and eight reserved bytes; each 'para' atom: key, a
    // four-character value tag and the value.
    std::vector<uint8_t> encode() const {
        std::vector<uint8_t> out;
        put32(out, 0x30);
        put32(out, fourcc("vtpv"));
        put32(out, type);
        put32(out, flags);
        out.insert(out.end(), uuid.begin(), uuid.end());
        put64(out, reply);
        put64(out, 0);
        for (const auto& p : params) {
            put32(out, uint32_t(16 + p.value.size()));
            put32(out, fourcc("para"));
            put32(out, p.key);
            out.insert(out.end(), p.tag.begin(), p.tag.end());
            out.insert(out.end(), p.value.begin(), p.value.end());
        }
        return out;
    }

    static bool parse(const uint8_t* data, size_t size, Message& m, std::string& why) {
        bool header = false;
        for (size_t at = 0; at + 8 <= size;) {
            const uint32_t length = be32(data + at), type = be32(data + at + 4);
            if (length < 8 || length > size - at) { why = "malformed atom"; return false; }
            if (type == fourcc("vtpv") && !header) {
                if (length < 0x30) { why = "short message header"; return false; }
                m.type = be32(data + at + 8);
                m.flags = be32(data + at + 12);
                std::memcpy(m.uuid.data(), data + at + 16, 16);
                m.reply = uint64_t(be32(data + at + 32)) << 32 | be32(data + at + 36);
                header = true;
            } else if (type == fourcc("para")) {
                if (length < 16) { why = "short parameter"; return false; }
                Param p{be32(data + at + 8), {}, std::vector<uint8_t>(data + at + 16, data + at + length)};
                std::memcpy(p.tag.data(), data + at + 12, 4);
                m.params.push_back(std::move(p));
            }
            at += length;
        }
        if (!header) { why = "no message header"; return false; }
        return true;
    }
};

namespace {

using Message = VideoToolboxConnection::Message;

struct Description {
    uint32_t codec = 0, width = 0, height = 0;
    std::vector<uint8_t> config;
    bool full_range = false;
    int matrix = 0; // ISO/IEC 23091-2 MatrixCoefficients, 0 when absent
};

// CMVideoFormatDescriptionCopyAsBigEndianImageDescriptionBlockBuffer: a
// QuickTime ImageDescription (86-byte header, then extension atoms).
bool parse_description(const std::vector<uint8_t>& d, Description& out, std::string& why) {
    if (d.size() < 86) { why = "short image description"; return false; }
    const uint32_t size = be32(d.data());
    if (size < 86 || size > d.size()) { why = "malformed image description size"; return false; }
    out.codec = be32(d.data() + 4);
    out.width = be16(d.data() + 32);
    out.height = be16(d.data() + 34);
    for (size_t at = 86; at + 8 <= size;) {
        const uint32_t length = be32(d.data() + at), type = be32(d.data() + at + 4);
        if (length < 8 || length > size - at) break; // CoreMedia tolerates a trailing terminator
        const uint8_t* body = d.data() + at + 8;
        const size_t body_size = length - 8;
        if ((type == fourcc("avcC") && out.codec == fourcc("avc1")) ||
            (type == fourcc("hvcC") && (out.codec == fourcc("hvc1") || out.codec == fourcc("hev1"))))
            out.config.assign(body, body + body_size);
        if (type == fourcc("colr")) {
            if (const auto color=video_color::read_colr({body,body_size})) {
                out.matrix=color->matrix;
                out.full_range=color->full_range;
            }
        }
        at += length;
    }
    if (out.config.empty()) { why = "image description has no decoder configuration atom"; return false; }
    return true;
}

// The VideoToolbox serialization of one CMSampleBuffer
// (VTParavirtualizationCreateSerializedAtomDataBlockBufferForSampleBuffer,
// 0x1987e7de4): an 'sbuf' atom of child atoms with native-endian payloads.
bool parse_sample(const std::vector<uint8_t>& blob, std::span<const uint8_t>& data, std::string& why) {
    if (blob.size() < 8 || be32(blob.data() + 4) != fourcc("sbuf") || be32(blob.data()) > blob.size() ||
        be32(blob.data()) < 8) { why = "malformed serialized sample buffer"; return false; }
    const size_t end = be32(blob.data());
    uint32_t samples = 0;
    bool have_count = false;
    for (size_t at = 8; at + 8 <= end;) {
        const uint32_t length = be32(blob.data() + at), type = be32(blob.data() + at + 4);
        if (length < 8 || length > end - at) { why = "malformed sample buffer atom"; return false; }
        const uint8_t* body = blob.data() + at + 8;
        const size_t body_size = length - 8;
        if (type == fourcc("sdat")) data = {body, body_size};
        else if (type == fourcc("nsmp") && body_size == 4) {
            std::memcpy(&samples, body, 4);
            have_count = true;
        } else if (type == fourcc("crpt")) { why = "encrypted sample buffers"; return false; }
        at += length;
    }
    if (have_count && samples > 1) { why = "sample buffers with " + std::to_string(samples) + " video samples"; return false; }
    return true;
}

// Writes a decoded NV12 frame into an IOSurface described by the 21D61
// IOSurfaceRootUserClient record (iosurface.cpp): pixel format +0x30, plane
// count +0x38, plane records of 0x80 bytes from +0x68 (width +0, height +4,
// offset +0xc, bytes per row +0x10); a single-plane surface uses width
// +0x20, height +0x24, bytes per row +0x28 and offset +0x2c.
bool write_frame(const SurfaceObject& surface, const HostVideoDecoder::Frame& frame, int matrix, bool full_range,
                 std::string& why) {
    const auto& d = surface.description;
    auto u32 = [&](size_t at) { uint32_t v; std::memcpy(&v, d.data() + at, 4); return v; };
    if (!surface.storage || !surface.storage->pixels) { why = "surface without host storage"; return false; }
    uint8_t* base = surface.storage->pixels;
    const uint64_t limit = surface.storage->pixel_size;
    const uint32_t format = u32(0x30), planes = u32(0x38);
    auto fits = [&](uint64_t offset, uint64_t pitch, uint64_t rows, uint64_t row_bytes) {
        return rows && row_bytes <= pitch && offset <= limit && pitch * (rows - 1) + row_bytes <= limit - offset;
    };
    const bool deep = format == fourcc("x420") || format == fourcc("xf20");
    if (deep != (frame.sample > 1)) {
        why = "pixel buffer format '" + fourcc_text(format) + "' for a picture of " + std::to_string(frame.sample * 8) + " bit samples";
        return false;
    }
    if (deep || format == fourcc("420v") || format == fourcc("420f")) {
        if (planes < 2) { why = "biplanar surface without two planes"; return false; }
        if (!video_nv12::write(frame,base,limit,video_nv12::describe(d.data()),format==fourcc("420f") || format==fourcc("xf20"))) {
            why = "surface planes outside its storage";
            return false;
        }
        return true;
    }
    if (format == fourcc("BGRA")) {
        const uint32_t w = std::min(u32(0x20), frame.width), h = std::min(u32(0x24), frame.height);
        const uint64_t pitch = u32(0x28), offset = u32(0x2c);
        if (!fits(offset, pitch, h, uint64_t(w) * 4)) { why = "surface rows outside its storage"; return false; }
        video_color::nv12_to_bgra(frame,w,h,base+offset,pitch,{matrix,full_range});
        return true;
    }
    why = "pixel buffer format '" + fourcc_text(format) + "'";
    return false;
}

constexpr uint32_t key(const char (&s)[5]) { return fourcc(s); }

} // namespace

struct VideoToolboxConnection::Decoder : std::enable_shared_from_this<VideoToolboxConnection::Decoder> {
    enum class Kind { Start, Decode, Finish, Invalidate };
    struct Command {
        Kind kind;
        Message message;
        std::vector<uint8_t> sample;
        int64_t frame = 0;
        uint32_t flags = 0;
    };

    std::weak_ptr<VideoToolboxConnection> connection;
    std::array<uint8_t, 16> uuid{};
    uint32_t codec = 0;
    bool trace = false;
    const bool cost = std::getenv("IPA_TRACE_VIDEO_COST") != nullptr;
    using Clock = std::chrono::steady_clock;

    // Order: domain, writing, mutex. Only stop needs both decoder locks.
    // Enqueuing another command under the domain lock need not wait for
    // the previous picture's copy or color conversion.
    std::mutex writing, mutex;
    std::condition_variable wake;
    std::deque<Command> commands;
    std::map<uint64_t, Message> replies;
    std::set<uint64_t> given_up; // answers to these come too late
    bool stopped = false; // write under both locks, read under either

    // Parts of a request split by DecodeFrame; under the domain mutex.
    bool assembling = false;
    int64_t part_frame = 0;
    uint32_t part_flags = 0;
    std::vector<uint8_t> parts;

    // Worker thread only.
    std::unique_ptr<HostVideoDecoder> host;
    Description format;
    struct InFlight { int64_t frame; uint32_t flags; };
    std::map<int64_t, InFlight> in_flight;
    int64_t next_key = 0;
    uint64_t next_reply = 1;

    void push(Command c) {
        std::lock_guard lock(mutex);
        commands.push_back(std::move(c));
        wake.notify_all();
    }

    void stop() {
        std::lock_guard copy(writing);
        std::lock_guard lock(mutex);
        stopped = true;
        wake.notify_all();
    }

    bool post(const Message& m) {
        auto c = connection.lock();
        return c && c->post_from_decoder(m,*this);
    }

    void fail(const std::string& why) {
        if (auto c = connection.lock()) {
            std::lock_guard lock(*c->host_.domain_mutex);
            if (c->is_current_decoder(*this)) {
                std::fprintf(stderr, "[vt] decoder %s stopped: %s\n", uuid_text(uuid).c_str(), why.c_str());
                if (c->host_.stop) c->host_.stop("VideoToolbox paravirtualized decoder: " + why);
            }
        }
        stop();
    }

    void run() {
        for (;;) {
            Command c;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return stopped || !commands.empty(); });
                if (stopped) break;
                c = std::move(commands.front());
                commands.pop_front();
            }
            if (!handle(c)) break;
        }
        host.reset(); // on this thread: the decoder's COM apartment
    }

    bool handle(Command& c) {
        switch (c.kind) {
        case Kind::Start: return start(c.message);
        case Kind::Decode: return decode(c);
        case Kind::Finish: return finish(c.message);
        case Kind::Invalidate: {
            if (host) host->flush();
            in_flight.clear();
            Message r = c.message.answer(kHostReply);
            r.s32(key(",err"), 0);
            return post(r);
        }
        }
        return false;
    }

    bool start(const Message& m) {
        Message r = m.answer(kHostReply);
        const auto* fds = m.find(key(",fds"), "=fds");
        std::string why;
        Description d;
        int32_t status = 0;
        if (!fds || !parse_description(fds->value, d, why)) status = kUnsupportedDataFormat;
        else if (d.codec != codec) { status = kUnsupportedDataFormat; why = "format description for another codec"; }
        else {
            host.reset();
            bool unsupported_format = false;
            host = HostVideoDecoder::create(d.codec, d.config, d.width, d.height, why, &unsupported_format);
            if (!host) status = unsupported_format ? kUnsupportedDataFormat : kMalfunction;
            else host->allow_mapped_frames();
        }
        if (status) std::fprintf(stderr, "[vt] decoder session '%s' not started: %s\n", fourcc_text(codec).c_str(), why.c_str());
        else {
            format = d;
            in_flight.clear();
            // VTDecoderSessionSetPixelBufferAttributes from the host's 'Dpba'
            // (0x198815c68): the host writes NV12 or BGRA, for ten bit video
            // P010. VideoToolbox converts them when the App wants another.
            const bool deep = host->deep();
            std::vector<CfValue> written{CfValue::number(deep ? (d.full_range ? fourcc("xf20") : fourcc("x420"))
                                                              : d.full_range ? fourcc("420f") : fourcc("420v"))};
            if (!deep) written.push_back(CfValue::number(fourcc("BGRA")));
            CfValue formats = CfValue::array(std::move(written));
            CfValue attributes = CfValue::dictionary();
            attributes.set("PixelFormatType", formats);
            attributes.set("Width", CfValue::number(d.width));
            attributes.set("Height", CfValue::number(d.height));
            attributes.set("IOSurfaceProperties", CfValue::dictionary());
            Message pba;
            pba.type = kBufferAttributes;
            pba.uuid = uuid;
            pba.plist(key(",pba"), attributes);
            if (!post(pba)) return false;
            if (trace) std::fprintf(stderr, "[vt] decoder session '%s' %ux%u\n", fourcc_text(codec).c_str(), d.width, d.height);
        }
        r.s32(key(",err"), status);
        return post(r);
    }

    bool decode(Command& c) {
        Message r = c.message.answer(kHostReply);
        // The command owns the snapshot until decode returns. The host
        // decoder copies any access units it needs for later replay.
        std::span<const uint8_t> data;
        std::string why;
        int32_t status = 0;
        std::vector<HostVideoDecoder::Frame> frames;
        if (!host) status = kMalfunction;
        else if (!parse_sample(c.sample, data, why)) {
            fail(why);
            return false;
        } else if (data.empty()) status = kBadData;
        else {
            const int64_t k = next_key++;
            in_flight[k] = {c.frame, c.flags};
            const auto before = cost ? Clock::now() : Clock::time_point{};
            if (!host->decode(data.data(), data.size(), k, frames, why)) {
                in_flight.erase(k);
                status = kBadData;
                if (trace) std::fprintf(stderr, "[vt] frame %lld not decoded: %s\n", (long long)c.frame, why.c_str());
            }
            if (cost) std::fprintf(stderr, "[video-decode] key=%lld count=%zu mapped=%d us=%lld\n",
                (long long)k, frames.size(), int(!frames.empty() && frames.front().mapped),
                (long long)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-before).count());
        }
        // The guest waits for this reply (1 s) on the decoding thread. Without
        // the asynchronous flag the frame has been given out when the decoder
        // returns: vtDecompressionDuctDecodeSingleFrame (0x19859fc30) looks for
        // it, and vtDecompressionSessionRemote_DecodeFrameCommon (0x1988a6120)
        // calls the App back for what is there and returns. A player may take
        // the time of a frame from the call that is under way (ijkplayer does).
        if (std::getenv("IPA_TRACE_VT_DELAY"))
            std::fprintf(stderr, "[vt-delay] input=%lld flags=%u count=%zu pending=%zu status=%d\n",
                         (long long)c.frame, c.flags, frames.size(), in_flight.size(), status);
        r.s32(key(",err"), status);
        r.u32(key(",inf"), status ? 0 : (c.flags & kAsynchronous));
        if (!(c.flags & kAsynchronous)) return emit(frames, true) && post(r);
        return post(r) && emit(frames, false);
    }

    bool finish(const Message& m) {
        std::vector<HostVideoDecoder::Frame> frames;
        std::string why;
        if (host && !host->drain(frames, why)) {
            fail(why);
            return false;
        }
        if (std::getenv("IPA_TRACE_VT_DELAY"))
            std::fprintf(stderr, "[vt-delay] drain count=%zu pending=%zu\n", frames.size(), in_flight.size());
        if (!emit(frames, true)) return false;
        // Frames the decoder will never output (references missing, or
        // undecodable data the MFT skipped) are reported as dropped.
        while (!in_flight.empty()) {
            const auto it = in_flight.begin();
            const int64_t frame = it->second.frame;
            in_flight.erase(it);
            if (!emit_without_image(frame, 0, kFrameDropped, true)) return false;
        }
        Message r = m.answer(kHostReply);
        r.s32(key(",err"), 0);
        return post(r);
    }

    // The guest's answer to a request that has to have one: false when the
    // decoder is stopped, no answer when none came.
    bool wait_reply(uint64_t reply, std::optional<Message>& answer) {
        std::unique_lock lock(mutex);
        // Each side waits one second for an answer (VTParavirtualizationReplyClerkWaitForReply 0x19898350c) and then goes on
        // without it. A guest that has done so on a busy machine invalidates its session and removes the handler of its
        // messages: this answer never comes. The longer time here only helps a slow guest.
        const auto invalidated = [&] {
            return std::any_of(commands.begin(), commands.end(), [](const Command& c) { return c.kind == Kind::Invalidate; });
        };
        wake.wait_for(lock, std::chrono::seconds(10), [&] { return stopped || replies.count(reply) || invalidated(); });
        if (stopped) return false;
        if (const auto found = replies.find(reply); found != replies.end()) {
            answer = std::move(found->second);
            replies.erase(found);
            return true;
        }
        given_up.insert(reply);
        if (!invalidated()) std::fprintf(stderr, "[vt] decoder %s: no answer to request %llu within 10 s\n",
                                         uuid_text(uuid).c_str(), (unsigned long long)reply);
        return true;
    }

    // Messages to a guest run on the decoder's queue, replies to its requests
    // at once (0x1989865a0): a decoder reply that has to come behind a frame
    // waits for the answer to 'Demt', made after VTDecoderSessionEmitDecodedFrame
    // (0x1988165ec..0x198816628).
    bool post_frame(Message& e, bool taken) {
        if (taken) {
            e.flags = kWantsReply;
            e.reply = next_reply++;
        }
        std::optional<Message> answer;
        return post(e) && (!taken || wait_reply(e.reply, answer));
    }

    bool emit_without_image(int64_t frame, int32_t status, uint32_t info, bool taken) {
        Message e;
        e.type = kEmitFrame;
        e.uuid = uuid;
        e.s64(key(",frm"), frame).s32(key(",err"), status).u32(key(",inf"), info).s32(key(",fil"), 0);
        return post_frame(e, taken);
    }

    // `taken`: only return once the guest has the frames.
    bool emit(std::vector<HostVideoDecoder::Frame>& frames, bool taken) {
        for (auto& f : frames) {
            const auto it = in_flight.find(f.key);
            if (it == in_flight.end()) {
                fail("decoder output for an unknown timestamp " + std::to_string(f.key));
                return false;
            }
            const InFlight entry = it->second;
            in_flight.erase(it);
            // H.264 and HEVC reorder at most 16 frames; older inputs the
            // decoder skipped are not coming.
            while (!in_flight.empty() && in_flight.begin()->first + 32 < f.key) {
                const int64_t lost = in_flight.begin()->second.frame;
                in_flight.erase(in_flight.begin());
                if (!emit_without_image(lost, 0, kFrameDropped, taken)) return false;
            }
            if (entry.flags & kDoNotOutputFrame) {
                if (!emit_without_image(entry.frame, 0, kFrameDropped, taken)) return false;
                continue;
            }
            if (!deliver(entry.frame, f, taken)) return false;
        }
        return true;
    }

    // 'Dbuf' asks the guest for a pixel buffer of the session's pool
    // (VTDecoderSessionCreatePixelBuffer); its reply carries the IOSurface.
    bool deliver(int64_t frame, const HostVideoDecoder::Frame& image, bool taken) {
        Message request;
        request.type = kRequestBuffer;
        request.flags = kWantsReply;
        request.uuid = uuid;
        request.reply = next_reply++;
        request.s64(key(",frm"), frame);
        if (!post(request)) return false;
        std::optional<Message> given;
        if (!wait_reply(request.reply, given)) return false;
        if (!given) return emit_without_image(frame, kMalfunction, kFrameDropped, taken);
        const Message& answer = *given;
        int32_t status = 0;
        answer.get_s32(key(",err"), status);
        std::array<uint8_t, 16> buffer{};
        const bool named = answer.get_uuid(key(",uui"), buffer);
        if (status || !named || answer.surfaces.empty()) {
            if (trace) std::fprintf(stderr, "[vt] frame %lld: no pixel buffer (status %d)\n", (long long)frame, status);
            return emit_without_image(frame, status ? status : kMalfunction, 0, taken);
        }
        std::shared_ptr<SurfaceObject> surface;
        if (auto c = connection.lock()) {
            std::lock_guard lock(*c->host_.domain_mutex);
            if (!c->is_current_decoder(*this)) return false;
            surface = c->host_.surface(answer.surfaces[0]);
        }
        std::string why;
        bool written=false;
        const auto before = cost ? Clock::now() : Clock::time_point{};
        {
            // A normal close waits only for a copy already in progress, not
            // for the decoder or a buffer reply. Do not start a copy afterward.
            std::lock_guard lock(writing);
            if (stopped) return false;
            written=surface && write_frame(*surface,image,format.matrix,format.full_range,why);
        }
        if (cost) std::fprintf(stderr, "[video-write] key=%lld us=%lld\n", (long long)image.key,
            (long long)std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-before).count());
        if (!written) {
            fail(surface ? why : "pixel buffer surface " + std::to_string(answer.surfaces[0]) + " does not exist");
            return false;
        }
        Message e;
        e.type = kEmitFrame;
        e.uuid = uuid;
        e.s64(key(",frm"), frame).s32(key(",err"), 0).u32(key(",inf"), 0).s32(key(",fil"), 0);
        e.uuid_param(key(",uui"), buffer);
        return post_frame(e, taken);
    }
};

namespace {
constexpr uint32_t kNewEncoder = key("+enc"), kEndEncoder = key("-enc"), kStartEncoder = key("esta"),
    kEncoderProps = key("esup"), kEncoderGet = key("ecop"), kEncoderSet = key("eset"),
    kPrepareEncoder = key("epfr"), kEncode = key("efrm"), kComplete = key("ecfr"),
    kCancelEncoder = key("einv"), kEncodeAttributes = key("Epba"), kEncoded = key("Eemt");
constexpr int32_t kInvalidParam = -12902, kInvalidSession = -12903, kNoEncoder = -12908,
    kEncoderFailure = -12912, kBusyEncoder = -12915;
constexpr uint32_t kHostRequest = 2;
constexpr char kEncoderID[] = "org.ipaworkbench.MediaFoundation.avc1";

bool read_time(const Message& m, uint32_t field, vt_encode::Time& time) {
    const auto* p = m.find(field, "=tim");
    if (!p || p->value.size() != 24) return false;
    const auto* b = p->value.data();
    time = {int64_t(uint64_t(be32(b)) << 32 | be32(b+4)), int32_t(be32(b+8)), be32(b+12),
            int64_t(uint64_t(be32(b+16)) << 32 | be32(b+20))};
    return true;
}
} // namespace

// See native/VT_ENCODER.md for the 21D61 guest protocol. A session has
// one FIFO, including its property changes, output and completion fences.
struct VideoToolboxConnection::Encoder {
    using UUID = std::array<uint8_t, 16>;
    struct Command {
        Message request;
        std::shared_ptr<SurfaceObject> surface;
        UUID buffer{};
        int64_t frame = 0;
        vt_encode::Time pts{}, duration{};
        bool force = false;
    };

    UUID uuid{};
    std::weak_ptr<VideoToolboxConnection> connection;
    // Lock order: IPC domain, mutex. Neither is held for pixel reads,
    // COM calls, or while waiting for the guest to consume an output.
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Command> commands;
    std::deque<Message> deferred; // acceptances of the newest queued frames
    size_t accepted = 5;          // queued frames that may be accepted
    bool stopped = false, cancelling = false;
    uint64_t serial = 0, waiting = 0;
    uint32_t expected = 0;
    int32_t returned = 0;
    // Worker only.
    vt_encode::Sequence sequence;
    std::deque<Command> pending;
    int32_t failure = 0;

    void stop() {
        std::lock_guard lock(mutex);
        stopped = true;
        wake.notify_all();
    }

    void reply(const Message& m) {
        std::lock_guard lock(mutex);
        if (!waiting || m.reply != waiting || m.type != expected) return;
        if (!m.get_s32(key(",err"), returned)) returned = kEncoderFailure;
        waiting = 0;
        wake.notify_all();
    }

    // Under the domain lock. Keep the original surface alive until the
    // worker reads it. The guest retains the pixel buffer through Eemt
    // (0x19880f34c). Never map an ID again after it can be recycled.
    void submit(VideoToolboxConnection& c, Message&& m, std::string& why) {
        if (m.flags & kGuestReply) return reply(m);
        Command work;
        Message ack = m.answer(kHostReply);
        int32_t error = 0;
        if (m.type == kEncode) {
            if (m.surfaces.size() == 1) work.surface = c.host_.surface(m.surfaces[0]);
            CfValue options;
            if (!work.surface || !m.get_s64(key(",frm"), work.frame) || !m.get_uuid(key(",uui"), work.buffer) ||
                !read_time(m, key(",pts"), work.pts) || !work.pts.numeric() ||
                !read_time(m, key(",dur"), work.duration) ||
                (m.find(key(",fpr"), "=pls") && !m.get_plist(key(",fpr"), options))) error = kInvalidParam;
            if (const auto* force = options.find("EncoderForceKeyframe")) work.force = force->boolean;
        }
        std::lock_guard lock(mutex);
        if (m.type == kCancelEncoder && !cancelling) {
            cancelling = true;
        } else if (cancelling) error = kInvalidSession;
        else if (commands.size() >= 64) error = kBusyEncoder;
        if (!error) {
            if (m.type == kEncode) m.params.clear(); // parsed, retain just the submission header
            work.request = std::move(m);
            commands.push_back(std::move(work));
            wake.notify_one();
            if (ack.type != kEncode) return;
        }
        ack.s32(key(",err"), error);
        if (ack.type == kEncode) ack.u32(key(",inf"), error ? 0 : kAsynchronous);
        // Several threads may encode into one session. Each waits for its own
        // acceptance until a slot opens, in order. No wait on the IOKit
        // thread or under the domain lock.
        if (!error && (!deferred.empty() || commands.size() > accepted)) deferred.push_back(std::move(ack));
        else c.reply_now(ack, why);
    }

    // A request to the guest ends with its session. An answer is still due.
    bool post(const Message& m) {
        auto c = connection.lock();
        if (!c) return false;
        std::unique_lock lock(*c->host_.domain_mutex);
        for (;;) {
            const auto it = c->encoders_.find(uuid);
            if (c->closed_ || it == c->encoders_.end() || it->second.get() != this) return false;
            if (!(m.flags & kHostReply)) {
                std::lock_guard session(mutex);
                if (stopped || cancelling) return false;
            }
            std::string why;
            if (c->post_locked(m, why)) return true;
            if (!why.empty()) return false;
            c->space_.wait_for(lock, std::chrono::milliseconds(20));
        }
    }

    // The guest sends its reply *after* SetPixelBufferAttributes or
    // EmitEncodedFrame. A subsequent CompleteFrames must not overtake it.
    int32_t request(Message& m, std::span<const uint8_t> sample = {}) {
        {
            std::lock_guard lock(mutex);
            if (stopped || cancelling) return kInvalidSession;
            m.reply = waiting = ++serial;
            expected = m.type;
        }
        m.uuid = uuid;
        m.flags = kHostRequest;
        if (sample.empty()) {
            if (!post(m)) return kInvalidSession;
        } else {
            // 0x19898578c advances directly from the end of sbf to
            // the next vtpv header. Keep sbf last in every fragment.
            while (!sample.empty()) {
                const size_t n = std::min(sample.size(), kMaxHostMessage - 256);
                m.add(key(",sbf"), "=sbf", {sample.begin(), sample.begin()+n});
                sample = sample.subspan(n);
                m.flags = sample.empty() ? kHostRequest : kMoreParts;
                if (!post(m)) return kInvalidSession;
                m.params.clear();
            }
        }
        std::unique_lock lock(mutex);
        // No time limit: a suspended App answers when it runs again. Its exit
        // closes the connection, which stops this session.
        const auto done = [&] { return stopped || cancelling || !waiting; };
        if (!wake.wait_for(lock, std::chrono::seconds(2), done)) {
            std::fprintf(stderr, "[vt] still waiting for the guest's reply to %s\n", fourcc_text(m.type).c_str());
            wake.wait(lock, done);
        }
        if (!waiting) return returned;
        waiting = 0;
        return kEncoderFailure;
    }

    int32_t start(const Message& m) {
        auto& s = sequence.config.settings;
        const auto* size = m.find(key(",vdi"), "=wxh");
        if (!size || size->value.size() != 8 || s.width) return kInvalidParam;
        const auto w = be32(size->value.data()), h = be32(size->value.data()+4);
        if (!w || !h || ((w|h)&1) || w > 4096 || h > 4096 || w*h > 4096*2304) return kInvalidParam;
        s.width = w;
        s.height = h;
        CfValue attrs = CfValue::dictionary();
        attrs.set("PixelFormatType", CfValue::array({CfValue::number(key("420v")), CfValue::number(key("420f")),
                                                    CfValue::number(key("BGRA"))}));
        attrs.set("Width", CfValue::number(w)).set("Height", CfValue::number(h));
        Message pba;
        pba.type = kEncodeAttributes;
        pba.plist(key(",pba"), attrs);
        const auto err = request(pba);
        if (err) s.width = s.height = 0; // not started
        return err;
    }

    int32_t handle(const Message& m, Message& r) {
        auto& config = sequence.config;
        switch (m.type) {
        case kNewEncoder: {
            r.u32(key(",ver"), 3);
            int32_t codec = 0;
            CfValue id;
            if (!m.get_s32(key(",cod"), codec) || codec != key("avc1") ||
                (m.get_plist(key(",cid"), id) && id.type != CfValue::Type::Null && id.string != kEncoderID) ||
                !HostVideoEncoder::available()) return kNoEncoder;
            return 0;
        }
        case kStartEncoder: return start(m);
        case kEncoderProps:
            r.plist(key(",sup"), vt_encode::Config::supported());
            return 0;
        case kEncoderGet:
        case kEncoderSet: {
            CfValue name, value;
            if (!m.get_plist(key(",key"), name) || name.type != CfValue::Type::String) return kInvalidParam;
            const auto* old = config.properties.find(name.string);
            if (!old) return kPropertyNotSupported;
            if (m.type == kEncoderGet) {
                if (name.string == "UsingHardwareAcceleratedVideoEncoder" && sequence.host)
                    r.plist(key(",val"), CfValue::flag(sequence.host->hardware()));
                else r.plist(key(",val"), *old);
                return 0;
            }
            if (!m.get_plist(key(",val"), value)) return kInvalidParam;
            auto next = config;
            if (const auto err = next.set(name.string, value)) return err;
            if (sequence.host && name.string != "MaxKeyFrameInterval" && name.string != "MaxKeyFrameIntervalDuration" &&
                name.string != "AllowFrameReordering") {
                // Live streams steer the average every second or so: keep the sequence.
                if (name.string != "AverageBitRate" || !sequence.host->set_bitrate(next.normalized().bitrate)) {
                    if (!pending.empty() && !drain()) return kEncoderFailure;
                    auto changed = HostVideoEncoder::create(next.normalized());
                    if (!changed) return kPropertyNotSupported;
                    sequence.host = std::move(changed);
                    sequence.last_idr = {};
                }
            }
            config = std::move(next);
            return 0;
        }
        case kPrepareEncoder: return config.settings.width && sequence.prepare() ? 0 : kEncoderFailure;
        case kComplete:
            // This no-reordering encoder emits every accepted frame in
            // order. A FIFO fence covers both numeric and invalid cutoffs.
            drain();
            return failure;
        case kCancelEncoder:
            pending.clear();
            sequence.host.reset();
            return 0;
        default: return kPropertyNotSupported;
        }
    }

    void emit(const Command& c, const HostVideoEncoder::Picture& picture, int32_t error) {
        const auto& s = sequence.config.settings;
        Message out;
        out.type = kEncoded;
        out.s64(key(",frm"), c.frame).s32(key(",err"), error).u32(key(",efl"), kAsynchronous);
        out.uuid_param(key(",uui"), c.buffer);
        // 0x19880e7ac requires a CMSampleBuffer even on error.
        // 0x1985a7344 discards that buffer when the status is nonzero.
        const HostVideoEncoder::Picture empty;
        const auto sample = vt_encode::sample(error ? empty : picture, s.width, s.height, c.pts, c.duration);
        if (const auto err = request(out, sample)) failure = err;
    }

    // The Microsoft MFT may require more than one input even in
    // low-latency mode. With no B pictures, output order is input order.
    void deliver(const std::vector<HostVideoEncoder::Picture>& pictures) {
        for (const auto& picture : pictures) {
            if (pending.empty()) { failure = kEncoderFailure; break; }
            auto& c = pending.front();
            if (c.force && !picture.idr) failure = kEncoderFailure;
            emit(c, picture, failure);
            pending.pop_front();
        }
        while (failure && !pending.empty()) {
            emit(pending.front(), {}, failure);
            pending.pop_front();
        }
    }

    bool drain() {
        if (pending.empty()) return !failure;
        std::vector<HostVideoEncoder::Picture> pictures;
        if (!sequence.host || !sequence.host->drain(pictures) || pictures.size() != pending.size())
            failure = kEncoderFailure;
        sequence.host.reset(); // a new sequence starts with an IDR
        sequence.last_idr = {};
        deliver(pictures);
        return !failure;
    }

    void encode(Command&& c) {
        std::vector<HostVideoEncoder::Picture> pictures;
        std::vector<uint8_t> pixels;
        if (!failure && !sequence.read(*c.surface, c.pts, c.duration, pixels)) {
            // Only this frame is lost. Those before it come out first.
            std::fprintf(stderr, "[vt] frame at %lld/%d cannot be read\n", (long long)c.pts.value, c.pts.scale);
            c.surface.reset();
            if (drain()) return emit(c, {}, kInvalidParam);
        }
        if (!failure && !sequence.encode(pixels, c.pts, c.duration, c.force, pictures)) {
            failure = kEncoderFailure;
            std::fprintf(stderr, "[vt] encoding failed at %lld/%d\n", (long long)c.pts.value, c.pts.scale);
        }
        c.surface.reset();
        pending.push_back(std::move(c));
        deliver(pictures);
        if (pending.size() >= 6) drain();
    }

    void run() {
        for (;;) {
            Command c;
            std::vector<Message> acks;
            bool cancel;
            {
                std::unique_lock lock(mutex);
                wake.wait(lock, [&] { return stopped || !commands.empty(); });
                if (stopped) break;
                c = std::move(commands.front());
                commands.pop_front();
                while (!deferred.empty() && commands.size() - deferred.size() < accepted) {
                    acks.push_back(std::move(deferred.front()));
                    deferred.pop_front();
                }
                cancel = cancelling;
            }
            if (!std::all_of(acks.begin(), acks.end(), [&](const Message& m) { return post(m); })) break;
            if (c.request.type == kEncode) {
                if (cancel) continue;
                const auto before = std::chrono::steady_clock::now();
                encode(std::move(c));
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-before).count();
                // The guest waits one second for CompleteFrames as well
                // (0x19898350c). What is queued has to come out before.
                std::lock_guard lock(mutex);
                accepted = std::clamp<size_t>(ms > 50 ? size_t(250/ms) : accepted + 1, 1, 5);
            } else {
                auto r = c.request.answer(kHostReply);
                const auto error = handle(c.request, r);
                if (!post(r.s32(key(",err"), error))) break;
            }
        }
        sequence.host.reset();
    }
};


VideoToolboxConnection::VideoToolboxConnection(Host host) : host_(std::move(host)) {}

VideoToolboxConnection::~VideoToolboxConnection() {
    for (auto& [_, e] : encoders_) e->stop();
    for (auto& [_, d] : decoders_) d->stop();
}

void VideoToolboxConnection::close() {
    closed_ = true;
    for (auto& [_, e] : encoders_) e->stop();
    for (auto& [_, d] : decoders_) d->stop();
    encoders_.clear();
    decoders_.clear();
    space_.notify_all();
}

int32_t VideoToolboxConnection::map_buffers(GuestMemory& memory, uint64_t size, std::array<uint64_t, 3>& out) {
    if (closed_) return kIOReturnNotOpen;
    if (!size || size > (uint64_t(64) << 20)) return kIOReturnBadArgument;
    if (!queue_.address) {
        if (!map_shared_region(memory, kQueueRegion, "vt-paravirt:queue", queue_)) return kIOReturnNoMemory;
        // IODataQueueMemory: queueSize, head, tail, then entries.
        const uint32_t capacity = uint32_t(queue_.size - 12);
        std::memcpy(queue_.host, &capacity, 4);
    }
    if (!send_buffer_.address || size > send_buffer_.size) {
        SharedRegion buffer;
        if (!map_shared_region(memory, size, "vt-paravirt:send", buffer)) return kIOReturnNoMemory;
        if (send_buffer_.address) unmap_shared_region(memory, send_buffer_);
        send_buffer_ = std::move(buffer);
    }
    out = {send_buffer_.size, send_buffer_.address, queue_.address};
    return 0;
}

int32_t VideoToolboxConnection::register_guest(const uint8_t* uuid, bool add) {
    if (closed_) return kIOReturnNotOpen;
    std::array<uint8_t, 16> u;
    std::memcpy(u.data(), uuid, 16);
    if (add) guests_.insert(u);
    else {
        guests_.erase(u);
        if (auto it = encoders_.find(u); it != encoders_.end()) {
            it->second->stop();
            encoders_.erase(it);
            space_.notify_all();
        }
    }
    if (host_.trace) std::fprintf(stderr, "[vt] %s guest %s\n", add ? "register" : "deregister", uuid_text(u).c_str());
    return 0;
}

void VideoToolboxConnection::drained() { space_.notify_all(); }

bool VideoToolboxConnection::post_locked(const Message& m, std::string& why) {
    if (!queue_.host) { why = "host message before the data queue exists"; return false; }
    const auto bytes = m.encode();
    if (bytes.size() > kMaxHostMessage) { why = "host message larger than the guest dequeue buffer"; return false; }
    // xnu-10002.81.5 IOSharedDataQueue::enqueue.
    uint8_t* q = queue_.host;
    const uint32_t capacity = uint32_t(queue_.size - 12);
    std::atomic_ref<uint32_t> head_ref(*reinterpret_cast<uint32_t*>(q + 4)), tail_ref(*reinterpret_cast<uint32_t*>(q + 8));
    const uint32_t tail = tail_ref.load(std::memory_order_relaxed);
    uint32_t head = head_ref.load(std::memory_order_acquire);
    const uint32_t data_size = uint32_t(bytes.size()), entry = data_size + 4;
    uint8_t* entries = q + 12;
    if (tail > capacity || head > capacity) { why = "corrupted data queue"; return false; }
    // Leave space for the small synchronous replies that cannot wait
    // under the IPC lock while a large encoded frame is being dequeued.
    if (m.type == kEncoded) {
        const uint32_t room = tail >= head ? capacity - tail + head : head - tail;
        const uint32_t wrap = tail >= head && tail + entry > capacity ? capacity - tail : 0;
        if (room < entry + wrap + 4096) return false;
    }
    uint32_t new_tail;
    if (tail >= head) {
        if (tail + entry <= capacity) {
            std::memcpy(entries + tail, &data_size, 4);
            std::memcpy(entries + tail + 4, bytes.data(), data_size);
            new_tail = tail + entry;
        } else if (head > entry) {
            std::memcpy(entries, &data_size, 4);
            if (capacity - tail >= 4) std::memcpy(entries + tail, &data_size, 4);
            std::memcpy(entries + 4, bytes.data(), data_size);
            new_tail = entry;
        } else return false;
    } else if (head - tail > entry) {
        std::memcpy(entries + tail, &data_size, 4);
        std::memcpy(entries + tail + 4, bytes.data(), data_size);
        new_tail = tail + entry;
    } else return false;
    tail_ref.store(new_tail, std::memory_order_release);
    if (tail != head) {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        head = head_ref.load(std::memory_order_relaxed);
    }
    static const bool encode_trace = std::getenv("IPA_TRACE_VT_ENCODER") != nullptr;
    if (host_.trace || encode_trace)
        std::fprintf(stderr, "[vt] -> '%s' flags=%#x guest=%s reply=%llu (%zu bytes)\n", fourcc_text(m.type).c_str(),
                     m.flags, uuid_text(m.uuid).c_str(), (unsigned long long)m.reply, bytes.size());
    if (tail == head && host_.notify) host_.notify();
    return true;
}

bool VideoToolboxConnection::is_current_decoder(const Decoder& decoder) const {
    if (closed_) return false;
    const auto it=decoders_.find(decoder.uuid);
    return it!=decoders_.end() && it->second.get()==&decoder;
}

bool VideoToolboxConnection::post_from_decoder(const Message& m,const Decoder& decoder) {
    std::unique_lock lock(*host_.domain_mutex);
    for (;;) {
        // A worker may finish a decode after its session was retired, or may
        // have been waiting for outbound space when the session was closed.
        if (!is_current_decoder(decoder)) return false;
        std::string why;
        if (post_locked(m, why)) return true;
        if (!why.empty()) {
            if (host_.stop) host_.stop("VideoToolbox paravirtualization: " + why);
            return false;
        }
        space_.wait_for(lock, std::chrono::milliseconds(20));
    }
}

bool VideoToolboxConnection::reply_now(const Message& reply, std::string& unsupported) {
    std::string why;
    if (post_locked(reply, why)) return true;
    unsupported = why.empty() ? "VideoToolbox paravirtualization data queue is full" : why;
    return false;
}

void VideoToolboxConnection::route_buffer_reply(Message&& m) {
    // Replies to 'Dbuf', and to 'Demt' where one was asked for, wake the
    // decoder thread.
    if (m.type!=kRequestBuffer && m.type!=kEmitFrame) return;
    const auto found=decoders_.find(m.uuid);
    if (found==decoders_.end()) return;
    auto& decoder=found->second;
    std::lock_guard lock(decoder->mutex);
    if (!decoder->given_up.erase(m.reply)) decoder->replies[m.reply]=std::move(m);
    decoder->wake.notify_all();
}

void VideoToolboxConnection::dispose_decoder(Message&& m) {
    const auto found=decoders_.find(m.uuid);
    if (found==decoders_.end()) return;
    // Dispose cancels. The separate Finish command drains owned tail frames.
    // Wake both worker waits before releasing this session's routing entry.
    found->second->stop();
    decoders_.erase(found);
    space_.notify_all();
}

int32_t VideoToolboxConnection::send(uint64_t size, const std::array<uint32_t, 5>& surfaces, uint64_t& status,
                                     std::string& unsupported) {
    if (closed_) return kIOReturnNotOpen;
    if (!send_buffer_.host || size < 0x30 || size > send_buffer_.size) return kIOReturnBadArgument;
    Message m;
    std::string why;
    if (!Message::parse(send_buffer_.host, size_t(size), m, why)) {
        unsupported = "VideoToolbox paravirtualization message: " + why;
        return 0;
    }
    for (uint32_t s : surfaces) if (s) m.surfaces.push_back(s);
    status = 0;
    if (host_.trace)
        std::fprintf(stderr, "[vt] <- '%s' flags=%#x guest=%s reply=%llu params=%zu surfaces=%zu\n",
                     fourcc_text(m.type).c_str(), m.flags, uuid_text(m.uuid).c_str(), (unsigned long long)m.reply,
                     m.params.size(), m.surfaces.size());
    static const bool encode_trace = std::getenv("IPA_TRACE_VT_ENCODER") != nullptr;
    if (encode_trace && (encoders_.count(m.uuid) || m.type == kNewEncoder || m.type == kListEncoders)) {
        std::fprintf(stderr, "[vt] <- %s flags=%u surfaces=%zu", fourcc_text(m.type).c_str(), m.flags, m.surfaces.size());
        for (auto& p : m.params) {
            CfValue v;
            std::fprintf(stderr, " %s:%.4s%s", fourcc_text(p.key).c_str(), p.tag.data(),
                         m.get_plist(p.key, v) ? v.describe().c_str() : "");
        }
        std::fprintf(stderr, "\n");
    }
    if (const auto it = encoders_.find(m.uuid); it != encoders_.end()) {
        if (m.type == kEndEncoder) {
            it->second->stop();
            encoders_.erase(it);
            space_.notify_all();
        } else it->second->submit(*this, std::move(m), unsupported);
        return 0;
    }
    if (m.type == kEndEncoder) return 0;
    if (m.type == kCancelEncoder) {
        auto r = m.answer(kHostReply);
        reply_now(r.s32(key(",err"), kInvalidSession), unsupported);
        return 0;
    }
    if (m.flags & kGuestReply) {
        route_buffer_reply(std::move(m));
        return 0;
    }
    const auto found = decoders_.find(m.uuid);
    const std::shared_ptr<Decoder> decoder = found == decoders_.end() ? nullptr : found->second;
    switch (m.type) {
    case kListDecoders: {
        // 0x1987d9568..0x1987d95e8: the reply carries ',dec' (an array of
        // dictionaries) and ',ver'; a missing ',ver' drops the whole list.
        // Per entry (0x1987d9684..0x1987d9840) the loader reads
        // CMClassImplementationID, VTCodecType, VTRating,
        // CMClassImplementationName and VTDecoderCapabilities, and registers
        // the ID itself as the decoder's VTHostDecoderID.
        Message r = m.answer(kHostReply);
        CfValue list = CfValue::array();
        for (uint32_t codec : HostVideoDecoder::available_codecs()) {
            CfValue entry = CfValue::dictionary();
            entry.set("CMClassImplementationID", CfValue::text("MediaFoundation." + fourcc_text(codec)));
            entry.set("CMClassImplementationName", CfValue::text("Media Foundation " + fourcc_text(codec) + " decoder"));
            entry.set("VTCodecType", CfValue::number(codec));
            entry.set("VTRating", CfValue::number(1));
            list.items.push_back(std::move(entry));
        }
        r.u32(key(",ver"), 3).plist(key(",dec"), list);
        reply_now(r, unsupported);
        return 0;
    }
    case kListEncoders: {
        // Probe in an MTA outside the IPC lock, including on first use.
        std::thread([weak = weak_from_this(), r = m.answer(kHostReply)]() mutable {
            CfValue list = CfValue::array();
            if (HostVideoEncoder::available()) {
                CfValue entry = CfValue::dictionary();
                entry.set("CMClassImplementationID", CfValue::text(kEncoderID));
                entry.set("CMClassImplementationName", CfValue::text("Media Foundation H.264 encoder"));
                entry.set("VTCodecName", CfValue::text("H.264"));
                entry.set("VTCodecType", CfValue::number(key("avc1")));
                entry.set("VTRating", CfValue::number(1));
                list.items.push_back(std::move(entry));
            }
            r.u32(key(",ver"), 3).plist(key(",enc"), list);
            if (auto c = weak.lock()) {
                std::unique_lock lock(*c->host_.domain_mutex);
                while (!c->closed_ && c->guests_.count(r.uuid)) {
                    std::string why;
                    if (c->post_locked(r, why) || !why.empty()) break;
                    c->space_.wait_for(lock, std::chrono::milliseconds(20));
                }
            }
        }).detach();
        return 0;
    }
    case kNewEncoder: {
        auto e = std::make_shared<Encoder>();
        e->connection = weak_from_this();
        e->uuid = m.uuid;
        encoders_.emplace(m.uuid, e);
        e->submit(*this, std::move(m), unsupported);
        std::thread([e] { e->run(); }).detach();
        return 0;
    }
    case kJPEGCapabilities: {
        // This host has no JPEG codec. CMPhoto isHWAvailableHelper
        // (0x1ac7f041c) treats a failed session as "no hardware JPEG" and
        // keeps its software codec.
        Message r = m.answer(kHostReply);
        r.s32(key(",err"), kCouldNotFindDecoder);
        reply_now(r, unsupported);
        return 0;
    }
    case kCreate: {
        int32_t codec = 0;
        Message r = m.answer(kHostReply);
        const auto codecs = HostVideoDecoder::available_codecs();
        if (!m.get_s32(key(",cod"), codec) ||
            std::find(codecs.begin(), codecs.end(), uint32_t(codec)) == codecs.end()) {
            r.s32(key(",err"), kCouldNotFindDecoder).u32(key(",ver"), 3);
            reply_now(r, unsupported);
            return 0;
        }
        if (decoder) {
            unsupported = "VideoToolbox paravirtualization: a second decoder for guest " + uuid_text(m.uuid);
            return 0;
        }
        auto d = std::make_shared<Decoder>();
        d->connection = weak_from_this();
        d->uuid = m.uuid;
        d->codec = uint32_t(codec);
        d->trace = host_.trace;
        decoders_[m.uuid] = d;
        std::thread([d] { d->run(); }).detach();
        // Version 3: sample buffers use the VideoToolbox serialization
        // (DecodeFrame passes the version to 0x198985554).
        r.s32(key(",err"), 0).u32(key(",ver"), 3);
        reply_now(r, unsupported);
        return 0;
    }
    default:
        break;
    }
    if (!decoder) {
        unsupported = "VideoToolbox paravirtualization message '" + fourcc_text(m.type) + "' for an unknown decoder";
        return 0;
    }
    switch (m.type) {
    case kStart:
        decoder->push({Decoder::Kind::Start, std::move(m)});
        return 0;
    case kDecode: {
        auto* part = m.find(key(",sbf"), "=sbf");
        int64_t frame = 0;
        uint32_t flags = 0;
        if (m.get_s64(key(",frm"), frame)) {
            m.get_u32(key(",dfl"), flags);
            decoder->assembling = true;
            decoder->part_frame = frame;
            decoder->part_flags = flags;
            decoder->parts.clear();
        } else if (!decoder->assembling) {
            unsupported = "VideoToolbox paravirtualization: frame continuation without a frame";
            return 0;
        }
        if (!part) {
            unsupported = "VideoToolbox paravirtualization: frame without sample data";
            return 0;
        }
        // Message::parse already copied this part out of the shared send
        // buffer. The worker only needs the message header for its reply.
        if (decoder->parts.empty()) decoder->parts = std::move(part->value);
        else decoder->parts.insert(decoder->parts.end(), part->value.begin(), part->value.end());
        if (m.flags & kMoreParts) return 0;
        Decoder::Command c{Decoder::Kind::Decode, std::move(m)};
        c.sample = std::move(decoder->parts);
        c.frame = decoder->part_frame;
        c.flags = decoder->part_flags;
        decoder->parts = {};
        decoder->assembling = false;
        decoder->push(std::move(c));
        return 0;
    }
    case kFinish:
        decoder->push({Decoder::Kind::Finish, std::move(m)});
        return 0;
    case kInvalidate:
        decoder->push({Decoder::Kind::Invalidate, std::move(m)});
        return 0;
    case kDispose:
        dispose_decoder(std::move(m));
        return 0;
    case kSupportedProperties: {
        Message r = m.answer(kHostReply);
        CfValue property = CfValue::dictionary();
        property.set("ReadWriteStatus", CfValue::text("ReadOnly"));
        property.set("PropertyType", CfValue::text("Boolean"));
        CfValue supported = CfValue::dictionary();
        supported.set("UsingHardwareAcceleratedVideoDecoder", property);
        r.s32(key(",err"), 0).plist(key(",sup"), supported);
        reply_now(r, unsupported);
        return 0;
    }
    case kCopyProperty: {
        Message r = m.answer(kHostReply);
        CfValue name;
        // Decoding runs outside the guest, on the host's decoder.
        if (m.get_plist(key(",key"), name) && name.type == CfValue::Type::String &&
            name.string == "UsingHardwareAcceleratedVideoDecoder")
            r.s32(key(",err"), 0).plist(key(",val"), CfValue::flag(true));
        else r.s32(key(",err"), kPropertyNotSupported);
        reply_now(r, unsupported);
        return 0;
    }
    case kSetProperty: {
        Message r = m.answer(kHostReply);
        r.s32(key(",err"), kPropertyNotSupported);
        reply_now(r, unsupported);
        return 0;
    }
    case kStartTiles: {
        Message r = m.answer(kHostReply);
        r.s32(key(",err"), kUnsupportedDataFormat);
        reply_now(r, unsupported);
        return 0;
    }
    default:
        unsupported = "VideoToolbox paravirtualization message '" + fourcc_text(m.type) + "' is not implemented";
        return 0;
    }
}

} // namespace ipa
