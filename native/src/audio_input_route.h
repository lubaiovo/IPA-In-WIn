#pragma once

#include <windows.h>
#include <mmdeviceapi.h>
#include <wrl/implements.h>
#include <atomic>

namespace ipa {

// mmdeviceapi.h: the default can change while the old headset remains
// plugged in and its capture client keeps returning good packets. The
// callback must not wait, touch the client, or unregister itself. Each
// registration has its own flag, with no pointers back into the stream.
class AudioInputRoute final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMMNotificationClient> {
public:
    bool changed() const { return changed_.load(std::memory_order_relaxed); }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eCapture && role == eMultimedia) changed_.store(true, std::memory_order_relaxed);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    std::atomic<bool> changed_{false};
};

} // namespace ipa
