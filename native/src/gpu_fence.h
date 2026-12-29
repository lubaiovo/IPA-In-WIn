#pragma once
#include "gpu_call.h"
#include "surface_fence_completion.h"
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace ipa::gpu {
using Microsoft::WRL::ComPtr;
inline bool removed(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

[[noreturn]] inline void lost(HRESULT hr, const char* operation) {
    char text[256];
    std::snprintf(text, sizeof text, "D3D12 device removed (0x%08lx) at %s. Graphics device lost. Please reopen the app.",
                  (unsigned long)hr, operation);
    throw std::runtime_error(text);
}

inline HRESULT reason(ID3D12Fence* fence) {
    ComPtr<ID3D12Device> device;
    const HRESULT hr = fence->GetDevice(IID_PPV_ARGS(&device));
    return FAILED(hr) ? hr : device->GetDeviceRemovedReason();
}

inline UINT64 completed(ID3D12Fence* fence) {
    const auto done = fence->GetCompletedValue();
    if (done == UINT64_MAX) lost(reason(fence), "GetCompletedValue");
    return done;
}

struct Command {
    const char* name;
    ID3D12CommandQueue* queue;
    ID3D12CommandList* list = nullptr;
    UINT64 ticket = 0;
    UINT64 metal_queue = 0;
};

// With tracing enabled check the actual producer, including paging. Every
// internal queue edge must point back to a previously published signal.
// SetPrivateData ties the watermark to the fence lifetime, not its address.
inline bool trace() {
    static const bool enabled = std::getenv("IPA_D3D12_WAIT_TRACE") != nullptr;
    return enabled;
}
inline constexpr GUID producer_id{0xe4e95ade,0x8e37,0x43f3,{0x84,0x44,0xae,0xf3,0xc2,0x8f,0xb9,0x52}};
struct Producer { UINT64 value; ID3D12CommandQueue* queue; ID3D12CommandList* list; };
inline void published(ID3D12Fence* fence, UINT64 value, Command cmd) {
    if (!trace()) return;
    const Producer p{value, cmd.queue, cmd.list};
    if (FAILED(fence->SetPrivateData(producer_id, sizeof p, &p)))
        std::fprintf(stderr, "[gpu-signal] failed to record producer for fence=%p\n", (void*)fence);
    std::fprintf(stderr, "[gpu-signal] queue=%p list=%p fence=%p value=%llu op=%s ticket=%llu metal_queue=%llu\n",
        (void*)cmd.queue, (void*)cmd.list, (void*)fence, value, cmd.name, cmd.ticket, cmd.metal_queue);
}
inline HRESULT signal(ID3D12Fence* fence, UINT64 value, Command cmd) {
    const auto hr = cmd.queue->Signal(fence, value);
    if (SUCCEEDED(hr)) published(fence, value, cmd);
    return hr;
}
inline void verify(ID3D12Fence* fence, UINT64 value, ID3D12CommandQueue* queue, const char* name) {
    if (!trace() || !value) return;
    Producer p{};
    UINT size = sizeof p;
    const bool known = SUCCEEDED(fence->GetPrivateData(producer_id, &size, &p));
    std::fprintf(stderr, "[gpu-edge] queue=%p op=%s fence=%p target=%llu producer=%p list=%p published=%llu\n",
        (void*)queue, name, (void*)fence, value, (void*)p.queue, (void*)p.list, p.value);
    if (!known || p.value < value)
        throw std::logic_error(std::string("D3D12 wait without submitted signal: ") + name);
}
inline HRESULT depend(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value, const char* name) {
    verify(fence, value, queue, name);
    return queue->Wait(fence, value);
}

// Inject one late observation per process. Never signal a real fence or
// change a queue's submission order. In particular don't consume a reused
// auto-reset event until the injected interval ends.
inline DWORD diagnostic_delay(UINT64 target) {
    static const DWORD delay = [] {
        const char* s = std::getenv("IPA_D3D12_FENCE_DELAY_MS");
        return s ? DWORD((std::min)(30000ul, std::strtoul(s, nullptr, 10))) : 0ul;
    }();
    static std::atomic<bool> used{};
    return delay && target && !used.exchange(true) ? delay : 0;
}

using Event = Microsoft::WRL::Wrappers::Event;

// An armed auto-reset event cannot be used for a later value, even if
// GetCompletedValue raced ahead of the notification. Retire abandoned
// registrations separately. Normally this path runs only on process exit.
struct Registration {
    Event& event;
    bool consumed = false;
    ~Registration() {
        if (consumed || WaitForSingleObject(event.Get(), 0) == WAIT_OBJECT_0) return;
        try {
            static std::mutex mutex;
            static std::vector<Event> pending;
            std::lock_guard lock(mutex);
            std::erase_if(pending, [](const Event& e) { return WaitForSingleObject(e.Get(), 0) == WAIT_OBJECT_0; });
            pending.emplace_back(std::move(event));
        } catch (...) {
            event.Detach(); // out of memory: let Windows close this handle at exit
        }
    }
};

inline void wait(ID3D12Fence* fence, UINT64 value, Command cmd, Event* reusable = nullptr,
                 ID3D12Fence* dependency = nullptr, UINT64 target = 0) {
    using namespace surface_fence;
    const UINT64 first = completed(fence);
    const auto delay = GpuCall::current && GpuCall::current->capture ? 0ul : diagnostic_delay(value);
    if (!delay && first >= value) return;
    verify(fence, value, cmd.queue, cmd.name);
    Event local;
    auto& event = reusable ? *reusable : local;
    if (!event.IsValid()) {
        event.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!event.IsValid()) throw std::runtime_error("CreateEvent for GPU fence failed");
    }
    const auto hr = fence->SetEventOnCompletion(value, event.Get());
    if (FAILED(hr)) {
        const auto why = reason(fence);
        if (FAILED(why) || removed(hr)) lost(FAILED(why) ? why : hr, "SetEventOnCompletion");
        throw std::runtime_error("D3D12 SetEventOnCompletion failed " + std::to_string(hr));
    }
    Registration registration{event};
    const auto start = GetTickCount64();
    auto last_progress = start, report = start + 2000;
    UINT64 previous = first;
    for (;;) {
        // One registration. A timeout is a chance to inspect progress,
        // removal and task exit, never evidence of a deadlock by itself.
        DWORD slice = 50;
        if (auto* call = GpuCall::current; call && call->capture) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                call->deadline - GpuCall::Clock::now()).count();
            if (left <= 0) throw GpuCancelled();
            slice = (std::min)(slice, DWORD(left));
        }
        const auto elapsed = GetTickCount64() - start;
        if (elapsed < delay) Sleep((std::min)(slice, DWORD(delay - elapsed)));
        const DWORD result = elapsed < delay ? WAIT_TIMEOUT : WaitForSingleObject(event.Get(), slice);
        const auto error = result == WAIT_FAILED ? GetLastError() : 0;
        const auto done = completed(fence);
        if (result == WAIT_OBJECT_0 && classify(done, value) == Status::Ready) {
            registration.consumed = true;
            return;
        }
        const auto why = reason(fence);
        if (FAILED(why)) lost(why, cmd.name);
        if (result != WAIT_TIMEOUT)
            throw std::runtime_error(std::string("D3D12 invalid fence notification at ") + cmd.name +
                " wait=" + std::to_string(result) + " error=" + std::to_string(error) +
                " done=" + std::to_string(done) + " target=" + std::to_string(value));
        // Completion wins a timeout/exit race. A late notification
        // belongs to this registration, not to the next submitted list.
        if (elapsed >= delay && done >= value) return;
        if (GpuCall::cancelled()) throw GpuCancelled();
        const auto now = GetTickCount64();
        if (done != previous) { previous = done; last_progress = now; }
        if (now >= report) {
            std::fprintf(stderr, "[gpu-wait] pid=%u tid=%lu queue=%p op=%s list=%p ticket=%llu metal_queue=%llu "
                "fence=%p target=%llu before=%llu done=%llu elapsed_ms=%llu unchanged_ms=%llu "
                "dependency=%p dep_target=%llu dep_done=%llu reason=0x%08lx injected_ms=%lu\n",
                GpuCall::current ? GpuCall::current->pid : 0, GetCurrentThreadId(), (void*)cmd.queue, cmd.name,
                (void*)cmd.list, cmd.ticket, cmd.metal_queue, (void*)fence, value, first, done, now-start,
                now-last_progress, (void*)dependency, target, dependency ? completed(dependency) : 0, (unsigned long)why, delay);
            report = now + 5000;
        }
    }
}
} // namespace ipa::gpu
