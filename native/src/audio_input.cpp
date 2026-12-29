#include "audio_input.h"
#include "audio_input_route.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <cmath>
#include <vector>

namespace ipa {
namespace {
using Microsoft::WRL::ComPtr;

// Windows SDK audioclient.h: shared capture, with the audio engine doing
// sample-rate and channel conversion from the default multimedia endpoint.
class Endpoint final : public AudioInput::Source {
    ComPtr<IMMDeviceEnumerator> enumerator_;
    ComPtr<AudioInputRoute> route_;
    ComPtr<IAudioClient> client_;
    ComPtr<IAudioCaptureClient> capture_;
    bool initialized_ = false, running_ = false;
public:
    ~Endpoint() override {
        if (running_) client_->Stop();
        capture_.Reset();
        client_.Reset();
        if (route_) enumerator_->UnregisterEndpointNotificationCallback(route_.Get());
        route_.Reset();
        enumerator_.Reset();
        if (initialized_) CoUninitialize();
    }
    long start(AudioInput& input) override {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) return hr;
        initialized_ = true;
        ComPtr<IMMDevice> device;
        WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT, 1, AudioInput::kRate,
                            AudioInput::kRate * sizeof(float), sizeof(float), 32, 0};
        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (FAILED(hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator_)))) return hr;
        // Register before selecting: a change during activation must
        // retire this client too, even if its Start succeeds.
        auto route = Microsoft::WRL::Make<AudioInputRoute>();
        if (!route) return E_OUTOFMEMORY;
        if (FAILED(hr = enumerator_->RegisterEndpointNotificationCallback(route.Get()))) return hr;
        route_ = std::move(route);
        if (FAILED(hr = enumerator_->GetDefaultAudioEndpoint(eCapture, eMultimedia, &device))) return hr;
        if (input.stopping()) return E_ABORT;
        if (FAILED(hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(client_.GetAddressOf())))) return hr;
        if (input.stopping()) return E_ABORT;
        if (FAILED(hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1'000'000, 0, &format, nullptr)) || // 100 ms
            FAILED(hr = client_->GetService(IID_PPV_ARGS(&capture_)))) return hr;
        if (input.stopping()) return E_ABORT;
        if (FAILED(hr = client_->Start())) return hr;
        running_ = true;
        return 0;
    }
    bool reroute() const override { return route_->changed(); }
    bool poll(AudioInput& sink) override {
        // Bound each batch so a busy producer cannot prevent Stop.
        for (unsigned i = 0; i < 32; ++i) {
            if (reroute()) return false;
            BYTE* bytes = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            const HRESULT hr = capture_->GetBuffer(&bytes, &frames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) break;
            if (FAILED(hr)) return false;
            sink.packet(flags & AUDCLNT_BUFFERFLAGS_SILENT ? nullptr : bytes, frames,
                        (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0);
            if (FAILED(capture_->ReleaseBuffer(frames))) return false;
        }
        return true;
    }
};

class Tone final : public AudioInput::Source {
    LARGE_INTEGER begin_{}, second_{};
    uint64_t made_ = 0;
public:
    long start(AudioInput&) override {
        QueryPerformanceFrequency(&second_);
        QueryPerformanceCounter(&begin_);
        return 0;
    }
    bool poll(AudioInput& sink) override {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const uint64_t due = uint64_t(now.QuadPart - begin_.QuadPart) * AudioInput::kRate / uint64_t(second_.QuadPart);
        std::vector<float> samples(size_t(std::min<uint64_t>(due - made_, AudioInput::kCapacity)));
        for (auto& sample : samples) sample = .25f * float(std::sin(double(made_++ % 48) * (6.283185307179586 / 48)));
        sink.packet(reinterpret_cast<const uint8_t*>(samples.data()), uint32_t(samples.size()), false);
        return true;
    }
};
} // namespace

std::unique_ptr<AudioInput::Source> default_microphone() { return std::make_unique<Endpoint>(); }
std::unique_ptr<AudioInput::Source> tone_source() { return std::make_unique<Tone>(); }
} // namespace ipa
