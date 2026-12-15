#include "media_decoder.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <mutex>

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

class MediaFoundationDecoder final : public HostVideoDecoder {
public:
    bool start(uint32_t codec, const std::vector<uint8_t>& config, uint32_t width, uint32_t height, std::string& error) {
        codec_ = codec;
        GUID subtype;
        if (!subtype_for(codec, subtype)) { error = "codec without a host decoder"; return false; }
        if (!parse_configuration(codec, config, sets_, error)) return false;
        if (!media_foundation()) { error = "Media Foundation could not start"; return false; }
        transform_ = find_transform(subtype, error);
        if (!transform_) return false;
        ComPtr<IMFMediaType> input;
        HRESULT hr = MFCreateMediaType(&input);
        if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = input->SetGUID(MF_MT_SUBTYPE, subtype);
        if (SUCCEEDED(hr) && width && height) hr = MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, width, height);
        if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr)) hr = transform_->SetInputType(0, input.Get(), 0);
        if (FAILED(hr)) { error = hr_text("IMFTransform::SetInputType", hr); return false; }
        width_ = width;
        height_ = height;
        if (!select_output(error)) return false;
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    bool decode(const uint8_t* data, size_t size, int64_t key, std::vector<Frame>& out, std::string& error) override {
        std::vector<uint8_t> stream;
        bool random_access = false;
        if (!annex_b(data, size, stream, random_access, error)) return false;
        if (random_access || !sent_parameter_sets_) {
            std::vector<uint8_t> prefix;
            for (const auto& unit : sets_.units) {
                prefix.insert(prefix.end(), {0, 0, 0, 1});
                prefix.insert(prefix.end(), unit.begin(), unit.end());
            }
            stream.insert(stream.begin(), prefix.begin(), prefix.end());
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
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(key);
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
        return pull(out, error);
    }

    bool drain(std::vector<Frame>& out, std::string& error) override {
        HRESULT hr = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        if (FAILED(hr)) { error = hr_text("MFT_MESSAGE_COMMAND_DRAIN", hr); return false; }
        if (!pull(out, error)) return false;
        // After a drain the decoder needs parameter sets again before the
        // next random access point; send them with the next access unit.
        sent_parameter_sets_ = false;
        return true;
    }

    void flush() override {
        if (transform_) transform_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        sent_parameter_sets_ = false;
    }

private:
    bool annex_b(const uint8_t* data, size_t size, std::vector<uint8_t>& stream, bool& random_access, std::string& error) {
        const unsigned n = sets_.length_size;
        stream.reserve(size + 16);
        for (size_t at = 0; at < size;) {
            if (size - at < n) { error = "truncated NAL unit length"; return false; }
            uint32_t length = 0;
            for (unsigned i = 0; i < n; ++i) length = length << 8 | data[at + i];
            at += n;
            if (!length || size - at < length) { error = "NAL unit length exceeds the sample"; return false; }
            const uint8_t header = data[at];
            if (codec_ == fourcc("avc1")) random_access |= (header & 0x1f) == 5;
            else {
                const unsigned type = (header >> 1) & 0x3f;
                random_access |= type >= 16 && type <= 21;
            }
            stream.insert(stream.end(), {0, 0, 0, 1});
            stream.insert(stream.end(), data + at, data + at + length);
            at += length;
        }
        return true;
    }

    bool select_output(std::string& error) {
        for (DWORD i = 0;; ++i) {
            ComPtr<IMFMediaType> type;
            HRESULT hr = transform_->GetOutputAvailableType(0, i, &type);
            if (hr == MF_E_NO_MORE_TYPES) { error = "decoder offers no NV12 output"; return false; }
            if (FAILED(hr)) { error = hr_text("IMFTransform::GetOutputAvailableType", hr); return false; }
            GUID subtype{};
            if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFVideoFormat_NV12) continue;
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
        stride_ = SUCCEEDED(current->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) && int32_t(stride) > 0 ? stride : w;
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
            frame.key = time;
            if (!copy_frame(produced.Get(), frame, error)) return false;
            out.push_back(std::move(frame));
        }
    }

    bool copy_frame(IMFSample* sample, Frame& frame, std::string& error) {
        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = sample->ConvertToContiguousBuffer(&buffer);
        if (FAILED(hr)) { error = hr_text("IMFSample::ConvertToContiguousBuffer", hr); return false; }
        BYTE* bytes = nullptr;
        DWORD length = 0;
        if (FAILED(hr = buffer->Lock(&bytes, nullptr, &length))) { error = hr_text("IMFMediaBuffer::Lock", hr); return false; }
        const uint64_t luma_size = uint64_t(stride_) * coded_height_;
        const uint64_t chroma_rows = (visible_height_ + 1) / 2;
        if (length < luma_size + uint64_t(stride_) * chroma_rows) {
            buffer->Unlock();
            error = "decoded NV12 buffer is smaller than its geometry";
            return false;
        }
        frame.width = visible_width_;
        frame.height = visible_height_;
        frame.stride = stride_;
        frame.luma.assign(bytes, bytes + uint64_t(stride_) * visible_height_);
        frame.chroma.assign(bytes + luma_size, bytes + luma_size + uint64_t(stride_) * chroma_rows);
        buffer->Unlock();
        return true;
    }

    ComThread com_;
    ComPtr<IMFTransform> transform_;
    ParameterSets sets_;
    uint32_t codec_ = 0, width_ = 0, height_ = 0;
    uint32_t coded_width_ = 0, coded_height_ = 0, stride_ = 0, visible_width_ = 0, visible_height_ = 0;
    DWORD output_size_ = 0;
    bool provides_samples_ = false, sent_parameter_sets_ = false;
};

} // namespace

std::vector<uint32_t> HostVideoDecoder::available_codecs() {
    static const std::vector<uint32_t> codecs = [] {
        std::vector<uint32_t> found;
        ComThread com;
        if (!media_foundation()) return found;
        for (uint32_t codec : {fourcc("avc1"), fourcc("hvc1")}) {
            GUID subtype;
            std::string error;
            if (subtype_for(codec, subtype) && find_transform(subtype, error)) {
                found.push_back(codec);
                if (codec == fourcc("hvc1")) found.push_back(fourcc("hev1"));
            }
        }
        return found;
    }();
    return codecs;
}

std::unique_ptr<HostVideoDecoder> HostVideoDecoder::create(uint32_t codec, const std::vector<uint8_t>& config,
                                                           uint32_t width, uint32_t height, std::string& error) {
    auto decoder = std::make_unique<MediaFoundationDecoder>();
    if (!decoder->start(codec, config, width, height, error)) return {};
    return decoder;
}

} // namespace ipa
#else
namespace ipa {
std::vector<uint32_t> HostVideoDecoder::available_codecs() { return {}; }
std::unique_ptr<HostVideoDecoder> HostVideoDecoder::create(uint32_t, const std::vector<uint8_t>&, uint32_t, uint32_t,
                                                           std::string& error) {
    error = "no host video decoder on this platform";
    return {};
}
} // namespace ipa
#endif
