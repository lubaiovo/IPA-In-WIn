#include "d3d12_surface.h"
#include "metal_wide.h"
#include "d3d12_surface_capacity.h"
#include "graphics_driver.h"
#include "gpu_fence.h"
#include "frame_capture_pixels.h"
#include "frame_capture_rows.h"
#include "frame_scene_samples.h"
#include <d3d12sdklayers.h>
#include <algorithm>
#include <mutex>
#include <filesystem>
#include <cstring>
#include <stdexcept>
#include <optional>
#include <utility>
#include <string>
#include <cstdio>
#include <chrono>
#include <cstdlib>

namespace ipa {
namespace {
void checked(HRESULT hr, const char* operation) {
    if (gpu::removed(hr)) gpu::lost(hr, operation);
    if (FAILED(hr)) {
        char code[16];
        std::snprintf(code, sizeof(code), "0x%08lx", static_cast<unsigned long>(hr));
        throw std::runtime_error(std::string(operation) + " " + code);
    }
}
D3D12_TEXTURE_COPY_LOCATION texture(ID3D12Resource* resource) {
    D3D12_TEXTURE_COPY_LOCATION location{};
    location.pResource = resource;
    location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    return location;
}
D3D12_TEXTURE_COPY_LOCATION buffer(ID3D12Resource* resource, D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint) {
    D3D12_TEXTURE_COPY_LOCATION location{};
    location.pResource = resource;
    location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    location.PlacedFootprint = footprint;
    return location;
}
} // namespace

// An App draws little and often, and waits for most of it. Beside a program
// that keeps the GPU full (a game, a game engine's editor), each of those waits
// at the same priority is one frame of that program: the Bilibili player drew
// 22 frames a second instead of 60. IPA_GPU_PRIORITY=normal is for comparison.
Microsoft::WRL::ComPtr<ID3D12CommandQueue> D3D12Surface::create_queue(ID3D12Device* device) {
    const char* priority = std::getenv("IPA_GPU_PRIORITY");
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    desc.Priority = priority && !std::strcmp(priority, "normal") ? D3D12_COMMAND_QUEUE_PRIORITY_NORMAL : D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    checked(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
    return queue;
}

Microsoft::WRL::ComPtr<ID3D12Device> D3D12Surface::create_device() {
    static std::once_flag first_device;
    std::call_once(first_device, [] {
        if (GetEnvironmentVariableW(L"IPA_D3D12_WARP", nullptr, 0)) {
            // Microsoft's redistributable WARP is loaded by absolute path
            // before creating a DXGI adapter. Missing packages fall back to
            // the Windows adapter. Keep the driver loaded for every device.
            std::wstring exe(32768, L'\0');
            const DWORD length = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
            if (length && length < exe.size()) {
                exe.resize(length);
                const auto path = std::filesystem::path(exe).parent_path() / L"WARP" / L"d3d10warp.dll";
                if (!LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32))
                    std::fprintf(stderr, "[D3D12] using system WARP (packaged driver load error %lu)\n", GetLastError());
            }
        }
        if (GetEnvironmentVariableW(L"IPA_D3D12_DRED", nullptr, 0)) {
            Ptr<ID3D12DeviceRemovedExtendedDataSettings> dred;
            checked(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)), "D3D12 DRED settings");
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
        if (!GetEnvironmentVariableW(L"IPA_D3D12_DEBUG", nullptr, 0)) return;
        Ptr<ID3D12Debug> debug;
        checked(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "D3D12 graphics diagnostics");
        debug->EnableDebugLayer();
        wchar_t mode[4]{};
        Ptr<ID3D12Debug1> thorough; // 2: also what the shaders read, many times slower
        if (GetEnvironmentVariableW(L"IPA_D3D12_DEBUG", mode, 4) == 1 && mode[0] == L'2' && SUCCEEDED(debug.As(&thorough)))
            thorough->SetEnableGPUBasedValidation(TRUE);
    });
    Ptr<IDXGIAdapter> adapter;
    std::unique_lock driver(graphics_driver_mutex);
    if (GetEnvironmentVariableW(L"IPA_D3D12_WARP", nullptr, 0)) {
        Ptr<IDXGIFactory4> factory;
        checked(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
        checked(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
    }
    Ptr<ID3D12Device> device;
    checked(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
    driver.unlock();
    // IPA_D3D12_DEBUG: the debug layer's warnings and errors go to stderr
    // as they happen, with the device that made the call.
    Ptr<ID3D12InfoQueue1> messages;
    if (GetEnvironmentVariableW(L"IPA_D3D12_DEBUG", nullptr, 0) && SUCCEEDED(device.As(&messages))) {
        // Report and continue: the layer otherwise raises 0x87d on corruption.
        for (auto severity : {D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR})
            messages->SetBreakOnSeverity(severity, FALSE);
        messages->SetMuteDebugOutput(TRUE); // the callback below is the only output
        DWORD cookie = 0;
        messages->RegisterMessageCallback([](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                                             LPCSTR text, void*) {
            if (severity <= D3D12_MESSAGE_SEVERITY_WARNING)
                std::fprintf(stderr, "[D3D12] %s %d: %s\n", severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning", int(id), text);
        }, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
    }
    return device;
}

void D3D12Surface::report_removal(ID3D12Device* device) {
    static std::once_flag once;
    if (!device || !GetEnvironmentVariableW(L"IPA_D3D12_DRED", nullptr, 0)) return;
    std::call_once(once, [device] {
        std::fprintf(stderr, "[DRED] removed reason 0x%08lx\n", static_cast<unsigned long>(device->GetDeviceRemovedReason()));
        Ptr<ID3D12DeviceRemovedExtendedData1> dred;
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) return;
        D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
        if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput1(&crumbs))) {
            for (auto* node = crumbs.pHeadAutoBreadcrumbNode; node; node = node->pNext) {
                const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
                if (done >= node->BreadcrumbCount) continue; // finished lists
                std::fprintf(stderr, "[DRED] list %p queue %p: %u of %u operations done\n", (void*)node->pCommandList,
                             (void*)node->pCommandQueue, done, node->BreadcrumbCount);
                const UINT first = done > 8 ? done - 8 : 0, last = (std::min)(node->BreadcrumbCount, done + 4);
                for (UINT i = first; i < last; ++i)
                    std::fprintf(stderr, "[DRED]   %c%u op %d\n", i == done ? '>' : ' ', i, int(node->pCommandHistory[i]));
            }
        }
        D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
        if (SUCCEEDED(dred->GetPageFaultAllocationOutput1(&fault)) && fault.PageFaultVA) {
            std::fprintf(stderr, "[DRED] page fault at 0x%llx\n", (unsigned long long)fault.PageFaultVA);
            for (auto* a = fault.pHeadExistingAllocationNode; a; a = a->pNext)
                std::fprintf(stderr, "[DRED]   live %p type %d\n", (void*)a->pObject, int(a->AllocationType));
            for (auto* a = fault.pHeadRecentFreedAllocationNode; a; a = a->pNext)
                std::fprintf(stderr, "[DRED]   freed %p type %d\n", (void*)a->pObject, int(a->AllocationType));
        }
        std::fflush(stderr);
    });
}

D3D12Surface::D3D12Surface(HWND window, UINT width, UINT height, ID3D12Device* device, DXGI_FORMAT format)
    : device_(device), width_(width), height_(height) {
    if (!width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("invalid D3D12 surface dimensions");
    Ptr<IDXGIFactory2> factory;
    checked(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    if (!device_) device_ = create_device();
    queue_ = create_queue(device_.Get());
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    // Flip-model swap chains take no sRGB format. An sRGB drawable already holds
    // encoded bytes, which CopyResource moves unchanged into the UNORM buffer of
    // the same type group; the display reads them as sRGB either way.
    desc.Format = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM :
                  format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : format;
    desc.SampleDesc.Count = 1;
    desc.BufferCount = static_cast<UINT>(targets_.size());
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    Ptr<IDXGISwapChain1> chain;
    if (window)
        checked(factory->CreateSwapChainForHwnd(queue_.Get(), window, &desc, nullptr, nullptr, &chain),
                ("CreateSwapChainForHwnd (DXGI format " + std::to_string(format) + ")").c_str());
    else
        checked(factory->CreateSwapChainForComposition(queue_.Get(), &desc, nullptr, &chain),
                ("CreateSwapChainForComposition (DXGI format " + std::to_string(format) + ")").c_str());
    checked(chain.As(&swap_), "IDXGISwapChain3");
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = desc.BufferCount;
    checked(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&views_)), "CreateDescriptorHeap");
    descriptor_stride_ = device_->GetDescriptorHandleIncrementSize(heap.Type);
    acquire_targets();
    checked(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator_)), "CreateCommandAllocator");
    checked(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator_.Get(), nullptr, IID_PPV_ARGS(&list_)), "CreateCommandList");
    checked(list_->Close(), "Close initial command list");
    checked(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&base_allocator_)), "CreateCommandAllocator");
    checked(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, base_allocator_.Get(), nullptr, IID_PPV_ARGS(&base_list_)), "CreateCommandList");
    checked(base_list_->Close(), "Close initial command list");
    checked(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "CreateFence");
    event_.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!event_.IsValid()) checked(HRESULT_FROM_WIN32(GetLastError()), "Create fence event");
}

void D3D12Surface::acquire_targets() {
    auto handle = views_->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < targets_.size(); ++i) {
        checked(swap_->GetBuffer(i, IID_PPV_ARGS(&targets_[i])), "GetBuffer");
        device_->CreateRenderTargetView(targets_[i].Get(), nullptr, handle);
        handle.ptr += descriptor_stride_;
    }
    auto target = targets_[0]->GetDesc();
    capacity_width_ = UINT(target.Width);
    capacity_height_ = target.Height;
    device_->GetCopyableFootprints(&target, 0, 1, 0, &footprint_, nullptr, nullptr, &transfer_bytes_);
}

D3D12Surface::Ptr<ID3D12Resource> D3D12Surface::make_transfer_buffer(UINT64 bytes, bool for_upload) const {
    Ptr<ID3D12Resource> resource;
    D3D12_RESOURCE_DESC staging{};
    staging.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    staging.Width = bytes;
    staging.Height = staging.DepthOrArraySize = staging.MipLevels = staging.SampleDesc.Count = 1;
    staging.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES properties{};
    properties.CreationNodeMask = properties.VisibleNodeMask = 1;
    properties.Type = for_upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
    const auto state = for_upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST;
    checked(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &staging, state,
            nullptr, IID_PPV_ARGS(&resource)), for_upload ? "Create upload buffer" : "Create readback buffer");
    return resource;
}

void D3D12Surface::ensure_readback(bool full) {
    if (readback_ && (readback_full_ || !full)) return;
    auto layout = footprint_;
    UINT64 bytes = transfer_bytes_;
    if (!full) {
        // The diagnostic only copies the center. Reserve half the capacity
        // in each dimension, rounded up to fit all source sizes in this chain.
        auto region = targets_[0]->GetDesc();
        region.Width = (capacity_width_ + 1) / 2;
        region.Height = (capacity_height_ + 1) / 2;
        device_->GetCopyableFootprints(&region, 0, 1, 0, &layout, nullptr, nullptr, &bytes);
    }
    if (!bytes || bytes == UINT64_MAX) throw std::runtime_error("invalid D3D12 readback footprint");
    // Called after the preceding surface fence. Once full readback is
    // allocated, both capture and sampling share it instead of retaining two.
    readback_ = make_transfer_buffer(bytes, false);
    readback_layout_ = layout;
    readback_bytes_ = bytes;
    readback_full_ = full;
    if (std::getenv("IPA_TRACE_OVERLAY"))
        std::fprintf(stderr, "[d3d12-readback] kind=%s bytes=%llu pitch=%u extent=%ux%u\n",
            full ? "full" : "roi", static_cast<unsigned long long>(bytes), layout.Footprint.RowPitch,
            layout.Footprint.Width, layout.Footprint.Height);
}

void D3D12Surface::set_output_size(UINT width, UINT height) {
    if (width == width_ && height == height_) return;
    if (recording_ || !width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("invalid composition size change");
    const bool grows = width > capacity_width_ || height > capacity_height_;
    // The draw fence is signaled before DXGI Present. Retire queued flips
    // as well before releasing the old swap-chain buffers on growth.
    if (grows) signal("Signal surface resize");
    wait_for_gpu();
    // Preserve last_drawable_ even if the app has paused its rendering.
    // IDXGISwapChain2::SetSourceSize presents the top-left subrectangle.
    // Keep enough capacity for nearby cross-axis layout changes without
    // retaining a large square allocation on portrait/landscape rotation.
    if (grows) {
        const auto stride=capture_stride_or_zero(footprint_.Footprint.Format);
        const auto choice=surface_capacity::for_growth({capacity_width_,capacity_height_},
                                                       {width,height},stride,targets_.size());
        last_presented_ = {}; // ResizeBuffers discards the previously presented targets.
        for (auto& target : targets_) target.Reset();
        upload_.Reset();
        readback_.Reset();
        readback_bytes_ = 0;
        readback_full_ = false;
        auto result = swap_->ResizeBuffers(0, choice.allocation.width,
                                            choice.allocation.height, DXGI_FORMAT_UNKNOWN, 0);
        if (choice.retained && result == E_OUTOFMEMORY)
            result = swap_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
        checked(result, "Grow composition buffers");
        acquire_targets();
        if (std::getenv("IPA_TRACE_OVERLAY"))
            std::fprintf(stderr, "[d3d12-resize] requested=%ux%u capacity=%ux%u\n",
                         width, height, capacity_width_, capacity_height_);
        backdrop_source_.Reset();
        backdrop_small_ = {};
    }
    checked(swap_->SetSourceSize(width, height), "Set composition source size");
    width_ = width;
    height_ = height;
    previous_samples_.clear();
    previous_wide_samples_.clear();
}

D3D12Surface::~D3D12Surface() {
    // Normal detach already drained the queue. Standalone surfaces and
    // final process destruction have no guest call to cancel their wait.
    if (retired_) return;
    try { retire(); }
    catch (const std::exception& e) { std::fprintf(stderr, "[D3D12] retirement: %s\n", e.what()); }
}

void D3D12Surface::retire() {
    if (retired_) return;
    // Present follows the draw fence. On cancellation leave the complete
    // swap chain and both allocators attached to the original owner.
    signal("Signal surface retirement");
    wait_for_gpu();
    retired_ = true;
}

void D3D12Surface::signal(const char* operation, ID3D12CommandList* list) {
    signal_error_ = gpu::signal(fence_.Get(), frame_ + 1, {operation, queue_.Get(), list});
    checked(signal_error_, operation);
    ++frame_;
    operation_ = operation;
    submitted_ = list;
}

void D3D12Surface::wait_for_gpu(UINT64 frame) {
    checked(signal_error_, "Previous surface signal");
    const bool copy = frame && frame == base_copied_;
    gpu::wait(fence_.Get(), frame, {copy ? "drawable copy" : operation_, queue_.Get(),
              copy ? base_list_.Get() : submitted_}, &event_, awaited_.Get(), awaited_value_);
}
void D3D12Surface::transition(D3D12_RESOURCE_STATES next) {
    if (state_ == next) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {targets_[index_].Get(), 0, state_, next};
    list_->ResourceBarrier(1, &barrier);
    state_ = next;
}
void D3D12Surface::begin(D3D12_RESOURCE_STATES next) {
    wait_for_gpu();
    record(next);
}
void D3D12Surface::record(D3D12_RESOURCE_STATES next) {
    if (recording_) throw std::logic_error("surface frame already recording");
    index_ = swap_->GetCurrentBackBufferIndex();
    checked(allocator_->Reset(), "Reset command allocator");
    checked(list_->Reset(allocator_.Get(), nullptr), "Reset command list");
    recording_ = true;
    transition(next);
}
void D3D12Surface::clear(const std::array<float, 4>& rgba) {
    begin(D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto handle = views_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += index_ * descriptor_stride_;
    list_->ClearRenderTargetView(handle, rgba.data(), 0, nullptr);
}
void D3D12Surface::upload_rgba(std::span<const uint8_t> pixels, size_t row_bytes) {
    const auto format = footprint_.Footprint.Format;
    if (!capture_is_rgba8(format) && !capture_is_bgra8(format))
        throw std::invalid_argument("software RGBA8 upload requires an 8-bit surface");
    const size_t active = size_t(width_) * 4;
    if (row_bytes < active || pixels.size() < active || (height_ - 1) > (pixels.size() - active) / row_bytes)
        throw std::invalid_argument("short RGBA frame");
    if (!upload_) upload_ = make_transfer_buffer(transfer_bytes_, true);
    begin(D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RANGE no_reads{};
    void* mapped;
    checked(upload_->Map(0, &no_reads, &mapped), "Map upload");
    for (UINT y = 0; y < height_; ++y)
        std::memcpy(static_cast<uint8_t*>(mapped) + size_t(y) * footprint_.Footprint.RowPitch, pixels.data() + y * row_bytes, active);
    upload_->Unmap(0, nullptr);
    auto src = buffer(upload_.Get(), footprint_), dst = texture(targets_[index_].Get());
    // A smaller source size can reuse a larger swap-chain allocation.
    const D3D12_BOX shown{0, 0, 0, width_, height_, 1};
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &shown);
}
void D3D12Surface::wait_for_submission(ID3D12Fence* fence, UINT64 value) {
    if (gpu::completed(fence) >= value) return;
    checked(gpu::depend(queue_.Get(), fence, value, "drawable input"), "Wait for submitted Metal work");
    awaited_ = fence;
    awaited_value_ = value;
}
void D3D12Surface::copy_texture(ID3D12Resource* source, uint32_t wide_format, bool linear, bool p3) {
    // The preceding waits order the copy after the transitions back to COMMON.
    auto desc = source->GetDesc();
    wait_for_gpu();
    checked(base_allocator_->Reset(), "Reset command allocator");
    checked(base_list_->Reset(base_allocator_.Get(), nullptr), "Reset command list");
    D3D12_RESOURCE_BARRIER barrier{};
    // Display P3 'l10r' and XR can share an FP16 swap chain but their
    // saved (pre-conversion) textures and SRVs have different types.
    const auto saved = wide_format == metal_bgr10a2 ? DXGI_FORMAT_R10G10B10A2_UNORM : footprint_.Footprint.Format;
    if ((wide_format_ == metal_bgr10a2) != (wide_format == metal_bgr10a2)) {
        base_view_.Reset();
        last_drawable_.Reset();
    }
    if (!last_drawable_) {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        properties.CreationNodeMask = properties.VisibleNodeMask = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        // Save the display bytes in a sampleable, typed texture even when
        // Metal uses a typeless resource or an sRGB render-target view.
        desc.Format = saved;
        checked(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&last_drawable_)), "Create compositing base");
    }
    D3D12_RESOURCE_BARRIER save{};
    save.Transition = {last_drawable_.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    base_list_->ResourceBarrier(1, &save);
    barrier.Transition = {source, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    base_list_->ResourceBarrier(1, &barrier);
    base_list_->CopyResource(last_drawable_.Get(), source);
    std::swap(save.Transition.StateBefore, save.Transition.StateAfter);
    base_list_->ResourceBarrier(1, &save);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    base_list_->ResourceBarrier(1, &barrier);
    checked(base_list_->Close(), "Close drawable copy");
    ID3D12CommandList* lists[] = {base_list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    signal("Signal drawable copy", base_list_.Get());
    base_copied_ = frame_;
    // Only transitions between ordinary FP16 and wide layers change
    // the interpretation of bitmap planes on an existing swap chain.
    if (wide_format || wide_format_) {
        if (bool(wide_format) != bool(wide_format_)) {
            overlay_pipeline_.Reset();
            masked_pipeline_.Reset();
        }
        wide_format_ = wide_format;
        linear_ = linear;
        p3_ = p3;
    }
    record(D3D12_RESOURCE_STATE_COPY_DEST);
    draw_base();
}
void D3D12Surface::restore_drawable() {
    if (!last_drawable_) throw std::logic_error("UIKit composition without a presented Metal drawable");
    begin(D3D12_RESOURCE_STATE_COPY_DEST);
    draw_base();
}
void D3D12Surface::draw_base() {
    const auto desc = last_drawable_->GetDesc();
    if (wide_format_ || desc.Width != width_ || desc.Height != height_) {
        scale_base();
    } else if (width_ == capacity_width_ && height_ == capacity_height_) {
        list_->CopyResource(targets_[index_].Get(), last_drawable_.Get());
    } else {
        auto dst = texture(targets_[index_].Get()), src = texture(last_drawable_.Get());
        list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
}
void D3D12Surface::submit(const std::vector<uint8_t>* pixels, const double* changed) {
    if (!recording_) throw std::logic_error("surface present without a frame");
    const auto center = frame_scene::center(width_, height_);
    sampling_ = changed && center.valid() && capture_stride_or_zero(footprint_.Footprint.Format);
    if (pixels || sampling_) {
        ensure_readback(pixels != nullptr);
        transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto src = texture(targets_[index_].Get()), dst = buffer(readback_.Get(), readback_layout_);
        const D3D12_BOX scene{center.left, center.top, 0, center.right, center.bottom, 1};
        const D3D12_BOX shown{0, 0, 0, width_, height_, 1};
        list_->CopyTextureRegion(&dst, 0, 0, 0, &src, pixels ? &shown : &scene);
    }
    transition(D3D12_RESOURCE_STATE_PRESENT);
    checked(list_->Close(), "Close frame");
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    signal("Signal frame fence", list_.Get());
    recording_ = false;
}
namespace {
// Pictures that follow each other have to show at even times, and a timer of Windows is up to 0.6 ms late: the
// thread wakes before the time and counts the rest. A time far ahead is a mistake of the caller.
std::chrono::steady_clock::duration wait_until(std::chrono::steady_clock::time_point due) {
    using namespace std::chrono;
    const auto from = steady_clock::now();
    if (due <= from || due - from > milliseconds(100)) return {};
    if (const auto early = due - from - microseconds(700); early > microseconds(0)) {
        thread_local const Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLENullTraits> timer(
            CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
        LARGE_INTEGER relative;
        relative.QuadPart = -std::max<long long>(1, duration_cast<nanoseconds>(early).count() / 100);
        if (timer.IsValid() && SetWaitableTimer(timer.Get(), &relative, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer.Get(), INFINITE);
    }
    while (steady_clock::now() < due) YieldProcessor();
    return steady_clock::now() - from;
}
}

void D3D12Surface::finish(std::vector<uint8_t>* pixels, double* changed) {
    using Clock = std::chrono::steady_clock;
    static const bool trace = std::getenv("IPA_TRACE_OVERLAY") != nullptr;
    const auto begin = trace ? Clock::now() : Clock::time_point{};
    const bool sample = sampling_;
    if (changed) *changed = -1;
    // The caller reuses the drawable after this. Pixels are read from a finished frame.
    wait_for_gpu(pixels || sample ? frame_ : base_copied_);
    held_ = wait_until(std::exchange(due_, {}));
    const auto ready = trace ? Clock::now() : Clock::time_point{};
    // DXGI may throttle the CPU behind earlier flips. Never strand a
    // closing task inside a blocking Present when its swap chain is full.
    ULONGLONG retry_report = 0;
    for (;;) {
        const auto hr = swap_->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
        if (hr != DXGI_ERROR_WAS_STILL_DRAWING) { checked(hr, "Present"); break; }
        checked(device_->GetDeviceRemovedReason(), "Present");
        if (GpuCall::cancelled()) throw GpuCancelled();
        const auto now = GetTickCount64();
        if (!retry_report) retry_report = now + 2000;
        if (now >= retry_report) {
            std::fprintf(stderr, "[gpu-wait] queue=%p op=Present frame=%llu done=%llu DXGI still drawing\n",
                         (void*)queue_.Get(), frame_, gpu::completed(fence_.Get()));
            retry_report = now + 5000;
        }
        Sleep(1);
    }
    // Same QPC time domain as the guest's CNTVCT (Cpu::GetCNTPCT). Timestamp
    // DXGI acceptance before CPU readback or writing the capture to disk.
    LARGE_INTEGER ticks{}, frequency{};
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    presented_time_ = double(ticks.QuadPart) / double(frequency.QuadPart);
    last_presented_ = {width_, height_, index_};
    const auto presented = trace ? Clock::now() : Clock::time_point{};
    const auto log = [&] {
        const auto us = [](auto d) { return (long long)std::chrono::duration_cast<std::chrono::microseconds>(d).count(); };
        std::fprintf(stderr, "[dxgi-finish] present_us=%lld wait_us=%lld dxgi_us=%lld read_us=%lld pixels=%d sample=%d\n",
            (long long)(presented_time_ * 1e6), us(ready - begin), us(presented - ready), us(Clock::now() - presented),
            int(pixels != nullptr), int(sample));
    };
    if (trace && !pixels && !sample) log();
    if (!pixels && !sample) return;
    const auto format = footprint_.Footprint.Format;
    const size_t stride = capture_pixel_stride(format);
    const size_t pitch = readback_layout_.Footprint.RowPitch;
    std::optional<PackedCaptureRows> packed_rows;
    if (pixels) {
        packed_rows = PackedCaptureRows::checked(width_, height_, stride, pitch, readback_bytes_,
                                                  readback_layout_.Offset);
        pixels->resize(packed_rows->packed_bytes());
    }
    std::optional<frame_scene::ReadLayout> scene_layout;
    if (sample) {
        scene_layout = frame_scene::layout(frame_scene::center(width_, height_), pixels != nullptr, pitch,
                                          stride, readback_bytes_, readback_layout_.Offset);
        if (!scene_layout) throw std::invalid_argument("invalid mapped scene sample layout");
        if (format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R10G10B10A2_UNORM)
            frame_scene::reserve_history(previous_wide_samples_, *scene_layout);
        else
            frame_scene::reserve_history(previous_samples_, *scene_layout);
    }
    D3D12_RANGE range{0, pixels ? static_cast<SIZE_T>(readback_bytes_) : scene_layout->read_end};
    void* mapped;
    checked(readback_->Map(0, &range, &mapped), "Map readback");
    const auto* data = static_cast<const uint8_t*>(mapped);
    if (pixels) packed_rows->copy_to(pixels->data(), data);
    if (sample) {
        // Ignore alpha (the swap chain ignores it) and preserve full native RGB precision.
        std::optional<double> difference;
        if (format == DXGI_FORMAT_R16G16B16A16_FLOAT)
            difference = frame_scene::collect(*scene_layout, data, previous_wide_samples_, frame_scene::rgb_half);
        else if (format == DXGI_FORMAT_R10G10B10A2_UNORM)
            difference = frame_scene::collect(*scene_layout, data, previous_wide_samples_, frame_scene::rgb10);
        else
            difference = frame_scene::collect(*scene_layout, data, previous_samples_, frame_scene::rgb8);
        if (difference && changed) *changed = *difference;
    }
    D3D12_RANGE no_writes{};
    readback_->Unmap(0, &no_writes);
    if (trace) log();
}
D3D12_RESOURCE_DESC D3D12Surface::read_presented(std::vector<uint8_t>& pixels) {
    pixels.clear();
    D3D12_RESOURCE_DESC desc{};
    if (recording_ || !last_presented_.width) {
        std::fprintf(stderr, "[capture] surface %s\n",
                     recording_ ? "is recording a frame" : "has no retained presentation");
        return desc;
    }
    const auto [width, height, index] = last_presented_;
    wait_for_gpu();
    ensure_readback(true);
    ID3D12Resource* shown = targets_[index].Get();
    checked(allocator_->Reset(), "Reset command allocator");
    checked(list_->Reset(allocator_.Get(), nullptr), "Reset command list");
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {shown, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
    list_->ResourceBarrier(1, &barrier);
    auto src = texture(shown), dst = buffer(readback_.Get(), readback_layout_);
    const D3D12_BOX region{0, 0, 0, width, height, 1};
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, &region);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list_->ResourceBarrier(1, &barrier);
    checked(list_->Close(), "Close presented-frame readback");
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    signal("Signal presented-frame readback", list_.Get());
    wait_for_gpu();
    const auto packed_rows = PackedCaptureRows::checked(width, height,
        capture_pixel_stride(footprint_.Footprint.Format), readback_layout_.Footprint.RowPitch,
        readback_bytes_, readback_layout_.Offset);
    pixels.resize(packed_rows.packed_bytes());
    D3D12_RANGE range{0, static_cast<SIZE_T>(readback_bytes_)};
    void* mapped;
    checked(readback_->Map(0, &range, &mapped), "Map readback");
    packed_rows.copy_to(pixels.data(), static_cast<const uint8_t*>(mapped));
    D3D12_RANGE no_writes{};
    readback_->Unmap(0, &no_writes);
    desc.Width = width;
    desc.Height = height;
    desc.Format = footprint_.Footprint.Format;
    return desc;
}
} // namespace ipa
