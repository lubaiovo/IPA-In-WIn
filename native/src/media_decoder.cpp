#include "media_decoder.h"

#ifdef _WIN32
#include "graphics_driver.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>
#pragma comment(lib, "d3d11")
#pragma comment(lib, "dxguid")

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <mutex>
#include <set>

using Microsoft::WRL::ComPtr;

namespace ipa {
namespace {

constexpr uint32_t fourcc(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 | uint32_t(uint8_t(s[2])) << 8 | uint8_t(s[3]);
}

std::string hr_text(const char* what, HRESULT hr) {
    char buffer[96];
    std::snprintf(buffer, sizeof buffer, "%s failed with HRESULT 0x%08lx", what, static_cast<unsigned long>(hr));
    return buffer;
}

// Media Foundation is started once for the process (MFStartup is
// reference counted; the runner never shuts it down while decoders exist).
bool media_foundation() {
    static const bool started = [] {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET));
        if (SUCCEEDED(co)) CoUninitialize();
        return ok;
    }();
    return started;
}

// COM for the calling thread, balanced on destruction.
struct ComThread {
    bool owned = false;
    ComThread() { owned = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)); }
    ~ComThread() { if (owned) CoUninitialize(); }
};

bool subtype_for(uint32_t codec, GUID& subtype) {
    if (codec == fourcc("avc1")) { subtype = MFVideoFormat_H264; return true; }
    if (codec == fourcc("hvc1") || codec == fourcc("hev1")) { subtype = MFVideoFormat_HEVC; return true; }
    return false;
}

// Synchronous software decoders registered for the input subtype.
// Hardware decoder MFTs are asynchronous and are not enumerated here.
ComPtr<IMFTransform> find_transform(const GUID& subtype, std::string& error) {
    MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, subtype};
    IMFActivate** activates = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT |
                           MFT_ENUM_FLAG_SORTANDFILTER, &input, nullptr, &activates, &count);
    if (FAILED(hr)) { error = hr_text("MFTEnumEx", hr); return {}; }
    ComPtr<IMFTransform> transform;
    for (UINT32 i = 0; i < count; ++i) {
        if (!transform && FAILED(hr = activates[i]->ActivateObject(IID_PPV_ARGS(&transform)))) transform.Reset();
        activates[i]->Release();
    }
    CoTaskMemFree(activates);
    if (!transform) error = count ? hr_text("IMFActivate::ActivateObject", hr) : "no Media Foundation decoder for this codec";
    return transform;
}

// The device whose video engine decodes for every decoder of the process. The
// H.264 MFT is a DXVA decoder once it has one (Microsoft, "Supporting Direct3D
// 11 Video Decoding in Media Foundation"). Its own software decoder takes 2.5
// processors for a 720p movie at 30 pictures a second (an i9-14900HX), most of
// it 16 threads that wait for each other.
struct VideoDevice {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IMFDXGIDeviceManager> manager;

    bool supports(const GUID& profile, DXGI_FORMAT format, UINT width, UINT height) const {
        ComPtr<ID3D11VideoDevice> video;
        BOOL supported = FALSE;
        UINT count = 0;
        const D3D11_VIDEO_DECODER_DESC desc{profile, width, height, format};
        return SUCCEEDED(device.As(&video)) &&
               SUCCEEDED(video->CheckVideoDecoderFormat(&profile, format, &supported)) && supported &&
               SUCCEEDED(video->GetVideoDecoderConfigCount(&desc, &count)) && count != 0;
    }
};
std::shared_ptr<VideoDevice> video_device() {
    static std::mutex mutex;
    static std::shared_ptr<VideoDevice> current;
    static bool missing = std::getenv("IPA_SOFTWARE_VIDEO") != nullptr; // diagnostics
    std::lock_guard lock(mutex);
    if (missing || (current && current->device->GetDeviceRemovedReason() == S_OK)) return missing ? nullptr : current;
    auto made = std::make_shared<VideoDevice>();
    ComPtr<ID3D11Multithread> threads;
    UINT token = 0;
    std::unique_lock driver(graphics_driver_mutex);
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &made->device, nullptr, &made->context);
    driver.unlock();
    if (SUCCEEDED(hr)) hr = made->context.As(&threads);
    if (SUCCEEDED(hr)) {
        threads->SetMultithreadProtected(TRUE);
        hr = MFCreateDXGIDeviceManager(&token, &made->manager);
    }
    if (SUCCEEDED(hr)) hr = made->manager->ResetDevice(made->device.Get(), token);
    missing = FAILED(hr);
    return current = missing ? nullptr : made;
}

// Frame keys are opaque to the caller's ordering logic. The synchronous
// H.264 MFT starts every clean sequence at media time zero, even if its
// first input time was nonzero. Keep transport time relative to the
// clean sequence, and restore the caller's key on every returned picture.
std::optional<int64_t> relative_key(int64_t key,int64_t origin) {
    constexpr auto min=(std::numeric_limits<int64_t>::min)();
    constexpr auto max=(std::numeric_limits<int64_t>::max)();
    if ((origin>0 && key<min+origin) || (origin<0 && key>max+origin)) return std::nullopt;
    return key-origin;
}
std::optional<int64_t> absolute_key(int64_t time,int64_t origin) {
    constexpr auto min=(std::numeric_limits<int64_t>::min)();
    constexpr auto max=(std::numeric_limits<int64_t>::max)();
    if ((origin>0 && time>max-origin) || (origin<0 && time<min-origin)) return std::nullopt;
    return time+origin;
}

struct ParameterSets {
    unsigned length_size = 0;
    std::vector<std::vector<uint8_t>> units; // in configuration order
};

uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

// ISO/IEC 14496-15 AVCDecoderConfigurationRecord (5.3.3.1) and
// HEVCDecoderConfigurationRecord (8.3.3.1).
bool parse_configuration(uint32_t codec, const std::vector<uint8_t>& c, ParameterSets& sets, std::string& error) {
    auto take = [&](size_t& at, std::vector<uint8_t>& unit) {
        if (c.size() - at < 2) return false;
        const size_t n = be16(&c[at]);
        at += 2;
        if (c.size() - at < n || !n) return false;
        unit.assign(c.begin() + at, c.begin() + at + n);
        at += n;
        return true;
    };
    if (codec == fourcc("avc1")) {
        if (c.size() < 7 || c[0] != 1) { error = "malformed avcC"; return false; }
        sets.length_size = (c[4] & 3) + 1;
        size_t at = 6;
        for (unsigned list = 0, count = c[5] & 0x1f; list < 2; ++list) {
            for (unsigned i = 0; i < count; ++i) {
                std::vector<uint8_t> unit;
                if (!take(at, unit)) { error = "truncated avcC parameter set"; return false; }
                sets.units.push_back(std::move(unit));
            }
            if (list == 0) {
                if (at >= c.size()) { error = "truncated avcC"; return false; }
                count = c[at++];
            }
        }
    } else {
        if (c.size() < 23 || c[0] != 1) { error = "malformed hvcC"; return false; }
        sets.length_size = (c[21] & 3) + 1;
        size_t at = 23;
        for (unsigned array = 0; array < c[22]; ++array) {
            if (c.size() - at < 3) { error = "truncated hvcC"; return false; }
            const unsigned count = be16(&c[at + 1]);
            at += 3;
            for (unsigned i = 0; i < count; ++i) {
                std::vector<uint8_t> unit;
                if (!take(at, unit)) { error = "truncated hvcC parameter set"; return false; }
                sets.units.push_back(std::move(unit));
            }
        }
    }
    if (sets.length_size == 3) { error = "three-byte NAL unit lengths"; return false; }
    if (sets.units.empty()) { error = "no parameter sets in the sample description"; return false; }
    return true;
}

// Reads the syntax of a sequence parameter set (ITU-T H.264 7.3.2.1.1, E.1.1)
// and copies what it has read.
class SequenceParameters {
public:
    explicit SequenceParameters(const std::vector<uint8_t>& unit) {
        unsigned zeros = 0;
        for (const uint8_t byte : unit) { // 7.4.1: without the emulation prevention bytes
            if (zeros >= 2 && byte == 3) { zeros = 0; continue; }
            zeros = byte ? 0 : zeros + 1;
            in_.push_back(byte);
        }
    }

    // The set with max_num_reorder_frames 0, or nothing for one that cannot be read.
    std::optional<std::vector<uint8_t>> without_reordering(bool& incompatible) {
        u(8); // nal_unit_header
        const unsigned profile = u(8);
        u(16); // constraint flags, level_idc
        ue();
        if (std::set<unsigned>{100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135}.contains(profile)) {
            const unsigned chroma = ue();
            if (chroma == 3) u(1);
            const unsigned luma_depth_minus8 = ue(), chroma_depth_minus8 = ue();
            // The AVC MFT path negotiates NV12 only. Its SetInputType
            // does not see the SPS, and can succeed even for High 10.
            if (good_ && (chroma > 1 || luma_depth_minus8 || chroma_depth_minus8)) {
                incompatible = true;
                return std::nullopt;
            }
            u(1);
            if (u(1)) // seq_scaling_matrix_present_flag
                for (int i = 0; i < (chroma == 3 ? 12 : 8) && good_; ++i)
                    if (u(1)) scaling_list(i < 6 ? 16 : 64);
        }
        ue();
        const unsigned order = ue(); // pic_order_cnt_type
        if (order == 0) ue();
        else if (order == 1) {
            u(1); ue(); ue();
            for (unsigned n = ue(); n && good_; --n) ue();
        }
        const unsigned references = ue();
        u(1); ue(); ue();
        if (!u(1)) u(1); // frame_mbs_only_flag
        u(1);
        if (u(1)) { ue(); ue(); ue(); ue(); } // cropping
        const bool usability = bit();
        put(1, 1); // vui_parameters_present_flag
        if (usability) {
            if (u(1) && u(8) == 255) u(32);
            if (u(1)) u(1);
            if (u(1)) { u(4); if (u(1)) u(24); }
            if (u(1)) { ue(); ue(); }
            if (u(1)) { u(32); u(32); u(1); }
            const bool nal = u(1);
            if (nal) reference_decoder();
            const bool vcl = u(1);
            if (vcl) reference_decoder();
            if (nal || vcl) u(1);
            u(1);
        } else {
            put(0, 8); // everything before bitstream_restriction_flag is absent
        }
        const bool restricted = usability && bit();
        put(1, 1);
        if (restricted) {
            u(1); ue(); ue(); ue(); ue();
            skip_ue(); // max_num_reorder_frames
            put_ue(0);
            ue();
        } else { // E.2.1: the values that hold without them
            put(1, 1); put_ue(2); put_ue(1); put_ue(16); put_ue(16);
            put_ue(0);
            put_ue((std::max)(references, 1u));
        }
        if (!good_) return std::nullopt;
        put(1, 1); // rbsp_stop_one_bit
        while (count_ % 8) put(0, 1);
        std::vector<uint8_t> unit;
        unsigned zeros = 0;
        for (const uint8_t byte : out_) {
            if (zeros >= 2 && byte <= 3) { unit.push_back(3); zeros = 0; }
            zeros = byte ? 0 : zeros + 1;
            unit.push_back(byte);
        }
        return unit;
    }

private:
    bool bit() {
        if (at_ / 8 >= in_.size()) { good_ = false; return false; }
        const bool set = in_[at_ / 8] >> (7 - at_ % 8) & 1;
        ++at_;
        return set;
    }
    void put(uint32_t value, unsigned bits) {
        while (bits--) {
            if (count_++ % 8 == 0) out_.push_back(0);
            if (value >> bits & 1) out_.back() |= uint8_t(1 << (7 - (count_ - 1) % 8));
        }
    }
    uint32_t u(unsigned bits) {
        uint32_t value = 0;
        while (bits--) { const bool set = bit(); value = value << 1 | uint32_t(set); put(set, 1); }
        return value;
    }
    uint32_t skip_ue() {
        unsigned zeros = 0;
        while (good_ && !bit()) if (++zeros > 31) good_ = false;
        uint32_t value = 1;
        while (good_ && zeros--) value = value << 1 | uint32_t(bit());
        return value - 1;
    }
    void put_ue(uint32_t value) {
        const unsigned bits = unsigned(std::bit_width(value + 1));
        put(0, bits - 1);
        put(value + 1, bits);
    }
    uint32_t ue() { const uint32_t value = skip_ue(); put_ue(value); return value; } // se(v) has the same bits
    void scaling_list(int size) { // 7.3.2.1.1.1
        int last = 8, next = 8;
        for (int i = 0; i < size && good_; ++i) {
            if (next) {
                const uint32_t code = ue();
                next = (last + (code & 1 ? int(code / 2 + 1) : -int(code / 2)) + 256) % 256;
            }
            if (next) last = next;
        }
    }
    void reference_decoder() { // E.1.2 hrd_parameters
        unsigned n = ue() + 1;
        u(8);
        for (; n && good_; --n) { ue(); ue(); u(1); }
        u(20);
    }
    std::vector<uint8_t> in_, out_;
    size_t at_ = 0, count_ = 0;
    bool good_ = true;
};

class MediaFoundationDecoder final : public HostVideoDecoder {
public:
    // The 21D61 paravirtualized decoder registry advertises hardware.
    // A software MFT alone, or a DXVA profile with no usable MFT, cannot
    // provide that. Check the same input and output negotiation as start().
    bool probe(uint32_t codec, bool deep) {
        GUID subtype;
        if (!subtype_for(codec, subtype)) return false;
        std::string error;
        codec_ = codec;
        width_ = 1920;
        height_ = 1080;
        deep_ = deep;
        device_ = video_device();
        const auto& profile = codec == fourcc("avc1") ? D3D11_DECODER_PROFILE_H264_VLD_NOFGT :
                              deep ? D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10 : D3D11_DECODER_PROFILE_HEVC_VLD_MAIN;
        if (!device_ || !device_->supports(profile, deep ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12, width_, height_))
            return false;
        ComPtr<IMFAttributes> attributes;
        UINT32 aware = 0;
        const bool ok = open(subtype, error) && SUCCEEDED(transform_->GetAttributes(&attributes)) &&
                        SUCCEEDED(attributes->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware;
        if (std::getenv("IPA_TRACE_VIDEO_COST"))
            std::fprintf(stderr, "[video-probe] codec=%08x deep=%d d3d11=%u ok=%d %s\n", codec, deep, aware, ok, error.c_str());
        return ok;
    }

    bool start(uint32_t codec, const std::vector<uint8_t>& config, uint32_t width, uint32_t height, std::string& error,
               bool* unsupported_format) {
        codec_ = codec;
        if (const char* folder = std::getenv("IPA_DUMP_VIDEO")) {
            static std::atomic<unsigned> count = 0;
            dump_.reset(std::fopen((std::string(folder) + "/" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++count) + ".vt").c_str(), "wb"));
            note('C', int64_t(uint64_t(codec) << 32 | width << 16 | height), config.data(), config.size());
        }
        GUID subtype;
        if (!subtype_for(codec, subtype)) { error = "codec without a host decoder"; return false; }
        if (!parse_configuration(codec, config, sets_, error)) return false;
        // ISO/IEC 14496-15 8.3.3.1.2: bit_depth_luma_minus8 is in byte 17 of hvcC.
        const unsigned depth = codec == fourcc("avc1") || config.size() < 18 ? 8 : 8 + (config[17] & 7);
        if (depth != 8 && depth != 10) { error = "video of " + std::to_string(depth) + " bits a component"; return false; }
        deep_ = depth == 10;
        if (!media_foundation()) { error = "Media Foundation could not start"; return false; }
        width_ = width;
        height_ = height;
        for (auto& unit : sets_.units) if (!at_once(unit, error)) {
            if (unsupported_format) *unsupported_format = true;
            return false;
        }
        if ((device_ = video_device())) {
            if (open(subtype, error)) return true;
            device_.reset();
        }
        return open(subtype, error);
    }

    // With device_ the MFT decodes on the graphics processor, or in software what that one cannot.
    bool open(const GUID& subtype, std::string& error) {
        transform_ = find_transform(subtype, error);
        if (!transform_) return false;
        if (device_) {
            const HRESULT set = transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, ULONG_PTR(device_->manager.Get()));
            if (FAILED(set)) { error = hr_text("MFT_MESSAGE_SET_D3D_MANAGER", set); return false; }
        }
        // SDK mfapi.h: MF_LOW_LATENCY is a UINT32 on the transform.
        // Avoid buffering an entire guest decode window before first output.
        if (codec_ == fourcc("avc1")) {
            ComPtr<IMFAttributes> attributes;
            HRESULT low = transform_->GetAttributes(&attributes);
            if (SUCCEEDED(low)) low = attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
            if (FAILED(low)) { error = hr_text("H.264 MF_LOW_LATENCY", low); return false; }
        }
        ComPtr<IMFMediaType> input;
        HRESULT hr = MFCreateMediaType(&input);
        if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_SUBTYPE, subtype);
        if (SUCCEEDED(hr) && width_ && height_) hr = MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, width_, height_);
        if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr)) hr = transform_->SetInputType(0, input.Get(), 0);
        if (FAILED(hr)) { error = hr_text("IMFTransform::SetInputType", hr); return false; }
        if (!select_output(error)) return false;
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    bool decode(const uint8_t* data, size_t size, int64_t key, std::vector<Frame>& out, std::string& error) override {
        note('I', key, data, size);
        std::vector<uint8_t> stream;
        bool random_access = false;
        size_t delimiter = 0;
        if (!annex_b(data, size, stream, random_access, delimiter, error)) return false;
        if (random_access) {
            since_random_access_.clear();
            kept_bytes_ = 0;
            keeping_ = true;
            references_lost_ = false;
        } else if (references_lost_) {
            references_lost_ = false;
            for (const auto& unit : since_random_access_) again_.insert(unit.key);
            if (!send_kept(out, error) && !in_software(out, error)) return false;
        }
        if (keeping_ && (since_random_access_.size() * uint64_t(coded_width_) * coded_height_ > kMostKeptPixels ||
                         kept_bytes_ + size > kMostKeptBytes)) {
            since_random_access_.clear();
            keeping_ = false;
        }
        if (keeping_) {
            since_random_access_.push_back({key, {data, data + size}});
            kept_bytes_ += size;
        }
        waiting_.insert(key);
        return send(std::move(stream), random_access, delimiter, key, out, error) || in_software(out, error);
    }

    // The access units since the last random access point once more.
    bool send_kept(std::vector<Frame>& out, std::string& error) {
        for (const auto& unit : since_random_access_) {
            std::vector<uint8_t> earlier;
            bool first = false;
            size_t after = 0;
            if (!annex_b(unit.data.data(), unit.data.size(), earlier, first, after, error) ||
                !send(std::move(earlier), first, after, unit.key, out, error)) return false;
        }
        return true;
    }

    // The graphics processor failed or is gone (a driver update, a reset): the
    // movie goes on with a software decoder, from the pictures it still knows.
    bool in_software(std::vector<Frame>& out, std::string& error) {
        if (!device_) return false;
        std::fprintf(stderr, "[video] %s; decoding in software\n", error.c_str());
        device_.reset();
        staging_.Reset();
        GUID subtype;
        if (!subtype_for(codec_, subtype) || !open(subtype, error)) return false;
        sent_parameter_sets_ = false;
        first_input_ = true;
        time_origin_ = 0;
        again_.clear();
        for (const auto& unit : since_random_access_) if (!waiting_.contains(unit.key)) again_.insert(unit.key);
        return send_kept(out, error);
    }

    // One access unit as a byte stream, from where its access unit delimiter ends.
    bool send(std::vector<uint8_t> stream, bool random_access, size_t delimiter, int64_t key, std::vector<Frame>& out, std::string& error) {
        const auto origin=first_input_ && random_access && codec_==fourcc("avc1") ? key : time_origin_;
        const auto time=relative_key(key,origin);
        if (!time) { error="frame key is outside the decoder time range"; return false; }
        if (random_access || !sent_parameter_sets_) {
            std::vector<uint8_t> prefix;
            for (const auto& unit : sets_.units) {
                prefix.insert(prefix.end(), {0, 0, 0, 1});
                prefix.insert(prefix.end(), unit.begin(), unit.end());
            }
            // Behind the access unit delimiter, see annex_b.
            stream.insert(stream.begin() + delimiter, prefix.begin(), prefix.end());
            sent_parameter_sets_ = true;
        }
        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = MFCreateMemoryBuffer(DWORD(stream.size()), &buffer);
        BYTE* bytes = nullptr;
        if (SUCCEEDED(hr)) hr = buffer->Lock(&bytes, nullptr, nullptr);
        if (SUCCEEDED(hr)) {
            std::memcpy(bytes, stream.data(), stream.size());
            buffer->Unlock();
            hr = buffer->SetCurrentLength(DWORD(stream.size()));
        }
        ComPtr<IMFSample> sample;
        if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(*time);
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(1);
        if (FAILED(hr)) { error = hr_text("creating the input sample", hr); return false; }
        for (;;) {
            hr = transform_->ProcessInput(0, sample.Get(), 0);
            if (hr != MF_E_NOTACCEPTING) break;
            const size_t before = out.size();
            if (!pull(out, error)) return false;
            if (out.size() == before) { error = "decoder accepts no input and has no output"; return false; }
        }
        if (FAILED(hr)) { error = hr_text("IMFTransform::ProcessInput", hr); return false; }
        time_origin_=origin;
        first_input_=false;
        return pull(out, error);
    }

    // VTDecompressionSessionFinishDelayedFrames asks only for the pictures
    // that are late: mediaplaybackd does so behind the first one of a movie and
    // goes on with the next. The MFT also forgets its reference pictures on a
    // drain, and has no output from there to the next random access point,
    // which may be the end of the movie.
    bool drain(std::vector<Frame>& out, std::string& error) override {
        note('D', 0, nullptr, 0);
        if (waiting_.empty()) return true;
        if (!finish(out, error) && !(in_software(out, error) && finish(out, error))) return false;
        waiting_.clear();
        references_lost_ = true;
        again_.clear();
        // After a drain the decoder needs parameter sets again before the
        // next random access point; send them with the next access unit.
        sent_parameter_sets_ = false;
        first_input_=true;
        time_origin_=0;
        return true;
    }

    bool finish(std::vector<Frame>& out, std::string& error) {
        const HRESULT hr = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        if (FAILED(hr)) { error = hr_text("MFT_MESSAGE_COMMAND_DRAIN", hr); return false; }
        return pull(out, error);
    }

    bool deep() const override { return deep_; }

    void flush() override {
        note('F', 0, nullptr, 0);
        if (transform_) transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        since_random_access_.clear();
        kept_bytes_ = 0;
        keeping_ = references_lost_ = false;
        waiting_.clear();
        again_.clear();
        sent_parameter_sets_ = false;
        first_input_=true;
        time_origin_=0;
    }

private:
    // IPA_DUMP_VIDEO=folder keeps what a decoder was given and what it answered: a letter, the key, a length, the bytes.
    void note(char kind, int64_t key, const uint8_t* data, size_t size) {
        if (!dump_) return;
        const uint64_t length = size;
        std::fwrite(&kind, 1, 1, dump_.get());
        std::fwrite(&key, 8, 1, dump_.get());
        std::fwrite(&length, 8, 1, dump_.get());
        if (size) std::fwrite(data, 1, size, dump_.get());
        std::fflush(dump_.get());
    }
    // The decoder of an iPhone hands out every picture as soon as it is
    // decoded, and AVFoundation orders them (VTDecompressionProperties.h,
    // kVTDecodeFrame_EnableTemporalProcessing). The MFT keeps a picture until
    // none can come before it. A player that asks for the late ones behind
    // each picture then had it lose its references every time, and decode the
    // whole group again.
    bool at_once(std::vector<uint8_t>& unit, std::string& error) const {
        if (codec_ != fourcc("avc1") || unit.empty() || (unit[0] & 0x1f) != 7) return true;
        bool incompatible = false;
        if (auto changed = SequenceParameters(unit).without_reordering(incompatible)) unit = std::move(*changed);
        if (incompatible) error = "AVC chroma format or bit depth incompatible with NV12";
        return !incompatible;
    }
    bool annex_b(const uint8_t* data, size_t size, std::vector<uint8_t>& stream, bool& random_access, size_t& delimiter, std::string& error) {
        const unsigned n = sets_.length_size;
        stream.reserve(size + 16);
        bool picture = false;
        for (size_t at = 0; at < size;) {
            if (size - at < n) { error = "truncated NAL unit length"; return false; }
            uint32_t length = 0;
            for (unsigned i = 0; i < n; ++i) length = length << 8 | data[at + i];
            at += n;
            if (!length || size - at < length) { error = "NAL unit length exceeds the sample"; return false; }
            const bool avc = codec_ == fourcc("avc1");
            const unsigned type = avc ? data[at] & 0x1f : (data[at] >> 1) & 0x3f;
            random_access |= avc ? type == 5 : type >= 16 && type <= 21;
            // An access unit delimiter is the first NAL unit of its picture (ISO/IEC 14496-10 7.4.1.2.3, 23008-2 7.4.2.4.4).
            // Some movies have parameter sets before it: the MFT takes those for a picture of their own, which uses up
            // the time of the sample, and starts over at zero with the real one.
            if (type == (avc ? 9u : 35u) && !picture) {
                if (!delimiter) {
                    stream.insert(stream.begin(), data + at, data + at + length);
                    stream.insert(stream.begin(), {0, 0, 0, 1});
                    delimiter = 4 + length;
                }
                at += length;
                continue;
            }
            picture |= avc ? type >= 1 && type <= 5 : type < 32;
            stream.insert(stream.end(), {0, 0, 0, 1});
            if (avc && type == 7) {
                std::vector<uint8_t> unit(data + at, data + at + length);
                if (!at_once(unit, error)) return false;
                stream.insert(stream.end(), unit.begin(), unit.end());
            } else {
                stream.insert(stream.end(), data + at, data + at + length);
            }
            at += length;
        }
        return true;
    }

    bool select_output(std::string& error) {
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> type;
            HRESULT hr = transform_->GetOutputAvailableType(0, i, &type);
            if (hr == MF_E_NO_MORE_TYPES) { error = deep_ ? "decoder offers no P010 output" : "decoder offers no NV12 output"; return false; }
            if (FAILED(hr)) { error = hr_text("IMFTransform::GetOutputAvailableType", hr); return false; }
            GUID subtype{};
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != (deep_ ? MFVideoFormat_P010 : MFVideoFormat_NV12)) continue;
            if (FAILED(hr = transform_->SetOutputType(0, type.Get(), 0))) {
                error = hr_text("IMFTransform::SetOutputType", hr);
                return false;
            }
            break;
        }
        ComPtr<IMFMediaType> current;
        HRESULT hr = transform_->GetOutputCurrentType(0, &current);
        if (FAILED(hr)) { error = hr_text("IMFTransform::GetOutputCurrentType", hr); return false; }
        UINT32 w = 0, h = 0;
        if (FAILED(MFGetAttributeSize(current.Get(), MF_MT_FRAME_SIZE, &w, &h)) || !w || !h) {
            error = "decoder output has no frame size";
            return false;
        }
        coded_width_ = w;
        coded_height_ = h;
        UINT32 stride = 0;
        stride_ = SUCCEEDED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && int32_t(stride) > 0 ? stride : w * sample_size();
        if (stride_ < w * sample_size()) stride_ = w * sample_size();
        MFVideoArea area{};
        if (SUCCEEDED(current->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof area, nullptr)) &&
            area.Area.cx > 0 && area.Area.cy > 0 && !area.OffsetX.value && !area.OffsetY.value) {
            visible_width_ = std::min<uint32_t>(uint32_t(area.Area.cx), w);
            visible_height_ = std::min<uint32_t>(uint32_t(area.Area.cy), h);
        } else {
            visible_width_ = width_ ? std::min(width_, w) : w;
            visible_height_ = height_ ? std::min(height_, h) : h;
        }
        MFT_OUTPUT_STREAM_INFO info{};
        if (FAILED(hr = transform_->GetOutputStreamInfo(0, &info))) {
            error = hr_text("IMFTransform::GetOutputStreamInfo", hr);
            return false;
        }
        provides_samples_ = info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES);
        output_size_ = std::max<DWORD>(info.cbSize, DWORD(uint64_t(stride_) * coded_height_ * 3 / 2));
        return true;
    }

    bool pull(std::vector<Frame>& out, std::string& error) {
        for (;;) {
            MFT_OUTPUT_DATA_BUFFER output{};
            ComPtr<IMFSample> sample;
            if (!provides_samples_) {
                ComPtr<IMFMediaBuffer> buffer;
                HRESULT hr = MFCreateMemoryBuffer(output_size_, &buffer);
                if (SUCCEEDED(hr)) hr = MFCreateSample(&sample);
                if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
                if (FAILED(hr)) { error = hr_text("creating the output sample", hr); return false; }
                output.pSample = sample.Get();
            }
            DWORD status = 0;
            HRESULT hr = transform_->ProcessOutput(0, 1, &output, &status);
            if (output.pEvents) output.pEvents->Release();
            ComPtr<IMFSample> produced;
            if (provides_samples_ && output.pSample) produced.Attach(output.pSample);
            else produced = sample;
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (!select_output(error)) return false;
                continue;
            }
            if (FAILED(hr)) { error = hr_text("IMFTransform::ProcessOutput", hr); return false; }
            if (!produced) continue;
            Frame frame;
            LONGLONG time = 0;
            if (FAILED(produced->GetSampleTime(&time))) { error = "decoded frame without a timestamp"; return false; }
            const auto key=absolute_key(time,time_origin_);
            if (!key) { error="decoded frame key is outside the caller time range"; return false; }
            frame.key = *key;
            if (again_.erase(*key)) continue; // it came out before
            if (!copy_frame(produced.Get(), frame, error)) return false;
            waiting_.erase(*key);
            note('O', *key, reinterpret_cast<const uint8_t*>(&time), sizeof time);
            out.push_back(std::move(frame));
        }
    }

    // A picture of the graphics processor is one layer of a texture array.
    bool copy_texture(IMFDXGIBuffer& buffer, Frame& frame, std::string& error) {
        ComPtr<ID3D11Texture2D> texture;
        UINT layer = 0;
        HRESULT hr = buffer.GetResource(IID_PPV_ARGS(&texture));
        if (SUCCEEDED(hr)) hr = buffer.GetSubresourceIndex(&layer);
        if (FAILED(hr)) { error = hr_text("IMFDXGIBuffer::GetResource", hr); return false; }
        D3D11_TEXTURE2D_DESC desc{}, have{};
        texture->GetDesc(&desc);
        // A drain may produce more than one frame. Never overwrite a
        // mapping still owned by an earlier frame in this batch.
        if (!mapped_.expired()) staging_.Reset();
        if (staging_) staging_->GetDesc(&have);
        if (have.Width != desc.Width || have.Height != desc.Height || have.Format != desc.Format) {
            D3D11_TEXTURE2D_DESC wanted{desc.Width, desc.Height, 1, 1, desc.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
            staging_.Reset();
            if (FAILED(hr = device_->device->CreateTexture2D(&wanted, nullptr, &staging_))) { error = hr_text("ID3D11Device::CreateTexture2D", hr); return false; }
        }
        if (desc.Format != (deep_ ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12) ||
            desc.Width < visible_width_ || desc.Height < visible_height_) {
            error = "decoded texture does not fit its geometry";
            return false;
        }
        D3D11_MAPPED_SUBRESOURCE map{};
        device_->context->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, texture.Get(), layer, nullptr);
        if (FAILED(hr = device_->context->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &map))) { error = hr_text("ID3D11DeviceContext::Map", hr); return false; }
        const auto* bytes = static_cast<const uint8_t*>(map.pData);
        const auto* chroma = bytes + uint64_t(map.RowPitch) * desc.Height;
        frame.width = visible_width_;
        frame.height = visible_height_;
        frame.stride = map.RowPitch;
        frame.sample = sample_size();
        if (map_frames_) {
            // Keep both COM objects, even if the decoder switches to
            // software or the output format changes before VT delivers.
            frame.mapped = {bytes, [context = device_->context, surface = staging_](const uint8_t*) {
                context->Unmap(surface.Get(), 0);
            }};
            frame.chroma_offset = size_t(chroma - bytes);
            mapped_ = frame.mapped;
            return true;
        }
        frame.luma.assign(bytes, bytes + uint64_t(map.RowPitch) * visible_height_);
        frame.chroma.assign(chroma, chroma + uint64_t(map.RowPitch) * ((visible_height_ + 1) / 2));
        device_->context->Unmap(staging_.Get(), 0);
        return true;
    }

    bool copy_frame(IMFSample* sample, Frame& frame, std::string& error) {
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFDXGIBuffer> texture;
        if (device_ && SUCCEEDED(sample->GetBufferByIndex(0, &buffer)) && SUCCEEDED(buffer.As(&texture))) return copy_texture(*texture.Get(), frame, error);
        HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
        if (FAILED(hr)) { error = hr_text("IMFSample::ConvertToContiguousBuffer", hr); return false; }
        BYTE* bytes = nullptr;
        DWORD length = 0;
        if (FAILED(hr = buffer->Lock(&bytes, nullptr, &length))) { error = hr_text("IMFMediaBuffer::Lock", hr); return false; }
        const uint64_t luma_size = uint64_t(stride_) * coded_height_;
        const uint64_t chroma_rows = (visible_height_ + 1) / 2;
        if (length < luma_size + uint64_t(stride_) * chroma_rows) {
            buffer->Unlock();
            error = "decoded picture is smaller than its geometry";
            return false;
        }
        frame.width = visible_width_;
        frame.height = visible_height_;
        frame.stride = stride_;
        frame.sample = sample_size();
        frame.luma.assign(bytes, bytes + uint64_t(stride_) * visible_height_);
        frame.chroma.assign(bytes + luma_size, bytes + luma_size + uint64_t(stride_) * chroma_rows);
        buffer->Unlock();
        return true;
    }

    // The access units from the last random access point on, which give the
    // decoder its reference pictures back after a drain. The guest waits one
    // second for the answer to a sample, and the MFT decodes some 330 million
    // pixels in it (an i9-14900HX): a longer group than this shows nothing
    // from a drain with late pictures to its end.
    static constexpr uint64_t kMostKeptPixels = 200'000'000;
    static constexpr size_t kMostKeptBytes = 32u << 20;
    struct AccessUnit { int64_t key; std::vector<uint8_t> data; };
    std::vector<AccessUnit> since_random_access_;
    size_t kept_bytes_ = 0;
    bool keeping_ = false, references_lost_ = false;
    std::set<int64_t> waiting_; // given to the decoder, not come out
    std::set<int64_t> again_;   // given to it once more
    ComThread com_;
    std::unique_ptr<FILE, int (*)(FILE*)> dump_{nullptr, std::fclose};
    std::shared_ptr<VideoDevice> device_; // none: software
    ComPtr<ID3D11Texture2D> staging_;
    std::weak_ptr<const uint8_t> mapped_;
    ComPtr<IMFTransform> transform_;
    ParameterSets sets_;
    uint32_t codec_ = 0, width_ = 0, height_ = 0;
    uint32_t coded_width_ = 0, coded_height_ = 0, stride_ = 0, visible_width_ = 0, visible_height_ = 0;
    DWORD output_size_ = 0;
    int64_t time_origin_ = 0;
    bool deep_ = false; // ten bits a component
    uint32_t sample_size() const { return deep_ ? 2 : 1; }
    bool provides_samples_ = false, sent_parameter_sets_ = false, first_input_ = true;
};

} // namespace

std::vector<uint32_t> HostVideoDecoder::available_codecs() {
    static const std::vector<uint32_t> codecs = [] {
        std::vector<uint32_t> found;
        ComThread com;
        if (!media_foundation()) return found;
        if (MediaFoundationDecoder{}.probe(fourcc("avc1"), false)) found.push_back(fourcc("avc1"));
        // No profile field in the current registry entry. Keep HEVC on
        // the guest software path unless both Main and Main 10 work.
        if (MediaFoundationDecoder{}.probe(fourcc("hvc1"), false) &&
            MediaFoundationDecoder{}.probe(fourcc("hvc1"), true)) {
            found.push_back(fourcc("hvc1"));
            found.push_back(fourcc("hev1"));
        }
        return found;
    }();
    return codecs;
}

std::unique_ptr<HostVideoDecoder> HostVideoDecoder::create(uint32_t codec, const std::vector<uint8_t>& config,
                                                           uint32_t width, uint32_t height, std::string& error,
                                                           bool* unsupported_format) {
    if (unsupported_format) *unsupported_format = false;
    auto decoder = std::make_unique<MediaFoundationDecoder>();
    if (!decoder->start(codec, config, width, height, error, unsupported_format)) return {};
    return decoder;
}

} // namespace ipa
#else
namespace ipa {
std::vector<uint32_t> HostVideoDecoder::available_codecs() { return {}; }
std::unique_ptr<HostVideoDecoder> HostVideoDecoder::create(uint32_t, const std::vector<uint8_t>&, uint32_t, uint32_t,
                                                           std::string& error, bool* unsupported_format) {
    if (unsupported_format) *unsupported_format = false;
    error = "no host video decoder on this platform";
    return {};
}
} // namespace ipa
#endif
