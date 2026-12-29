#include "media_encoder.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <strmif.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <codecapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>

using Microsoft::WRL::ComPtr;

namespace ipa {
namespace {

struct Apartment {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

bool check(HRESULT hr, const char* operation) {
    if (SUCCEEDED(hr)) return true;
    std::fprintf(stderr, "[vt] H.264 encoder: %s failed (%#lx)\n", operation, static_cast<unsigned long>(hr));
    return false;
}

ComPtr<IMFTransform> find_encoder(GUID subtype, bool hardware = false) {
    static const bool started = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET));
    if (!started) return {};
    MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, subtype};
    IMFActivate** list = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, hardware ? MFT_ENUM_FLAG_HARDWARE :
                         (MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER),
                         nullptr, &output, &list, &count))) return {};
    ComPtr<IMFTransform> result;
    for (UINT32 i = 0; i < count; ++i) {
        if (!result) {
            const auto hr = list[i]->ActivateObject(IID_PPV_ARGS(&result));
            if (FAILED(hr)) result.Reset();
            if (hardware && std::getenv("IPA_TRACE_VT_ENCODER"))
                std::fprintf(stderr, "[vt] hardware activation %#lx\n", hr);
        }
        list[i]->Release();
    }
    CoTaskMemFree(list);
    return result;
}

class FoundationEncoder final : public HostVideoEncoder {
    Apartment apartment;
    ComPtr<IMFTransform> transform;
    ComPtr<ICodecAPI> api;
    ComPtr<IMFMediaEventGenerator> events;
    unsigned credits = 0;
    uint32_t profile = 0, level = 0;
    bool realtime = false;
    MFT_OUTPUT_STREAM_INFO info{};
    std::vector<uint8_t> sps, pps;

    bool set(const GUID& key, uint32_t v) {
        VARIANT value{};
        value.vt = VT_UI4;
        value.ulVal = v;
        return api && SUCCEEDED(api->SetValue(&key, &value));
    }

    // Annex B to ISO/IEC 14496-15 avc1: no in-band parameter sets.
    // The Microsoft encoder uses one SPS and one PPS, including on IDRs.
    bool unpack(std::span<const uint8_t> bytes, Picture* picture) {
        size_t start = 0;
        bool vcl = false;
        for (size_t i = 0; i <= bytes.size(); ++i) {
            if (i < bytes.size() && (i < 2 || bytes[i] != 1 || bytes[i-1] || bytes[i-2])) continue;
            size_t end = i;
            while (end > start && bytes[end-1] == 0) --end;
            if (end > start) {
                if (!start) return false;
                const auto unit = bytes.subspan(start, end - start);
                const uint8_t type = unit[0] & 31;
                if (type == 7 || type == 8) {
                    if (unit.size() > 65535) return false;
                    (type == 7 ? sps : pps).assign(unit.begin(), unit.end());
                } else if (picture) {
                    if (type == 5 || type == 1) {
                        vcl = true;
                        picture->idr |= type == 5;
                        picture->reference |= (unit[0] & 0x60) != 0;
                    }
                    for (int shift = 24; shift >= 0; shift -= 8)
                        picture->data.push_back(uint8_t(unit.size() >> shift));
                    picture->data.insert(picture->data.end(), unit.begin(), unit.end());
                }
            }
            start = i + 1;
        }
        if (!picture) return true;
        if (!vcl || sps.size() < 4 || pps.empty()) return false;
        auto& config = picture->avcc;
        config = {1, sps[1], sps[2], sps[3], 0xff, 0xe1};
        for (const auto* unit : {&sps, &pps}) {
            if (unit == &pps) config.push_back(1);
            config.push_back(uint8_t(unit->size() >> 8));
            config.push_back(uint8_t(unit->size()));
            config.insert(config.end(), unit->begin(), unit->end());
        }
        if (sps[1] == 100) config.insert(config.end(), {0xfd, 0xf8, 0xf8, 0}); // High, 8-bit 4:2:0
        return true;
    }

public:
    ~FoundationEncoder() override {
        if (events) {
            ComPtr<IMFShutdown> shutdown;
            if (SUCCEEDED(transform.As(&shutdown))) shutdown->Shutdown();
        }
    }
    bool hardware() const override { return !!events; }
    bool start(const Settings& s, bool hw) {
        if (FAILED(apartment.hr)) return false;
        realtime = s.realtime;
        profile = s.profile;
        level = s.level;
        transform = find_encoder(MFVideoFormat_H264, hw);
        if (hw) {
            ComPtr<IMFAttributes> attributes;
            if (!transform || !check(transform.As(&events), "event generator") ||
                !check(transform->GetAttributes(&attributes), "attributes") ||
                !check(attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE), "unlock")) return false;
            attributes->SetUINT32(MF_LOW_LATENCY, TRUE);
        }
        if (!transform || !check(transform.As(&api), "codec API")) return false;
        set(CODECAPI_AVEncNumWorkerThreads, 1);
        // RealTime is a speed/quality hint, never real-time scheduling priority.
        set(CODECAPI_AVEncCommonQualityVsSpeed, s.realtime ? 85 : 50);
        set(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        if (s.buffer) set(CODECAPI_AVEncCommonBufferSize, s.buffer); // bytes for H.264
        if (!set(CODECAPI_AVEncMPVDefaultBPictureCount, 0) && hw && profile != 66) {
            if (std::getenv("IPA_TRACE_VT_ENCODER")) std::fprintf(stderr, "[vt] B picture setting unavailable\n");
            return false;
        }
        VARIANT low{};
        low.vt = VT_BOOL;
        low.boolVal = VARIANT_TRUE;
        api->SetValue(&CODECAPI_AVLowLatencyMode, &low);
        const auto format = [&](ComPtr<IMFMediaType>& type, GUID subtype) {
            return SUCCEEDED(MFCreateMediaType(&type)) &&
                   SUCCEEDED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) &&
                   SUCCEEDED(type->SetGUID(MF_MT_SUBTYPE, subtype)) &&
                   SUCCEEDED(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, s.width, s.height)) &&
                   SUCCEEDED(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, s.fps1000, 1000)) &&
                   SUCCEEDED(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1)) &&
                   SUCCEEDED(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        };
        ComPtr<IMFMediaType> out, in;
        if (!format(out, MFVideoFormat_H264) || !format(in, MFVideoFormat_NV12) ||
            FAILED(out->SetUINT32(MF_MT_AVG_BITRATE, s.bitrate)) ||
            FAILED(out->SetUINT32(MF_MT_MPEG2_PROFILE, s.profile)) ||
            (s.level && FAILED(out->SetUINT32(MF_MT_MPEG2_LEVEL, s.level))) ||
            !check(transform->SetOutputType(0, out.Get(), 0), "output type") ||
            !check(transform->SetInputType(0, in.Get(), 0), "input type") ||
            FAILED(transform->GetOutputStreamInfo(0, &info)) ||
            (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) && !info.cbSize) ||
            !check(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "begin") ||
            !check(transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "start")) return false;

        ComPtr<IMFMediaType> current;
        UINT32 size = 0;
        if (SUCCEEDED(transform->GetOutputCurrentType(0, &current)) &&
            SUCCEEDED(current->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) && size) {
            std::vector<uint8_t> header(size);
            if (SUCCEEDED(current->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), size, nullptr)))
                unpack(header, nullptr);
        }
        return true;
    }

    bool encode(std::span<const uint8_t> nv12, int64_t time, int64_t duration,
                bool force, std::vector<Picture>& pictures) override {
        SetThreadPriority(GetCurrentThread(), realtime ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL);
        ComPtr<IMFSample> input;
        ComPtr<IMFMediaBuffer> source;
        BYTE* p = nullptr;
        const DWORD size = DWORD(nv12.size());
        if (FAILED(MFCreateSample(&input)) || FAILED(MFCreateMemoryBuffer(size, &source)) ||
            FAILED(source->Lock(&p, nullptr, nullptr))) return false;
        std::memcpy(p, nv12.data(), size);
        source->Unlock();
        if (FAILED(source->SetCurrentLength(size)) || FAILED(input->AddBuffer(source.Get())) ||
            FAILED(input->SetSampleTime(time)) || FAILED(input->SetSampleDuration(duration))) return false;
        if (events && !wait_event(METransformNeedInput, pictures)) return false;
        if (force && !set(CODECAPI_AVEncVideoForceKeyFrame, 1)) return false;
        if (!check(transform->ProcessInput(0, input.Get(), 0), "input")) return false;
        if (!events) return pull(pictures);
        --credits;
        return wait_event(METransformHaveOutput, pictures);
    }

    // Hardware MFTs are asynchronous. Only admit one outstanding input:
    // a failed driver can then be replaced at an IDR without losing a
    // submitted frame or mixing output from two encoders.
    bool wait_event(MediaEventType wanted, std::vector<Picture>& pictures) {
        if (wanted == METransformNeedInput && credits) return true;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (std::chrono::steady_clock::now() < until) {
            ComPtr<IMFMediaEvent> event;
            HRESULT hr = events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) { Sleep(1); continue; }
            MediaEventType type;
            if (FAILED(hr) || FAILED(event->GetType(&type)) || FAILED(event->GetStatus(&hr)) || FAILED(hr)) return false;
            if (type == METransformNeedInput) ++credits;
            if (type == METransformHaveOutput) return type == wanted && pull(pictures) && pictures.size() == 1;
            if (type == wanted) return true;
        }
        return false;
    }

    // The Microsoft encoder adapts to a new average during encoding since
    // Windows 8 (H.264 Video Encoder, CODECAPI_AVEncCommonMeanBitRate).
    bool set_bitrate(uint32_t bits_per_second) override {
        return set(CODECAPI_AVEncCommonMeanBitRate, bits_per_second);
    }

    bool drain(std::vector<Picture>& pictures) override {
        return check(transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "drain") && pull(pictures);
    }

    bool pull(std::vector<Picture>& pictures) {
        for (;;) {
            ComPtr<IMFSample> output;
            ComPtr<IMFMediaBuffer> dest;
            const bool provides = (info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
            if (!provides && (FAILED(MFCreateSample(&output)) || FAILED(MFCreateMemoryBuffer(info.cbSize, &dest)) ||
                              FAILED(output->AddBuffer(dest.Get())))) return false;
            MFT_OUTPUT_DATA_BUFFER buffer{0, output.Get(), 0, nullptr};
            DWORD status = 0;
            const HRESULT hr = transform->ProcessOutput(0, 1, &buffer, &status);
            if (buffer.pEvents) buffer.pEvents->Release();
            if (provides) output.Attach(buffer.pSample);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
            DWORD length = 0;
            BYTE* p = nullptr;
            if (!check(hr, "output") || (buffer.dwStatus & MFT_OUTPUT_DATA_BUFFER_INCOMPLETE) ||
                !output || (provides && FAILED(output->ConvertToContiguousBuffer(&dest))) ||
                FAILED(dest->Lock(&p, nullptr, &length))) return false;
            const bool ok = unpack({p, length}, &pictures.emplace_back());
            dest->Unlock();
            if (ok && hardware()) return sps[1] == profile && (!level || sps[3] == level);
            if (!ok) {
                std::fprintf(stderr, "[vt] invalid AVC access unit (%lu bytes)\n", length);
                return false;
            }
        }
    }
};
} // namespace

bool HostVideoEncoder::available() {
    static const bool present = [] {
        if (std::getenv("IPA_TRACE_VT_ENCODER")) {
            Apartment apartment;
            const bool software = !!find_encoder(MFVideoFormat_HEVC);
            std::fprintf(stderr, "[vt] synchronous HEVC encoder MFT: %d\n", software);
            for (const GUID& subtype : {MFVideoFormat_HEVC, MFVideoFormat_H264}) {
                MFT_REGISTER_TYPE_INFO output{MFMediaType_Video, subtype};
                IMFActivate** list = nullptr;
                UINT32 count = 0;
                const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE,
                                             nullptr, &output, &list, &count);
                std::fprintf(stderr, "[vt] %s hardware encoder MFTs: %u (%#lx)\n",
                             subtype == MFVideoFormat_HEVC ? "HEVC" : "H.264", count, hr);
                for (UINT32 i = 0; i < count; ++i) list[i]->Release();
                CoTaskMemFree(list);
            }
        }
        return !!create({192, 128, 512000});
    }();
    return present;
}

std::unique_ptr<HostVideoEncoder> HostVideoEncoder::create(const Settings& s, bool software_only) {
    const bool allow_hw = !software_only && !std::getenv("IPA_SOFTWARE_VIDEO");
    auto encoder = std::make_unique<FoundationEncoder>();
    if (allow_hw && s.realtime) {
        if (encoder->start(s, true)) return encoder;
        encoder = std::make_unique<FoundationEncoder>();
    }
    if (!encoder->start(s, false)) {
        if (!allow_hw || s.realtime) return {};
        encoder = std::make_unique<FoundationEncoder>();
        if (!encoder->start(s, true)) return {};
    }
    return encoder;
}

} // namespace ipa

#else
namespace ipa {
bool HostVideoEncoder::available() { return false; }
std::unique_ptr<HostVideoEncoder> HostVideoEncoder::create(const Settings&, bool) { return {}; }
} // namespace ipa
#endif
