#include "camera_mf.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include "camera_modes.h"
#include <wrl.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <condition_variable>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>

namespace ipa {
namespace {
using namespace std::chrono_literals;
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10000000>>;
constexpr DWORD video = DWORD(MF_SOURCE_READER_FIRST_VIDEO_STREAM);

// 30 Hz as cameras state it: 30/1, 30000/1001 or, from a UVC interval of 333333, 10000000/333333.
bool thirty(UINT32 num, UINT32 den) { return den && num*1000ull >= den*29900ull && num*1000ull <= den*30100ull; }

// One outstanding read per reader, one callback object per connection. A late
// completion after unplug cannot feed a reconnected device or keep it alive.
struct Callback final : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                                   IMFSourceReaderCallback> {
    std::mutex mutex;
    std::condition_variable_any ready;
    ComPtr<IMFSample> sample;
    LONGLONG time = 0;
    bool done = false, failed = false;

    STDMETHODIMP OnReadSample(HRESULT hr, DWORD, DWORD flags, LONGLONG pts, IMFSample* buffer) override {
        {
            std::lock_guard lock(mutex);
            failed = FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM |
                                            MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED | MF_SOURCE_READERF_NATIVEMEDIATYPECHANGED));
            time = pts;
            sample = buffer;
            done = true;
        }
        ready.notify_one();
        return S_OK;
    }
    STDMETHODIMP OnFlush(DWORD) override { return S_OK; }
    STDMETHODIMP OnEvent(DWORD, IMFMediaEvent*) override { return S_OK; }
};

struct Devices {
    IMFActivate** elements = nullptr;
    UINT32 count = 0;
    ~Devices() {
        for (UINT32 i = 0; i < count; ++i) elements[i]->Release();
        CoTaskMemFree(elements);
    }
};

auto reader_factory() {
    // Only the physical source needs these DLLs. Keep them mapped
    // for the process lifetime, including any late COM callbacks.
    static const auto rw = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static const auto create = reinterpret_cast<decltype(&MFCreateSourceReaderFromMediaSource)>(
        rw ? GetProcAddress(rw, "MFCreateSourceReaderFromMediaSource") : nullptr);
    return create;
}

bool enumerate_devices(Devices& list) {
    static const auto mf = LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mf || !reader_factory()) return false;
    static const auto enumerate = reinterpret_cast<decltype(&MFEnumDeviceSources)>(
        GetProcAddress(mf, "MFEnumDeviceSources"));
    if (!enumerate) return false;
    ComPtr<IMFAttributes> attr;
    if (FAILED(MFCreateAttributes(&attr, 1)) ||
        FAILED(attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) ||
        FAILED(enumerate(attr.Get(), &list.elements, &list.count))) return false;
    return list.count != 0;
}

// Pin one physical input for this run, even across Stop / Start. Unplugging
// it must never silently grant access to a different camera.
struct Input {
    std::wstring link;
    std::filesystem::path record;
    bool hd = false;
};

// Only a native mode at this size and rate can provide the HD stream.
bool hd_mode(IMFAttributes* attributes) {
    UINT32 w, h, num, den;
    return SUCCEEDED(MFGetAttributeSize(attributes, MF_MT_FRAME_SIZE, &w, &h)) && w == 1280 && h == 720 &&
           SUCCEEDED(MFGetAttributeRatio(attributes, MF_MT_FRAME_RATE, &num, &den)) && thirty(num, den);
}

// present() selects the link once. Its published formats stay immutable
// for this process, even when an authorized reader learns a new mode.
const Input& input_device(const std::filesystem::path& cache = {}) {
    static const Input selected = [&cache] {
        Devices list;
        Input result;
        if (!enumerate_devices(list)) return result;
        for (UINT32 i = 0; i < list.count && result.link.empty(); ++i) {
            UINT32 length = 0;
            WCHAR* link = nullptr;
            if (SUCCEEDED(list.elements[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                                               &link, &length))) {
                if (length) {
                    result.link.assign(link, length);
                    result.record = camera_modes::file(cache, result.link);
                    result.hd = camera_modes::known_hd(result.record);
                }
                CoTaskMemFree(link);
            }
        }
        return result;
    }();
    return selected;
}

struct Connection {
    bool hd = false;
    ComPtr<IMFActivate> device;
    ComPtr<IMFMediaSource> source;
    ComPtr<IMFSourceReader> reader;
    ComPtr<Callback> callback;
    UINT32 width = 0, height = 0;
    LONG stride = 0;
    int64_t duration = 0;

    ~Connection() {
        if (source) source->Shutdown();
        reader.Reset();
        if (device) device->ShutdownObject();
    }

    bool open(const std::wstring& selected, std::stop_token stop) {
        Devices list;
        if (selected.empty() || !enumerate_devices(list)) return false;
        const auto create = reader_factory();
        ComPtr<IMFAttributes> attr;
        for (UINT32 i = 0; i < list.count && !stop.stop_requested(); ++i) {
            WCHAR* link = nullptr;
            UINT32 length = 0;
            if (FAILED(list.elements[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                                                           &link, &length))) continue;
            const bool match = length && selected == link;
            CoTaskMemFree(link);
            if (!match) continue;
            device = list.elements[i];
            break;
        }
        if (!device || stop.stop_requested() || FAILED(device->ActivateObject(IID_PPV_ARGS(&source)))) return false;
        callback = Microsoft::WRL::Make<Callback>();
        if (!callback || stop.stop_requested() || FAILED(MFCreateAttributes(attr.ReleaseAndGetAddressOf(), 2)) ||
            FAILED(attr->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, callback.Get())) ||
            FAILED(attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE)) ||
            FAILED(create(source.Get(), attr.Get(), &reader))) return false;
        return configure(stop, input_device().record);
    }

    bool configure(std::stop_token stop, const std::filesystem::path& record = {}) {
        if (FAILED(reader->SetStreamSelection(DWORD(MF_SOURCE_READER_ALL_STREAMS), FALSE)) ||
            FAILED(reader->SetStreamSelection(video, TRUE))) return false;

        // The advertised mode is 30 Hz. Never duplicate a slower input.
        // HD requires an exact native mode, including on reconnect.
        ComPtr<IMFMediaType> best;
        UINT32 cost = 0;
        bool has_hd = false;
        for (DWORD i = 0; !stop.stop_requested(); ++i) {
            ComPtr<IMFMediaType> type;
            const HRESULT hr = reader->GetNativeMediaType(video, i, &type);
            if (hr == MF_E_NO_MORE_TYPES) {
                if (!stop.stop_requested()) camera_modes::save(record, has_hd);
                break;
            }
            if (FAILED(hr) || !type) break;
            const bool exact = hd_mode(type.Get());
            has_hd |= exact;
            if (hd && !exact) continue;
            UINT32 w, h, num, den;
            if (FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)) ||
                FAILED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den)) ||
                w < 640 || h < 480 || ((w | h) & 1) || w > 4096 || h > 2160 || !thirty(num, den)) continue;
            const UINT32 score = w + h;
            if (best && score >= cost) continue;
            best = type;
            cost = score;
        }
        if (!best || stop.stop_requested() || FAILED(reader->SetCurrentMediaType(video, nullptr, best.Get()))) return false;
        ComPtr<IMFMediaType> rgb, actual;
        GUID format{};
        UINT32 num, den, pitch;
        if (FAILED(MFCreateMediaType(&rgb)) || FAILED(rgb->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video)) ||
            FAILED(rgb->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32)) ||
            FAILED(reader->SetCurrentMediaType(video, nullptr, rgb.Get())) ||
            FAILED(reader->GetCurrentMediaType(video, &actual)) ||
            FAILED(actual->GetGUID(MF_MT_SUBTYPE, &format)) || format != MFVideoFormat_RGB32 ||
            FAILED(MFGetAttributeSize(actual.Get(), MF_MT_FRAME_SIZE, &width, &height)) ||
            FAILED(MFGetAttributeRatio(actual.Get(), MF_MT_FRAME_RATE, &num, &den)) ||
            !thirty(num, den) || width < 640 || height < 480 || ((width | height) & 1) || width > 4096 || height > 2160) return false;
        if (hd && !hd_mode(actual.Get())) return false;
        duration = (10000000LL * den + num / 2) / num;
        if (SUCCEEDED(actual->GetUINT32(MF_MT_DEFAULT_STRIDE, &pitch))) stride = LONG(pitch);
        else if (FAILED(MFGetStrideForBitmapInfoHeader(format.Data1, width, &stride))) return false;
        return duration > 0;
    }

    bool copy(IMFSample* sample, CameraFrame& out) const {
        ComPtr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
        out.width = hd ? 1280 : 640;
        out.height = hd ? 720 : 480;
        out.duration = duration;
        LONGLONG length;
        if (SUCCEEDED(sample->GetSampleDuration(&length)) && length > 0) out.duration = length;
        const size_t row = width * 4;
        out.bgra.resize(out.width * out.height * 4);
        ComPtr<IMF2DBuffer2> surface;
        BYTE *top, *base;
        DWORD bytes;
        LONG pitch;
        if (SUCCEEDED(buffer.As(&surface))) {
            if (FAILED(surface->Lock2DSize(MF2DBuffer_LockFlags_Read, &top, &pitch, &base, &bytes))) return false;
        } else {
            if (FAILED(buffer->Lock(&base, nullptr, &bytes))) return false;
            pitch = stride;
            top = base;
        }
        const int64_t delta = int64_t(pitch) * (height - 1);
        const int64_t first = surface ? top - base : std::max<int64_t>(0, -delta);
        const bool valid = std::abs(int64_t(pitch)) >= int64_t(row) && first >= 0 && first + delta >= 0 &&
                           std::max(first, first + delta) + int64_t(row) <= bytes;
        if (valid) {
            const UINT32 unit = std::min(width/4, height/3);
            const UINT32 w = hd ? width : 4*unit, h = hd ? height : 3*unit;
            const UINT32 x0 = (width - w)/2, y0 = (height - h)/2;
            for (UINT32 y = 0; y < out.height; ++y) {
                const auto sy = y0 + ((2*y+1)*h)/(2*out.height);
                const BYTE* src = base + first + int64_t(pitch)*sy + 4*x0;
                auto dest = out.bgra.data() + out.width*4*y;
                if (w == out.width) std::memcpy(dest, src, out.width*4);
                else for (UINT32 x = 0; x < out.width; ++x)
                    std::memcpy(dest+4*x, src+4*(((2*x+1)*w)/(2*out.width)), 4);
                for (size_t i = 3; i < out.width*4; i += 4) dest[i] = 255;
            }
        }
        if (surface) surface->Unlock2D();
        else buffer->Unlock();
        return valid;
    }

    bool next(std::stop_token stop, CameraFrame& out, LONGLONG& time) {
        if (stop.stop_requested() || FAILED(reader->ReadSample(video, 0, nullptr, nullptr, nullptr, nullptr))) return false;
        ComPtr<IMFSample> sample;
        {
            std::unique_lock lock(callback->mutex);
            if (!callback->ready.wait_for(lock, stop, 5s, [&] { return callback->done; }) ||
                callback->failed || stop.stop_requested()) return false;
            callback->done = false;
            time = callback->time;
            sample = std::move(callback->sample);
        }
        return !sample || copy(sample.Get(), out); // a stream tick has no image
    }
};
}

bool CameraReader::present(const std::filesystem::path& cache) {
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) return false;
    bool found = false;
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
        found = !input_device(cache).link.empty();
        MFShutdown();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return found;
}

bool CameraReader::advertises_hd() { return input_device().hd; }

void CameraReader::capture(int64_t now, bool hd) {
    const auto stop = stop_.get_token();
    const auto start = Clock::now();
    const std::wstring selected = input_device().link;
    uint64_t sequence = 0;
    int64_t last = -1;
    while (!stop.stop_requested()) {
        {
            Connection stream;
            stream.hd = hd;
            if (stream.open(selected, stop)) {
                std::optional<int64_t> first;
                int64_t origin = 0;
                while (!stop.stop_requested()) {
                    CameraFrame frame;
                    LONGLONG pts = 0;
                    if (!stream.next(stop, frame, pts)) break;
                    if (frame.bgra.empty()) continue;
                    if (!first) {
                        first = pts;
                        origin = std::max(last+1, now + std::chrono::duration_cast<Ticks>(Clock::now()-start).count());
                    }
                    if (pts < *first || uint64_t(pts) - uint64_t(*first) >= uint64_t(INT64_MAX-origin)) break;
                    frame.pts = origin + (pts - *first);
                    if (frame.pts <= last) continue;
                    last = frame.pts;
                    frame.number = sequence++;
                    std::lock_guard lock(mutex_);
                    if (!stop.stop_requested()) latest_ = std::move(frame);
                }
            }
            std::lock_guard lock(mutex_);
            latest_.reset();
        }
        std::unique_lock lock(mutex_);
        std::condition_variable_any retry;
        retry.wait_for(lock, stop, 2s, [] { return false; });
    }
}

std::shared_ptr<CameraReader> CameraReader::open(int64_t now, bool hd, std::function<void()> finished) {
    auto self = std::make_shared<CameraReader>();
    try {
        std::thread([self, now, hd, finished = std::move(finished)] {
            if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET))) {
                    try { self->capture(now, hd); }
                    catch (...) { std::fprintf(stderr, "[camera] capture stopped\n"); }
                    MFShutdown();
                }
                CoUninitialize();
            }
            finished();
        }).detach();
    } catch (const std::system_error&) {
        return {};
    }
    return self;
}

void CameraReader::close() {
    stop_.request_stop();
    std::lock_guard lock(mutex_);
    latest_.reset();
}

bool CameraReader::read(CameraFrame& frame) {
    std::lock_guard lock(mutex_);
    if (stop_.stop_requested() || !latest_) return false;
    frame = std::move(*latest_);
    latest_.reset();
    return true;
}
} // namespace ipa
