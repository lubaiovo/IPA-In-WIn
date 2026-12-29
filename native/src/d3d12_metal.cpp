#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "d3d12_metal.h"
#include "d3d12_overlay_contract.h"
#include "present_output_extent.h"
#include "metal_xr.h"
#include "render_window.h"
#include "astc.h"
#include "etc.h"
#include "guest_memory.h"
#include "host_wait.h"
#include "gpu_fence.h"
#include <emmintrin.h>
#include "pvrtc_decode.h"
#include "video_color.h"
#include "compressed_block_geometry.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <set>
#include <cmath>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <d3d12shader.h>
#include <pix.h>
#include <wrl/wrappers/corewrappers.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace ipa {
namespace {
using Microsoft::WRL::ComPtr;

// The process waits for host threads before resetting the device. While
// unlocked, only touch immutable device interfaces, local state and
// independently synchronized guest memory.
struct OutsideMetal {
    MetalGraphics::MetalLock* lock;
    explicit OutsideMetal(MetalGraphics::MetalLock* held) : lock(held) { if (lock) lock->unlock(); }
    ~OutsideMetal() { if (lock) lock->lock(); }
    OutsideMetal(const OutsideMetal&) = delete;
    OutsideMetal& operator=(const OutsideMetal&) = delete;
};

// Metal Shading Language 8.7.1.2, table 8.7: clamp, then round to
// nearest even. Give the RTV an exact code's normalized value so host
// rounding at a half step cannot change the contents of the attachment.
template<unsigned top>
float unorm_clear_channel(float value) {
    if (!(value > 0)) return 0; // includes NaN
    if (value >= 1) return 1;
    const double scaled = double(value) * top;
    const unsigned low = unsigned(scaled);
    const double fraction = scaled - low;
    const bool up = fraction > 0.5 || (fraction == 0.5 && (low & 1));
    return float(low + up) / float(top);
}

void clear_color_target(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE view,
                        DXGI_FORMAT format, uint32_t metal_format, const float* color) {
    // The view determines the encoding, including for texture aliases.
    // sRGB conversion and integer clears stay with D3D12.
    std::array<float, 4> normalized;
    switch (format) {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        if (metal_xr(metal_format)) {
            normalized = xr_clear(metal_format, color);
            color = normalized.data();
        }
        break;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        if (metal_format != metal_bgr10a2) break;
        for (unsigned i = 0; i < 4; ++i) normalized[i] = i == 3 ? unorm_clear_channel<3>(color[i]) : unorm_clear_channel<1023>(color[i]);
        color = normalized.data();
        break;
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        std::transform(color, color + 4, normalized.begin(), unorm_clear_channel<255>);
        color = normalized.data();
        break;
    default: break;
    }
    list->ClearRenderTargetView(view, color, 0, nullptr);
}

void check(HRESULT hr, const char* operation) {
    if (gpu::removed(hr)) gpu::lost(hr, operation);
    if (FAILED(hr)) {
        char code[12];
        std::snprintf(code, sizeof(code), "%#lx", static_cast<unsigned long>(hr));
        throw std::runtime_error(std::string(operation) + " failed " + code);
    }
}
ComPtr<ID3D12CommandQueue> create_queue(ID3D12Device* device) { return D3D12Surface::create_queue(device); }
D3D12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = type;
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    return props;
}
} // namespace

struct MetalGraphics::Submission {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::Wrappers::Event event;
    UINT64 value = 0;
    std::vector<ID3D12Resource*> touched; // by this list, for wait_for_users
    explicit Submission(ID3D12Device* device) {
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        event.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!event.IsValid()) check(HRESULT_FROM_WIN32(GetLastError()), "CreateEvent");
    }
    void restart() { // after wait()
        check(allocator->Reset(), "Reset command allocator");
        check(list->Reset(allocator.Get(), nullptr), "Reset command list");
    }
    void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
                    UINT subresource = 0) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {resource, subresource, before, after};
        list->ResourceBarrier(1, &barrier);
        if (touched.empty() || touched.back() != resource) touched.push_back(resource);
    }
    gpu::Command command{"Metal submission", nullptr};
    ComPtr<ID3D12Resource> staging; // for a synchronous copy cancelled at exit
    void schedule(ID3D12CommandQueue* queue) {
        check(list->Close(), "CloseCommandList");
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        command.queue = queue;
        command.list = list.Get();
        untracked = true;
        check(gpu::signal(fence.Get(), value + 1, command), "Signal");
        ++value;
        untracked = false;
    }
    bool untracked = false; // ExecuteCommandLists succeeded but Signal failed
    UINT64 target() const {
        if (untracked) throw std::runtime_error("Metal submission has no completion signal");
        return value;
    }
    void wait() { gpu::wait(fence.Get(), target(), command, &event); }
    void drain() noexcept {
        try {
            if (untracked) {
                check(gpu::signal(fence.Get(), value + 1, command), "Signal shutdown");
                ++value;
                untracked = false;
            }
            wait();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[Metal] shutdown fence: %s\n", e.what());
        }
    }
    static UINT64 completed_value(ID3D12Fence* fence) { return gpu::completed(fence); }
};

void MetalGraphics::submit_list(Submission& list, ID3D12CommandQueue* queue, bool wait) {
    if (submission_failed_) throw std::runtime_error("previous Metal submission failed");
    wait_for_users(list.touched, when_resident(queue));
    if (wait) {
        if (synchronous_) throw std::logic_error("previous synchronous Metal submission failed");
        synchronous_ = std::make_unique<Submission>(std::move(list));
    }
    auto& commands = wait ? *synchronous_ : list;
    // Once a list executes, neither a failed Signal nor an allocation
    // failure in the texture use table may permit a subsequent submission
    // to miss that dependency. All access here is under metal_mutex.
    submission_failed_ = true;
    commands.schedule(queue);
    remember_use(commands.touched, queue, commands.fence.Get(), commands.value);
    commands.touched.clear();
    if (wait) {
        commands.wait();
        synchronous_.reset();
    }
    submission_failed_ = false;
}

static ComPtr<ID3D12Resource> transfer_buffer(ID3D12Device* device, UINT64 size, bool upload);

// Upload memory of one command list: the GPU reads small shared buffers here.
struct UploadArena {
    static constexpr UINT64 chunk_bytes = 2 * 1024 * 1024;
    struct Chunk { ComPtr<ID3D12Resource> resource; uint8_t* data; UINT64 size; };
    std::vector<Chunk> chunks;
    size_t current = 0;
    UINT64 used = 0;
    UINT64 total() const { UINT64 bytes = used; for (size_t i = 0; i < current; ++i) bytes += chunks[i].size; return bytes; }
    struct Slice { ID3D12Resource* resource; UINT64 offset; uint8_t* data; };
    Slice allocate(ID3D12Device* device, UINT64 size, UINT64 alignment) {
        for (;; ++current, used = 0) {
            if (current == chunks.size()) {
                const UINT64 bytes = std::max(chunk_bytes, (size + alignment + 0xffff) & ~UINT64(0xffff));
                Chunk chunk{transfer_buffer(device, bytes, true), nullptr, bytes};
                D3D12_RANGE none{};
                check(chunk.resource->Map(0, &none, reinterpret_cast<void**>(&chunk.data)), "Map upload memory");
                chunks.push_back(std::move(chunk));
            }
            auto& chunk = chunks[current];
            const UINT64 offset = (used + alignment - 1) / alignment * alignment;
            if (offset <= chunk.size && size <= chunk.size - offset) {
                used = offset + size;
                return {chunk.resource.Get(), offset, chunk.data + offset};
            }
        }
    }
    UINT64 held() const { UINT64 bytes = 0; for (const auto& c : chunks) bytes += c.size; return bytes; }
    // A burst of pictures must not hold its upload memory for good, and a
    // steady load must not create it anew for each list: what stays follows
    // the use of the recent lists.
    void restart() {
        recent = std::max(total(), recent - recent / 16);
        std::erase_if(chunks, [](const Chunk& c) { return c.size > 16 * chunk_bytes; }); // one-off uploads
        keep(recent);
        current = 0;
        used = 0;
    }
    void keep(UINT64 bytes) { // the leading chunks up to this size, at least one
        size_t count = 0;
        for (UINT64 sum = 0; count < chunks.size() && (!count || sum < bytes); ++count) sum += chunks[count].size;
        chunks.resize(count);
    }
    UINT64 recent = 0;
};

struct MetalGraphics::PendingCommands {
    Submission commands;
    struct Download {
        Ptr<ID3D12Resource> staging;
        UINT64 address, length, offset = 0;
        std::shared_ptr<DevicePages> pages = {}; // of a buffer over client memory
        UINT64 rows = 1;
        UINT staging_row = 0, format = 0;
        UINT64 row = 0; // of `length` bytes each
        void finish(GuestMemory& mem) const { // after the fence
            const UINT pitch = staging_row;
            const auto staged = metal_compact(format) ? length * 4 / compact_bytes(format) :
                                (format == metal_bgr10_xr || format == metal_bgr10_xr_srgb) ? 2 * length : length;
            void* data;
            D3D12_RANGE range{size_t(offset), size_t(offset + (rows - 1) * pitch + staged)}, none{};
            check(staging->Map(0, &range, &data), "Map MTLBuffer readback");
            const auto* bytes = static_cast<const uint8_t*>(data) + offset;
            bool ok = true;
            if (!format) {
                for (UINT64 y = 0; ok && y < rows; ++y)
                    ok = mem.device_write(pages.get(), address + y * row, bytes + y * pitch, size_t(length));
            } else {
                const auto width = length / (metal_xr_64(format) ? 8 : 4);
                std::vector<uint8_t> packed(static_cast<size_t>(length));
                for (UINT64 y = 0; ok && y < rows; ++y) {
                    if (metal_compact(format)) compact_pack(format, bytes + y * pitch, packed.data(), length / compact_bytes(format));
                    else wide_pack(format, bytes + y * pitch, packed.data(), width, nullptr);
                    ok = mem.device_write(pages.get(), address + y * row, packed.data(), size_t(length));
                }
            }
            staging->Unmap(0, &none);
            if (!ok) throw std::invalid_argument("MTLBuffer inaccessible download destination");
        }
    };
    std::vector<std::pair<std::shared_ptr<SharedAnonymousObject>, std::shared_ptr<SurfaceReadback>>> surface_writes;
    static constexpr UINT queries_per_heap = 256;
    std::vector<ComPtr<ID3D12QueryHeap>> queries; // kept for the next command list
    struct Visible { UINT index; uint64_t buffer, offset; bool counting; };
    std::vector<Visible> visible;
    size_t visible_done = 0; // of these, in order, the results are written
    bool counting = false;   // the last one goes on
    ComPtr<ID3D12Resource> visible_values;
    std::vector<Download> downloads;
    UploadArena uploads;
    struct Uploaded { uint64_t handle; unsigned stride; ID3D12Resource* resource; UINT64 offset; };
    std::vector<Uploaded> uploaded;
    std::vector<uint64_t> written; // shared buffers this list writes: used through their own resource
    std::vector<Ptr<ID3D12Resource>> temporaries;
    DescriptorTables tables;
    GuestMemory* memory = nullptr;
    ID3D12CommandQueue* queue = nullptr; // set for a guest command buffer
    bool completing = false; // protects the unlocked part of complete()
    double started = 0; // of an earlier part of the same command buffer
    ComPtr<ID3D12QueryHeap> stamps; // first and last moment on the GPU
    ComPtr<ID3D12Resource> stamp_values;
    uint64_t recycled = 0; // when this list last came back, counted in lists
    explicit PendingCommands(ID3D12Device* device) : commands(device) {}
    void begin_visibility(ID3D12Device* device, uint64_t buffer, uint64_t offset, bool counting) {
        const UINT index = UINT(visible.size());
        if (index / queries_per_heap == queries.size()) {
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, queries_per_heap, 0};
            ComPtr<ID3D12QueryHeap> heap;
            check(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap)), "Create visibility queries");
            queries.push_back(std::move(heap));
        }
        visible.push_back({index, buffer, offset, counting});
        this->counting = true;
        commands.list->BeginQuery(queries[index / queries_per_heap].Get(), counting ? D3D12_QUERY_TYPE_OCCLUSION : D3D12_QUERY_TYPE_BINARY_OCCLUSION, index % queries_per_heap);
    }
    void end_visibility() {
        counting = false;
        const auto& v = visible.back();
        commands.list->EndQuery(queries[v.index / queries_per_heap].Get(), v.counting ? D3D12_QUERY_TYPE_OCCLUSION : D3D12_QUERY_TYPE_BINARY_OCCLUSION, v.index % queries_per_heap);
    }
    void stamp(unsigned which, ID3D12Device* device) {
        if (!stamps) {
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
            check(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&stamps)), "CreateQueryHeap");
            stamp_values = transfer_buffer(device, 2 * sizeof(UINT64), false);
        }
        commands.list->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, which);
        if (which) commands.list->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamp_values.Get(), 0);
    }
    GpuTimes times() { // after the fence
        UINT64 frequency, gpu, cpu, *data;
        LARGE_INTEGER cpu_frequency;
        check(queue->GetTimestampFrequency(&frequency), "GetTimestampFrequency");
        check(queue->GetClockCalibration(&gpu, &cpu), "GetClockCalibration");
        QueryPerformanceFrequency(&cpu_frequency); // the counter behind Cpu::GetCNTPCT
        const D3D12_RANGE range{0, 2 * sizeof(UINT64)}, none{};
        check(stamp_values->Map(0, &range, reinterpret_cast<void**>(&data)), "Map timestamps");
        const auto seconds = [&](UINT64 at) {
            return double(cpu) / double(cpu_frequency.QuadPart) - double(INT64(gpu - at)) / double(frequency);
        };
        const GpuTimes result{started ? started : seconds(data[0]), seconds(data[1])};
        stamp_values->Unmap(0, &none);
        return result;
    }
    void restart() {
        downloads.clear();
        surface_writes.clear();
        uploads.restart();
        uploaded.clear();
        written.clear();
        visible.clear();
        visible_done = 0;
        counting = false;
        visible_values.Reset();
        queue = nullptr;
        started = 0;
        temporaries.clear();
        tables.restart();
        commands.restart();
    }
};

struct MetalGraphics::SnapshotCommands : Submission {
    using Submission::Submission;
    std::vector<std::shared_ptr<Placement>> placements;
    std::vector<TextureStorage> sources;
    std::vector<Ptr<ID3D12Resource>> targets;
    bool busy = false;
};

// Pagefile-backed memory that the guest and the GPU address at the same time,
// a heap opened from the host's own view of it (OpenExistingHeapFromAddress).
// OpenExistingHeapFromFileMapping would do without the view, but Windows 10
// (19045) never frees a section it was called with, not even when the process
// is gone: its commit charge stays until the computer restarts, with every
// adapter and in every order of release.
struct MetalGraphics::Section {
    HANDLE handle = nullptr;
    GuestMemory* memory = nullptr;
    uint64_t address = 0, size = 0;
    void* view = nullptr;
    ComPtr<ID3D12Heap> heap;
    ~Section() {
        heap.Reset();
        if (view) UnmapViewOfFile(view);
        if (address) memory->unmap_section(address, size);
        if (handle) CloseHandle(handle);
    }
};

bool MetalGraphics::unfinished() const {
    if (submission_failed_ || synchronous_ || linear_ || (snapshot_commands_ && snapshot_commands_->busy)) return true;
    if (resident_fence_ && resident_fence_->GetCompletedValue() < resident_value_) return true;
    if (overlay_ready_fence_ && overlay_ready_fence_->GetCompletedValue() < overlay_ready_value_) return true;
    // A swap chain would need a further signal after Present to retire it.
    for (const auto& [id, layer] : layers_) if (layer.surface) return true;
    for (const auto& [ticket, pending] : pending_)
        if (pending->commands.untracked || pending->commands.fence->GetCompletedValue() < pending->commands.target()) return true;
    return false;
}

MetalGraphics::~MetalGraphics() {
    finish_pipeline_library();
    // Guest threads may exit between scheduling and completion. Retain
    // allocators and staging heaps until the queue has consumed their lists.
    if (synchronous_) synchronous_->drain();
    if (linear_) linear_->commands.drain();
    if (snapshot_commands_ && snapshot_commands_->busy) snapshot_commands_->drain();
    for (auto& [ticket, pending] : pending_) pending->commands.drain();
}

MetalGraphics::MetalGraphics(uint32_t guest_pid) : guest_pid_(guest_pid) {
    device_ = D3D12Surface::create_device();
    D3D12_FEATURE_DATA_D3D12_OPTIONS12 casting{};
    if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &casting, sizeof(casting))) &&
        // CreateCommittedResource3 takes an InitialLayout: OPTIONS12 says to
        // check EnhancedBarriersSupported before any call that takes one.
        casting.RelaxedFormatCastingSupported && casting.EnhancedBarriersSupported) device_.As(&casting_device_);
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    ordered_attachments_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
        options.ROVsSupported && options.TypedUAVLoadAdditionalFormats;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT half{DXGI_FORMAT_R16G16B16A16_FLOAT};
    constexpr auto typed = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    xr_typed_ = !std::getenv("IPA_METAL_DISABLE_XR_UAV") &&
        SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &half, sizeof half)) &&
        (half.Support2 & typed) == typed && (half.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) &&
        (half.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE);
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
    const bool options1 = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof(waves)));
    int64_shader_ops_ = options1 && waves.Int64ShaderOps;
    if (options1 && waves.WaveOps) {
        if (waves.WaveLaneCountMin == waves.WaveLaneCountMax) {
            compute_width_ = waves.WaveLaneCountMin;
        } else {
            // SM 6.6 WaveSize constrains every dispatch variant to the width
            // reported by MTLComputePipelineState, including on variable-width GPUs.
            D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
            if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
                model.HighestShaderModel >= D3D_SHADER_MODEL_6_6) {
                // Prefer Apple's 32 lanes where selectable. OPTIONS9's
                // WaveMMATier concerns native matrix opcodes. Shuffles
                // require WaveOps and SM 6.6 WaveSize, not native MMA.
                required_wave_size_ = waves.WaveLaneCountMin <= 32 && waves.WaveLaneCountMax >= 32
                                        ? 32 : waves.WaveLaneCountMin;
                compute_width_ = required_wave_size_;
            }
        }
    }
    if (std::getenv("IPA_TRACE_AIR")) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS9 ops{};
        const HRESULT hr = device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &ops, sizeof(ops));
        std::fprintf(stderr, "[air] waves=%u..%u width=%u WaveSize=%u WaveMMATier=%d\n",
                     waves.WaveLaneCountMin, waves.WaveLaneCountMax, compute_width_, required_wave_size_,
                     SUCCEEDED(hr) ? int(ops.WaveMMATier) : -1);
    }
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT addresses{};
    check(device_->CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &addresses, sizeof(addresses)),
          "D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT");
    // Each buffer must fit in the adapter's per-resource VA and be usable
    // as one D3D12_VERTEX_BUFFER_VIEW (SizeInBytes is a UINT).
    max_buffer_length_ = addresses.MaxGPUVirtualAddressBitsPerResource >= 32
        ? UINT32_MAX : uint64_t(1) << addresses.MaxGPUVirtualAddressBitsPerResource;
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 filter_options{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS14 texture_options{};
    D3D12_FEATURE_DATA_SHADER_MODEL integer_model{D3D_SHADER_MODEL_6_7};
    advanced_texture_ops_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14, &texture_options, sizeof(texture_options))) &&
        texture_options.AdvancedTextureOpsSupported &&
        SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &integer_model, sizeof(integer_model))) &&
        integer_model.HighestShaderModel >= D3D_SHADER_MODEL_6_7;
    stencil_faces_ = texture_options.IndependentFrontAndBackStencilRefMaskSupported;
    anisotropic_point_mip_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19,
        &filter_options, sizeof(filter_options))) && filter_options.AnisoFilterWithPointMipSupported;
    D3D12_FEATURE_DATA_D3D12_OPTIONS13 viewport_options{};
    if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS13, &viewport_options, sizeof(viewport_options)))) {
        inverted_depth_ = viewport_options.InvertedViewportDepthFlipsZSupported;
        inverted_height_ = viewport_options.InvertedViewportHeightFlipsYSupported;
    }
    Ptr<IDXGIFactory4> factory;
    Ptr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    check(factory->EnumAdapterByLuid(device_->GetAdapterLuid(), IID_PPV_ARGS(&adapter)), "EnumAdapterByLuid");
    check(adapter->GetDesc1(&desc), "GetDesc1");
    // WARP runs 32 lanes in batches of 8. In a partial wave WaveReadLaneAt
    // then takes the lane modulo 8 (metal_air.m simd_lanes) and CIAreaAverage
    // returns nothing. Kernels that read other lanes get its own width there,
    // but for 8x8 matrices, which need 32. The others stay at 32: Apple's code
    // sizes threadgroups by the width, and WARP is slow with groups of 4
    // (LKTFlowGPU for a 1280x720 export: over 6 s instead of 4).
    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && required_wave_size_ > waves.WaveLaneCountMin)
        narrow_wave_size_ = waves.WaveLaneCountMin;
    // DXGI_ADAPTER_DESC1::SharedSystemMemory is the adapter's shared CPU/GPU
    // memory capacity, not current free memory or dedicated video memory.
    shared_memory_size_ = desc.SharedSystemMemory;
    dedicated_memory_size_ = desc.DedicatedVideoMemory;
    char utf8[512];
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, desc.Description, -1, utf8, sizeof(utf8), nullptr, nullptr))
        throw std::runtime_error("invalid DXGI adapter name");
    name_ = utf8;
    read_queue_ = create_queue(device_.Get());
    // D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT: a runtime that has it answers OPTIONS7.
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 heap_flags{};
    if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &heap_flags, sizeof(heap_flags))) &&
        SUCCEEDED(device_.As(&paging_device_)))
        check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&resident_fence_)), "Create residency fence");
    descriptor_step_[0] = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    descriptor_step_[1] = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
}

uint32_t MetalGraphics::shader_model() const {
    // D3D12_FEATURE_SHADER_MODEL: an older Windows runtime returns E_INVALIDARG
    // for an enum value it does not recognize. The translator uses SM6.2+
    // native 16-bit types; the offline catalog is compiled as high as SM6.8.
    for (unsigned model = D3D_SHADER_MODEL_6_8; model >= D3D_SHADER_MODEL_6_2; --model) {
        D3D12_FEATURE_DATA_SHADER_MODEL query{D3D_SHADER_MODEL(model)};
        auto hr = device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &query, sizeof(query));
        if (hr == E_INVALIDARG) continue;
        check(hr, "CheckFeatureSupport shader model");
        if (query.HighestShaderModel >= D3D_SHADER_MODEL_6_2) return query.HighestShaderModel;
        break;
    }
    throw std::runtime_error("MTLDevice runtime compilation requires D3D12 shader model 6.2");
}

// A D3D12 queue is a kernel scheduling context: about 20 ms to make and several
// more to destroy. Clients make Metal queues they never commit to: with 21D61
// CMCapture's shader preload (0x1a7dc9950) running, 16 of 62 were used. So the
// first use makes it.
uint64_t MetalGraphics::new_queue() {
    const auto id = next_handle_++;
    queues_.emplace(id, nullptr);
    return id;
}
void MetalGraphics::prepare_queue() { host_queues_.push_back(create_queue(device_.Get())); }
// A queue also takes about 20 MB, and the driver has a limit: NVIDIA's makes 64
// in one process, then fails with E_OUTOFMEMORY. A client may keep more Metal
// queues than that (one for each video player that it opened), so past the first
// few they share. Work is submitted in order within each Metal queue, and a D3D12
// queue only ever waits for work submitted before, so sharing cannot deadlock.
// They are kept for the next Metal queue: feeds make several of those a second,
// and NVIDIA's capture hook (nvspcap64) leaks two handles for each D3D12 queue.
ID3D12CommandQueue* MetalGraphics::used_queue(uint64_t id, MetalLock* lock) {
    constexpr size_t own_queues = 6;
    for (;;) {
        auto& queue = live(queues_, "queue", id);
        if (queue) return queue.Get();
        std::map<ID3D12CommandQueue*, size_t> clients;
        for (const auto& [other, used] : queues_) if (used) ++clients[used.Get()];
        auto least = std::min_element(host_queues_.begin(), host_queues_.end(),
            [&](const auto& a, const auto& b) { return clients[a.Get()] < clients[b.Get()]; });
        if (host_queues_.size() < own_queues && (least == host_queues_.end() || clients[least->Get()])) {
            // Build one driver context at a time. A nested caller may need it
            // without dropping metal_mutex, so publish before taking it back.
            // Recheck the handle and pool after every unlock: another first
            // submission can take the result, or release can free an old queue.
            if (lock && !opening_queue_.valid()) {
                std::packaged_task<Ptr<ID3D12CommandQueue>()> build([this] { return create_queue(device_.Get()); });
                opening_queue_ = build.get_future().share();
                OutsideMetal outside(lock);
                build();
                continue;
            }
            if (lock && opening_queue_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                auto result = opening_queue_;
                OutsideMetal outside(lock);
                HostWait waiting;
                result.wait();
                continue;
            }
            try {
                auto result = std::exchange(opening_queue_, {});
                return (queue = host_queues_.emplace_back(result.valid() ? result.get() : create_queue(device_.Get()))).Get();
            } catch (const std::runtime_error&) { if (host_queues_.empty()) throw; }
        }
        return (queue = *least).Get();
    }
}

uint64_t MetalGraphics::new_texture(IPAMetalTextureInfo info, MetalLock* lock) {
    // Original bridge ABI used only single level RGBA/BGRA render targets.
    return create_texture({2, info.pixel_format, info.width, info.height, 1, 1, 1, 1, 4}, 0, kAutomaticPlacement, lock);
}

DXGI_FORMAT MetalGraphics::texture_format(uint32_t format) {
    if (const auto storage = metal_rgbx_storage(format)) return texture_format(storage);
    // MTLPixelFormat.h (iPhoneOS SDK), matched by component layout and transfer function.
    switch (format) {
    case 1: return DXGI_FORMAT_A8_UNORM;
    case 10: return DXGI_FORMAT_R8_UNORM;
    case metal_gbgr422: case metal_bgrg422: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case metal_r8_srgb: case metal_rg8_srgb: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 12: return DXGI_FORMAT_R8_SNORM;
    case 13: return DXGI_FORMAT_R8_UINT;
    case 14: return DXGI_FORMAT_R8_SINT;
    case 20: return DXGI_FORMAT_R16_UNORM;
    case 22: return DXGI_FORMAT_R16_SNORM;
    case 23: return DXGI_FORMAT_R16_UINT;
    case 24: return DXGI_FORMAT_R16_SINT;
    case 25: return DXGI_FORMAT_R16_FLOAT;
    case 30: return DXGI_FORMAT_R8G8_UNORM;
    case 32: return DXGI_FORMAT_R8G8_SNORM;
    case 33: return DXGI_FORMAT_R8G8_UINT;
    case 34: return DXGI_FORMAT_R8G8_SINT;
    // MTLPixelFormat.h packed 16-bit formats. MoltenVK MVKPixelFormats.mm
    // also maps 40/41/42/43 to Vulkan R5G6B5/R5G5B5A1/R4G4B4A4/A1R5G5B5.
    // DXGI stores alpha in the high bits; re-pack 41 on CPU transfer. 42 is expanded (metal_compact.h).
    case 40: return DXGI_FORMAT_B5G6R5_UNORM;
    case 41: case 43: return DXGI_FORMAT_B5G5R5A1_UNORM;
    case metal_abgr4: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 53: return DXGI_FORMAT_R32_UINT;
    case 54: return DXGI_FORMAT_R32_SINT;
    case 55: return DXGI_FORMAT_R32_FLOAT;
    case 60: return DXGI_FORMAT_R16G16_UNORM;
    case 62: return DXGI_FORMAT_R16G16_SNORM;
    case 63: return DXGI_FORMAT_R16G16_UINT;
    case 64: return DXGI_FORMAT_R16G16_SINT;
    case 65: return DXGI_FORMAT_R16G16_FLOAT;
    case 70: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 71: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 72: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case 73: return DXGI_FORMAT_R8G8B8A8_UINT;
    case 74: return DXGI_FORMAT_R8G8B8A8_SINT;
    case 80: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case 81: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case 90: case metal_bgr10a2: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 91: return DXGI_FORMAT_R10G10B10A2_UINT;
    case 92: return DXGI_FORMAT_R11G11B10_FLOAT;
    case 93: return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    case 103: return DXGI_FORMAT_R32G32_UINT;
    case 104: return DXGI_FORMAT_R32G32_SINT;
    case 105: return DXGI_FORMAT_R32G32_FLOAT;
    case 110: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case 112: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case 113: return DXGI_FORMAT_R16G16B16A16_UINT;
    case 114: return DXGI_FORMAT_R16G16B16A16_SINT;
    case metal_xr_alpha_two_plane: case metal_xr_alpha_two_plane_srgb:
    case metal_bgra10_xr: case metal_bgra10_xr_srgb: case metal_bgr10_xr: case metal_bgr10_xr_srgb:
    case 115: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 123: return DXGI_FORMAT_R32G32B32A32_UINT;
    case 124: return DXGI_FORMAT_R32G32B32A32_SINT;
    case 125: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 170: return DXGI_FORMAT_R16_UNORM;
    case 172: return DXGI_FORMAT_R16_SNORM;
    case 174: return DXGI_FORMAT_R16G16_UNORM;
    case 176: return DXGI_FORMAT_R16G16_SNORM;
    case 178: case 180: case 182: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 179: case 181: case 183: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 130: return DXGI_FORMAT_BC1_UNORM;
    case 131: return DXGI_FORMAT_BC1_UNORM_SRGB;
    case 132: return DXGI_FORMAT_BC2_UNORM;
    case 133: return DXGI_FORMAT_BC2_UNORM_SRGB;
    case 134: return DXGI_FORMAT_BC3_UNORM;
    case 135: return DXGI_FORMAT_BC3_UNORM_SRGB;
    case 140: return DXGI_FORMAT_BC4_UNORM;
    case 141: return DXGI_FORMAT_BC4_SNORM;
    case 142: return DXGI_FORMAT_BC5_UNORM;
    case 143: return DXGI_FORMAT_BC5_SNORM;
    case 150: return DXGI_FORMAT_BC6H_SF16;
    case 151: return DXGI_FORMAT_BC6H_UF16;
    case 152: return DXGI_FORMAT_BC7_UNORM;
    case 153: return DXGI_FORMAT_BC7_UNORM_SRGB;
    // PVRTC1 RGB/RGBA, 2/4 bpp (MTLPixelFormat.h), expand on CPU upload.
    case 160: case 162: case 164: case 166: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 161: case 163: case 165: case 167: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 250: return DXGI_FORMAT_D16_UNORM;
    case 252: return DXGI_FORMAT_D32_FLOAT;
    // MTLPixelFormatStencil8 (253): DXGI has no stencil-only format; the
    // stencil plane of D32_FLOAT_S8X24 holds it and its depth plane is unused.
    // X32_Stencil8 (261) is a view of the stencil of Depth32Float_Stencil8.
    case 253: case 260: case 261: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    default:
        if (const auto astc = astc_format(format))
            return astc->hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : astc->srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        throw std::invalid_argument("unsupported Metal pixel format " + std::to_string(format));
    }
}

// Every MTLPixelFormat that 21D61 Metal.framework names: its table of
// {name, value} pairs at 0x1d5feb3e8..0x1d5fec458 (264 entries, from 1
// A8Unorm to 629 BGR10A2Unorm_PQ; 0 Invalid left out). A render pipeline
// whose colour format is named here but that texture_format does not
// implement (private planar YCbCr/RGB, XR, PQ and HLG formats) is valid Metal:
// it is made, and a draw with it stops (Pipeline::unexecutable), since the
// layout and arithmetic of writing such a format are not known here.
const char* MetalGraphics::format_name(uint32_t format) {
    static const std::pair<uint32_t, const char*> names[] = {
        {1, "A8Unorm"}, {10, "R8Unorm"}, {11, "R8Unorm_sRGB"}, {12, "R8Snorm"}, {13, "R8Uint"},
        {14, "R8Sint"}, {20, "R16Unorm"}, {22, "R16Snorm"}, {23, "R16Uint"}, {24, "R16Sint"}, {25, "R16Float"},
        {26, "R16Bfloat"}, {30, "RG8Unorm"}, {31, "RG8Unorm_sRGB"}, {32, "RG8Snorm"}, {33, "RG8Uint"},
        {34, "RG8Sint"}, {40, "B5G6R5Unorm"}, {41, "A1BGR5Unorm"}, {42, "ABGR4Unorm"}, {43, "BGR5A1Unorm"},
        {44, "BGRA4Unorm"}, {53, "R32Uint"}, {54, "R32Sint"}, {55, "R32Float"}, {60, "RG16Unorm"},
        {62, "RG16Snorm"}, {63, "RG16Uint"}, {64, "RG16Sint"}, {65, "RG16Float"}, {66, "RG16Bfloat"},
        {70, "RGBA8Unorm"}, {71, "RGBA8Unorm_sRGB"}, {72, "RGBA8Snorm"}, {73, "RGBA8Uint"}, {74, "RGBA8Sint"},
        {80, "BGRA8Unorm"}, {81, "BGRA8Unorm_sRGB"}, {84, "ARGB8Unorm"}, {85, "ARGB8Unorm_sRGB"},
        {90, "RGB10A2Unorm"}, {91, "RGB10A2Uint"}, {92, "RG11B10Float"}, {93, "RGB9E5Float"}, {94, "BGR10A2Unorm"},
        {103, "RG32Uint"}, {104, "RG32Sint"}, {105, "RG32Float"}, {110, "RGBA16Unorm"}, {112, "RGBA16Snorm"},
        {113, "RGBA16Uint"}, {114, "RGBA16Sint"}, {115, "RGBA16Float"}, {116, "RGBA16Bfloat"}, {123, "RGBA32Uint"},
        {124, "RGBA32Sint"}, {125, "RGBA32Float"}, {130, "BC1_RGBA"}, {131, "BC1_RGBA_sRGB"}, {132, "BC2_RGBA"},
        {133, "BC2_RGBA_sRGB"}, {134, "BC3_RGBA"}, {135, "BC3_RGBA_sRGB"}, {140, "BC4_RUnorm"},
        {141, "BC4_RSnorm"}, {142, "BC5_RGUnorm"}, {143, "BC5_RGSnorm"}, {150, "BC6H_RGBFloat"},
        {151, "BC6H_RGBUfloat"}, {152, "BC7_RGBAUnorm"}, {153, "BC7_RGBAUnorm_sRGB"}, {160, "PVRTC_RGB_2BPP"},
        {161, "PVRTC_RGB_2BPP_sRGB"}, {162, "PVRTC_RGB_4BPP"}, {163, "PVRTC_RGB_4BPP_sRGB"},
        {164, "PVRTC_RGBA_2BPP"}, {165, "PVRTC_RGBA_2BPP_sRGB"}, {166, "PVRTC_RGBA_4BPP"},
        {167, "PVRTC_RGBA_4BPP_sRGB"}, {170, "EAC_R11Unorm"}, {172, "EAC_R11Snorm"}, {174, "EAC_RG11Unorm"},
        {176, "EAC_RG11Snorm"}, {178, "EAC_RGBA8"}, {179, "EAC_RGBA8_sRGB"}, {180, "ETC2_RGB8"},
        {181, "ETC2_RGB8_sRGB"}, {182, "ETC2_RGB8A1"}, {183, "ETC2_RGB8A1_sRGB"}, {185, "ASTC_4x2_sRGB"},
        {186, "ASTC_4x4_sRGB"}, {187, "ASTC_5x4_sRGB"}, {188, "ASTC_5x5_sRGB"}, {189, "ASTC_6x5_sRGB"},
        {190, "ASTC_6x6_sRGB"}, {191, "ASTC_8x4_sRGB"}, {192, "ASTC_8x5_sRGB"}, {193, "ASTC_8x6_sRGB"},
        {194, "ASTC_8x8_sRGB"}, {195, "ASTC_10x5_sRGB"}, {196, "ASTC_10x6_sRGB"}, {197, "ASTC_10x8_sRGB"},
        {198, "ASTC_10x10_sRGB"}, {199, "ASTC_12x10_sRGB"}, {200, "ASTC_12x12_sRGB"}, {203, "ASTC_4x2_LDR"},
        {204, "ASTC_4x4_LDR"}, {205, "ASTC_5x4_LDR"}, {206, "ASTC_5x5_LDR"}, {207, "ASTC_6x5_LDR"},
        {208, "ASTC_6x6_LDR"}, {209, "ASTC_8x4_LDR"}, {210, "ASTC_8x5_LDR"}, {211, "ASTC_8x6_LDR"},
        {212, "ASTC_8x8_LDR"}, {213, "ASTC_10x5_LDR"}, {214, "ASTC_10x6_LDR"}, {215, "ASTC_10x8_LDR"},
        {216, "ASTC_10x10_LDR"}, {217, "ASTC_12x10_LDR"}, {218, "ASTC_12x12_LDR"}, {221, "ASTC_4x2_HDR"},
        {222, "ASTC_4x4_HDR"}, {223, "ASTC_5x4_HDR"}, {224, "ASTC_5x5_HDR"}, {225, "ASTC_6x5_HDR"},
        {226, "ASTC_6x6_HDR"}, {227, "ASTC_8x4_HDR"}, {228, "ASTC_8x5_HDR"}, {229, "ASTC_8x6_HDR"},
        {230, "ASTC_8x8_HDR"}, {231, "ASTC_10x5_HDR"}, {232, "ASTC_10x6_HDR"}, {233, "ASTC_10x8_HDR"},
        {234, "ASTC_10x10_HDR"}, {235, "ASTC_12x10_HDR"}, {236, "ASTC_12x12_HDR"}, {240, "GBGR422"},
        {241, "BGRG422"}, {250, "Depth16Unorm"}, {252, "Depth32Float"}, {253, "Stencil8"},
        {255, "Depth24Unorm_Stencil8"}, {260, "Depth32Float_Stencil8"}, {261, "X32_Stencil8"},
        {262, "X24_Stencil8"}, {300, "RGBX8Unorm"}, {301, "RGBX8Unorm_sRGB"}, {302, "RGBX8Snorm"},
        {303, "RGBX8Uint"}, {304, "RGBX8Sint"}, {313, "RGBX16Uint"}, {314, "RGBX16Sint"}, {315, "RGBX16Float"},
        {323, "RGBX32Uint"}, {324, "RGBX32Sint"}, {325, "RGBX32Float"}, {500, "YCBCR8_420_2P"},
        {501, "YCBCR8_422_1P"}, {502, "YCBCR8_422_2P"}, {503, "YCBCR8_444_2P"}, {504, "YCBCR10_444_1P"},
        {505, "YCBCR10_420_2P"}, {506, "YCBCR10_422_2P"}, {507, "YCBCR10_444_2P"}, {508, "YCBCR10_420_2P_PACKED"},
        {509, "YCBCR10_422_2P_PACKED"}, {510, "YCBCR10_444_2P_PACKED"}, {520, "YCBCR8_420_2P_sRGB"},
        {521, "YCBCR8_422_1P_sRGB"}, {522, "YCBCR8_422_2P_sRGB"}, {523, "YCBCR8_444_2P_sRGB"},
        {524, "YCBCR10_444_1P_sRGB"}, {525, "YCBCR10_420_2P_sRGB"}, {526, "YCBCR10_422_2P_sRGB"},
        {527, "YCBCR10_444_2P_sRGB"}, {528, "YCBCR10_420_2P_PACKED_sRGB"}, {529, "YCBCR10_422_2P_PACKED_sRGB"},
        {530, "YCBCR10_444_2P_PACKED_sRGB"}, {540, "RGB8_420_2P"}, {541, "RGB8_422_2P"}, {542, "RGB8_444_2P"},
        {543, "RGB10_420_2P"}, {544, "RGB10_422_2P"}, {545, "RGB10_444_2P"}, {546, "RGB10_420_2P_PACKED"},
        {547, "RGB10_422_2P_PACKED"}, {548, "RGB10_444_2P_PACKED"}, {550, "RGB10A8_2P_XR10"},
        {551, "RGB10A8_2P_XR10_sRGB"}, {552, "BGRA10_XR"}, {553, "BGRA10_XR_sRGB"}, {554, "BGR10_XR"},
        {555, "BGR10_XR_sRGB"}, {556, "RGBA16Float_XR"}, {560, "YCBCRA8_444_1P"}, {562, "YCBCR8_422_1P_REV"},
        {563, "YCBCR10_444_1P_PQ"}, {564, "YCBCR10_420_2P_PQ"}, {565, "YCBCR10_422_2P_PQ"},
        {566, "YCBCR10_444_2P_PQ"}, {567, "YCBCR10_420_2P_PACKED_PQ"}, {568, "YCBCR10_422_2P_PACKED_PQ"},
        {569, "YCBCR10_444_2P_PACKED_PQ"}, {570, "YCBCR12_420_2P"}, {571, "YCBCR12_422_2P"},
        {572, "YCBCR12_444_2P"}, {573, "YCBCR12_420_2P_PQ"}, {574, "YCBCR12_422_2P_PQ"},
        {575, "YCBCR12_444_2P_PQ"}, {576, "R10Unorm_X6"}, {577, "R10Unorm_X6_sRGB"}, {578, "RG10Unorm_X12"},
        {579, "RG10Unorm_X12_sRGB"}, {580, "YCBCR12_420_2P_PACKED"}, {581, "YCBCR12_422_2P_PACKED"},
        {582, "YCBCR12_444_2P_PACKED"}, {583, "YCBCR12_420_2P_PACKED_PQ"}, {584, "YCBCR12_422_2P_PACKED_PQ"},
        {585, "YCBCR12_444_2P_PACKED_PQ"}, {586, "RGB10A2Unorm_sRGB"}, {587, "RGB10A2Unorm_PQ"},
        {588, "R10Unorm_PACKED"}, {589, "RG10Unorm_PACKED"}, {590, "YCBCR10_444_1P_XR"},
        {591, "YCBCR10_420_2P_XR"}, {592, "YCBCR10_422_2P_XR"}, {593, "YCBCR10_444_2P_XR"},
        {594, "YCBCR10_420_2P_PACKED_XR"}, {595, "YCBCR10_422_2P_PACKED_XR"}, {596, "YCBCR10_444_2P_PACKED_XR"},
        {597, "YCBCR12_420_2P_XR"}, {598, "YCBCR12_422_2P_XR"}, {599, "YCBCR12_444_2P_XR"},
        {600, "YCBCR12_420_2P_PACKED_XR"}, {601, "YCBCR12_422_2P_PACKED_XR"}, {602, "YCBCR12_444_2P_PACKED_XR"},
        {603, "R12Unorm_X4"}, {604, "R12Unorm_X4_PQ"}, {605, "RG12Unorm_X8"}, {606, "R10Unorm_X6_PQ"},
        {607, "YCBCR10_444_1P_HLG"}, {608, "YCBCR10_420_2P_HLG"}, {609, "YCBCR10_422_2P_HLG"},
        {610, "YCBCR10_444_2P_HLG"}, {611, "YCBCR10_420_2P_PACKED_HLG"}, {612, "YCBCR10_422_2P_PACKED_HLG"},
        {613, "YCBCR10_444_2P_PACKED_HLG"}, {615, "YCBCR12_420_2P_HLG"}, {616, "YCBCR12_422_2P_HLG"},
        {617, "YCBCR12_444_2P_HLG"}, {618, "YCBCR12_420_2P_PACKED_HLG"}, {619, "YCBCR12_422_2P_PACKED_HLG"},
        {620, "YCBCR12_444_2P_PACKED_HLG"}, {621, "R10Unorm_X6_HLG"}, {622, "R12Unorm_X4_HLG"},
        {623, "RGB10A2Unorm_HLG"}, {624, "RGB10A8_2P"}, {625, "RGB10A8_2P_sRGB"}, {626, "RGB10A8_2P_PQ"},
        {627, "RGB10A8_2P_HLG"}, {628, "BGR10A2Unorm_sRGB"}, {629, "BGR10A2Unorm_PQ"}};
    for (const auto& [value, name] : names)
        if (value == format) return name;
    return nullptr;
}

void MetalGraphics::release(uint64_t id, MetalLock* lock) {
    if (submission_failed_ || linear_) throw std::runtime_error("cannot release after failed Metal submission");
    if (auto p = pipelines_.find(id); p != pipelines_.end()) {
        // Futures and retired handles can keep the shared_ptr count above
        // one after the final handle disappears. Only live handles count.
        if (p->second->key.empty() || p->second->handles == 1) {
            retire(p->second);
            pipeline_cache_.erase(p->second->key);
        }
        if (!p->second->key.empty()) --p->second->handles;
        pipelines_.erase(p);
        return;
    }
    // Only detach objects whose destructors cannot affect another lookup,
    // a view's use_count, heap placement, or the lifetime of guest pages.
    const auto drop = [&](auto& objects, auto it, bool independent) {
        if (lock && independent && pending_.empty()) {
            auto object = std::move(it->second);
            objects.erase(it);
            OutsideMetal outside(lock);
            auto released = std::move(object);
        } else objects.erase(it);
    };
    // The last view's Placement removes the range. Drop its reverse lookup
    // too, even if D3D12 never allocates at this address again.
    const auto forget = [&](ID3D12Resource* resource) {
        const auto it = placed_heaps_.find(resource);
        if (it == placed_heaps_.end()) return;
        if (const auto h = it->second.lock(); !h || !h->placed.contains(resource)) placed_heaps_.erase(it);
    };
    if (opaque_textures_.erase(id)) return;
    if (auto t = textures_.find(id); t != textures_.end()) {
        const auto& texture = t->second;
        const bool independent = !texture.placement && texture.shared.use_count() == 1 && !texture.shared->pages;
        auto* placed = texture.placement ? texture.placement->resource : nullptr;
        retire_resource(t->second, independent);
        drop(textures_, t, independent);
        if (placed) forget(placed);
        return;
    }
    if (auto b = buffers_.find(id); b != buffers_.end()) {
        const auto& buffer = b->second;
        const bool independent = !buffer.placement && !buffer.section && !buffer.pages;
        auto* placed = buffer.placement ? buffer.placement->resource : nullptr;
        if (buffer.resource || buffer.mapped) retire_resource(b->second, independent);
        visibility_buffers_.erase(id);
        drop(buffers_, b, independent);
        if (placed) forget(placed);
        return;
    }
    if (auto h = heaps_.find(id); h != heaps_.end()) {
        retire(h->second);
        heaps_.erase(h);
        return;
    }
    if (auto f = functions_.find(id); f != functions_.end()) {
        retire(f->second);
        functions_.erase(f);
        return;
    }
    if (layers_.contains(id)) {
        detach_surface(id);
        layers_.erase(id);
        return;
    }
    if (!queues_.erase(id) && !samplers_.erase(id) && !depth_states_.erase(id) &&
        !libraries_.erase(id))
        throw std::invalid_argument("unknown Metal resource handle");
}

// DXIL containers carry the compiler's actual requirements in SFI0, including
// on cache hits. A patch program concatenates three such containers.
static bool requires_int64(std::span<const uint8_t> data) {
    const auto word = [&](size_t offset) {
        uint32_t value;
        std::memcpy(&value, data.data() + offset, sizeof value);
        return value;
    };
    while (!data.empty()) {
        if (data.size() < 32 || std::memcmp(data.data(), "DXBC", 4)) break;
        const size_t size = word(24), count = word(28);
        if (size < 32 || size > data.size() || count > (size - 32) / 4) break;
        for (size_t i = 0; i < count; ++i) {
            const size_t at = word(32 + i * 4);
            if (at <= size - 16 && !std::memcmp(data.data() + at, "SFI0", 4) && word(at + 4) >= 8 &&
                (word(at + 8) & D3D_SHADER_REQUIRES_INT64_OPS)) return true;
        }
        data = data.subspan(size);
    }
    return false;
}

uint64_t MetalGraphics::new_function(std::string name, std::string profile, std::string metadata,
                                     std::string digest, std::vector<uint8_t> dxil, std::vector<MetalShaderBinding> bindings,
                                     MetalVertexInterface linkage, std::string unexecutable) {
    if (digest.size() != 64) throw std::invalid_argument("Metal compiler DXIL digest");
    if (!int64_shader_ops_ && (requires_int64(dxil) || requires_int64(linkage.ordered_dxil) || requires_int64(linkage.point_geometry))) {
        const std::string reason = "D3D12 device lacks Int64ShaderOps";
        if (!profile.starts_with("cs_")) throw std::runtime_error("Metal function " + name + " cannot execute: " + reason);
        // Keep unused kernels in a multi-entry library available for reflection.
        unexecutable = reason;
    }
    auto id = next_handle_++;
    auto fn = std::make_shared<Function>(Function{std::move(name), std::move(profile),
                       std::move(metadata), std::move(digest), std::move(dxil), std::move(bindings), std::move(linkage)});
    fn->unexecutable = std::move(unexecutable);
    functions_.emplace(id, std::move(fn));
    return id;
}

uint64_t MetalGraphics::new_library(std::shared_ptr<const MetalLibrary> library) {
    const auto id = next_handle_++;
    libraries_.emplace(id, std::move(library));
    return id;
}

static D3D12_COMPARISON_FUNC compare(uint32_t value) {
    // MTLSampler.h / MTLDepthStencil.h enumerate Never..Always from zero.
    if (value > 7) throw std::invalid_argument("MTLCompareFunction " + std::to_string(value));
    return D3D12_COMPARISON_FUNC(D3D12_COMPARISON_FUNC_NEVER + value);
}

uint64_t MetalGraphics::new_sampler(const IPAMetalSamplerInfo& s) {
    // Portrait+0x104d8..0x10504 (21D61) asks for private min/mag 2.
    // Preserve it in the immutable state, not as a D3D12 basic filter.
    if (s.min_filter > 2 || s.mag_filter > 2 || s.mip_filter > 2 || !s.anisotropy || s.anisotropy > 16 ||
        s.border > 2 || std::isnan(s.lod_min) || std::isnan(s.lod_max) || s.lod_min > s.lod_max)
        throw std::invalid_argument("MTLSamplerDescriptor filter, border, anisotropy or LOD range");
    for (auto address : s.address)
        if (address > 5) throw std::invalid_argument("MTLSamplerAddressMode " + std::to_string(address));
    // pixel_coordinates selects a kernel translation (IPAMetalTranslation.pixel_samplers);
    // the D3D12 sampler itself is the same.
    if (s.pixel_coordinates > 1) throw std::invalid_argument("MTLSamplerDescriptor normalizedCoordinates");
    // MTLSampler.h specifies minification, magnification, mip selection and
    // maximum anisotropy independently. This immutable state can be created
    // and labelled even when its particular combination needs shader lowering.
    auto id = next_handle_++;
    samplers_.emplace(id, Sampler{s, {}});
    return id;
}

MetalGraphics::Ptr<ID3D12DescriptorHeap> MetalGraphics::sampler_descriptors(uint64_t id, unsigned integer) {
    auto& sampler = live(samplers_, "sampler", id);
    auto s = sampler.info;
    const bool filters = s.min_filter || s.mag_filter || s.mip_filter == 2;
    if (integer) {
        for (auto address : s.address)
            if (address >= 4) throw std::invalid_argument("Metal integer sampler border color is not implemented");
        // An integer format cannot be filtered (Metal Feature Set Tables), and D3D12 has no
        // result for a filter there: it takes the nearest texel (air_to_dxil.cpp texture_call).
        if (filters && integer == 2) throw std::invalid_argument("one filtering Metal sampler for integer and other textures");
        s.min_filter = s.mag_filter = 0;
        s.mip_filter = s.mip_filter ? 1 : 0;
    }
    auto& descriptors = integer && filters ? sampler.nearest : sampler.descriptors;
    if (descriptors) return descriptors;
    // AGX has separate bits for the filters and for the anisotropy (SamplerStateFields, AGXMetalG16P_B0 0x221b16c18, 21D61),
    // and takes nearest samples along a stretched footprint. A D3D12 anisotropic filter is always linear. MTLSampler.h gives
    // the number of samples that can be taken, so where a filter is nearest one sample is taken: the same texel wherever
    // the footprint is not stretched, and never a blend that the App did not ask for.
    const bool anisotropic = s.anisotropy > 1 && s.min_filter && s.mag_filter && (s.mip_filter != 1 || anisotropic_point_mip_);
    if (s.min_filter == 2 || s.mag_filter == 2)
        throw std::invalid_argument("Metal sampler requires shader filtering: min=" + std::to_string(s.min_filter) +
            " mag=" + std::to_string(s.mag_filter) + " mip=" + std::to_string(s.mip_filter) +
            " maxAnisotropy=" + std::to_string(s.anisotropy));
    static constexpr D3D12_TEXTURE_ADDRESS_MODE addresses[] = {D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER};
    bool zero = false, border = false;
    for (auto address : s.address) {
        zero |= address == 4;
        border |= address == 5;
    }
    if (border && zero) throw std::invalid_argument("MTLSampler mixed ClampToZero and ClampToBorderColor");
    D3D12_SAMPLER_DESC desc{};
    desc.AddressU = addresses[s.address[0]];
    desc.AddressV = addresses[s.address[1]];
    desc.AddressW = addresses[s.address[2]];
    desc.MaxAnisotropy = anisotropic ? s.anisotropy : 1;
    desc.ComparisonFunc = compare(s.compare);
    desc.MinLOD = s.mip_filter ? s.lod_min : 0;
    desc.MaxLOD = s.mip_filter ? s.lod_max : 0;
    if (border && s.border == 2) std::fill_n(desc.BorderColor, 4, 1.0f);
    if (border && s.border == 1) desc.BorderColor[3] = 1.0f;
    // Keep separate descriptors for sample/sample_compare and, for ClampToZero,
    // the texture's alpha presence (MTLSampler.h specifies opaque zero for
    // textures without an alpha channel). Select at shader binding time.
    D3D12_DESCRIPTOR_HEAP_DESC views{};
    views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    views.NumDescriptors = 4;
    Ptr<ID3D12DescriptorHeap> samplers;
    check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&samplers)), "Create MTLSampler descriptor heap");
    auto handle = samplers->GetCPUDescriptorHandleForHeapStart();
    for (unsigned i = 0; i < 4; ++i) {
        auto reduction = (i & 1) ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        if (!anisotropic) desc.Filter = D3D12_ENCODE_BASIC_FILTER(s.min_filter, s.mag_filter, unsigned(s.mip_filter == 2), reduction);
        else if (s.mip_filter == 1) desc.Filter = D3D12_ENCODE_MIN_MAG_ANISOTROPIC_MIP_POINT_FILTER(reduction);
        else desc.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(reduction);
        if (zero) desc.BorderColor[3] = i >= 2 ? 1.0f : 0.0f;
        device_->CreateSampler(&desc, handle);
        handle.ptr += device_->GetDescriptorHandleIncrementSize(views.Type);
    }
    descriptors = std::move(samplers);
    return descriptors;
}

static D3D12_DEPTH_STENCILOP_DESC1 stencil_face(const IPAMetalStencilFace& f) {
    auto op = [](uint32_t value) {
        if (value > 7) throw std::invalid_argument("MTLStencilOperation " + std::to_string(value));
        return D3D12_STENCIL_OP(D3D12_STENCIL_OP_KEEP + value);
    };
    return {op(f.stencil_fail), op(f.depth_fail), op(f.pass), compare(f.compare), UINT8(f.read_mask), UINT8(f.write_mask)};
}
uint64_t MetalGraphics::new_depth_stencil(const IPAMetalDepthInfo& s) {
    D3D12_DEPTH_STENCIL_DESC2 desc{};
    desc.DepthFunc = compare(s.compare);
    desc.DepthWriteMask = s.write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthEnable = s.write || desc.DepthFunc != D3D12_COMPARISON_FUNC_ALWAYS;
    desc.FrontFace = stencil_face(s.front);
    desc.BackFace = stencil_face(s.back);
    auto active = [](const D3D12_DEPTH_STENCILOP_DESC1& f) {
        return f.StencilFunc != D3D12_COMPARISON_FUNC_ALWAYS || f.StencilFailOp != D3D12_STENCIL_OP_KEEP ||
               f.StencilDepthFailOp != D3D12_STENCIL_OP_KEEP || f.StencilPassOp != D3D12_STENCIL_OP_KEEP;
    };
    desc.StencilEnable = active(desc.FrontFace) || active(desc.BackFace);
    auto id = next_handle_++;
    if (const char* v = std::getenv("IPA_METAL_TRACE"); v && v[0] == '2')
        std::fprintf(stderr, "[metal-ds] %llu depth=%d write=%d func=%d stencil=%d front=%d/%d/%d/%d r%02x w%02x back=%d/%d/%d/%d r%02x w%02x\n",
                     (unsigned long long)id, desc.DepthEnable, desc.DepthWriteMask, desc.DepthFunc, desc.StencilEnable,
                     desc.FrontFace.StencilFunc, desc.FrontFace.StencilFailOp, desc.FrontFace.StencilDepthFailOp, desc.FrontFace.StencilPassOp,
                     desc.FrontFace.StencilReadMask, desc.FrontFace.StencilWriteMask, desc.BackFace.StencilFunc, desc.BackFace.StencilFailOp,
                     desc.BackFace.StencilDepthFailOp, desc.BackFace.StencilPassOp, desc.BackFace.StencilReadMask, desc.BackFace.StencilWriteMask);
    depth_states_.emplace(id, desc);
    return id;
}

static D3D12_RESOURCE_DESC buffer_desc(uint64_t size) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Width = (size + 15) & ~UINT64(15); // raw views cover whole words
    desc.DepthOrArraySize = desc.Height = desc.MipLevels = desc.SampleDesc.Count = 1;
    return desc;
}

IPAMetalAllocation MetalGraphics::allocation_info(const D3D12_RESOURCE_DESC& desc) {
    auto layout = device_->GetResourceAllocationInfo(0, 1, &desc);
    if (layout.SizeInBytes == UINT64_MAX || !layout.SizeInBytes || !std::has_single_bit(layout.Alignment))
        throw std::invalid_argument("GetResourceAllocationInfo rejected Metal resource layout");
    return {layout.SizeInBytes, layout.Alignment};
}
IPAMetalAllocation MetalGraphics::texture_layout(const IPAMetalTextureDescriptor& info) {
    return allocation_info(texture_desc(info));
}
IPAMetalAllocation MetalGraphics::buffer_layout(uint64_t size) {
    auto desc = buffer_desc(size);
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return allocation_info(desc);
}

uint64_t MetalGraphics::new_heap(uint64_t size, bool placement, MetalLock* lock) {
    constexpr uint64_t alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (!size || size > UINT64_MAX - (alignment-1)) return 0;
    D3D12_HEAP_DESC desc{};
    desc.Properties = heap(D3D12_HEAP_TYPE_DEFAULT);
    desc.Alignment = alignment;
    desc.SizeInBytes = (size + alignment-1) & ~(alignment-1);
    auto object = std::make_shared<MetalHeap>();
    object->placement = placement;
    HRESULT hr;
    {
        OutsideMetal outside(lock);
        hr = device_->CreateHeap(&desc, IID_PPV_ARGS(&object->resource));
    }
    if (hr == E_OUTOFMEMORY) return 0;
    check(hr, "Create MTLHeap");
    auto id = next_handle_++;
    heaps_.emplace(id, std::move(object));
    return id;
}

// For automatic heaps, return the first usable offset and the largest
// aligned free span. Both allocation and maxAvailableSize use the same gaps.
struct HeapSpace { uint64_t offset = UINT64_MAX, largest = 0; };
static HeapSpace heap_space(const std::map<uint64_t,uint64_t>& used, uint64_t size, uint64_t align, uint64_t needed) {
    if (!align) align = 1; // MTLHeap.h permits zero alignment.
    if (!std::has_single_bit(align)) throw std::invalid_argument("MTLHeap alignment must be a power of two");
    HeapSpace result;
    uint64_t cursor = 0;
    auto gap = [&](uint64_t end) {
        if (cursor > UINT64_MAX - (align-1)) return;
        uint64_t begin = (cursor + align-1) & ~(align-1);
        if (end < begin) return;
        result.largest = std::max(result.largest, end-begin);
        if (result.offset == UINT64_MAX && end-begin >= needed) result.offset = begin;
    };
    for (auto [start, length] : used) {
        gap(start);
        cursor = start+length;
    }
    gap(size);
    return result;
}

uint64_t MetalGraphics::heap_metric(uint64_t id, uint64_t kind, uint64_t alignment) {
    const auto& h = *live(heaps_, "heap", id);
    auto size = h.resource->GetDesc().SizeInBytes;
    if (kind == IPAMetalHeapSize) return size;
    // MTLHeap.h describes usedSize and maxAvailableSizeWithAlignment: for the
    // allocations the heap makes; a placement heap makes none and the value
    // it reports for client-placed, possibly overlapping resources is not
    // documented.
    if (h.placement) throw std::invalid_argument("MTLHeap usedSize or maxAvailableSize of a placement heap");
    if (kind == IPAMetalHeapLargest) return heap_space(h.ranges, size, alignment, 1).largest;
    if (kind != IPAMetalHeapUsed) throw std::invalid_argument("unknown MTLHeap query");
    uint64_t used = 0;
    for (auto [offset, length] : h.ranges) used += length;
    return used;
}

// CreateCommittedResource makes its memory resident, and waits on the CPU until
// the paging queue has done it: of the 340 us for a 1024x1024 texture (750 us
// for 2048x2048) 50 us are the creation. UIKit makes textures on the main thread
// all the time while it scrolls. So the memory is asked for here, and the queues
// wait for it in front of the next submission (when_resident). The new memory is
// zeroed by the kernel as before.
HRESULT MetalGraphics::create_resident(ComPtr<ID3D12Resource>& resource, MetalLock* lock,
                                        const std::function<HRESULT(D3D12_HEAP_FLAGS)>& create) {
    HRESULT hr;
    {
        OutsideMetal outside(lock);
        hr = create(paging_device_ ? D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT : D3D12_HEAP_FLAG_NONE);
    }
    // Order paging requests and fence values together, before publication.
    if (FAILED(hr) || !paging_device_) return hr;
    ID3D12Pageable* memory = resource.Get();
    hr = paging_device_->EnqueueMakeResident(D3D12_RESIDENCY_FLAG_NONE, 1, &memory, resident_fence_.Get(), resident_value_ + 1);
    if (SUCCEEDED(hr)) gpu::published(resident_fence_.Get(), ++resident_value_, {"residency", nullptr});
    else resource.Reset();
    return hr;
}

ID3D12CommandQueue* MetalGraphics::when_resident(ID3D12CommandQueue* queue) {
    if (resident_fence_ && Submission::completed_value(resident_fence_.Get()) < resident_value_)
        check(gpu::depend(queue, resident_fence_.Get(), resident_value_, "Wait for resident memory"), "Wait for resident memory");
    return queue;
}

// Metal queues may use one texture without waiting for each other: a drawable that the compositor still copies, a
// video surface that gets its next picture while another queue samples the last one, an atlas that two of them read.
// Every D3D12 list moves a texture out of COMMON and back, reads included, and a texture without
// D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS must not be in use on two queues meanwhile (OBJECT_ACCESSED_WHILE_
// STILL_IN_USE; the driver reset the graphics processor over it). So the queue waits for the list that used the texture
// last, which has waited for the ones before. That one is submitted already: queues cannot wait for each other in a circle.
// Buffers always allow it.
void MetalGraphics::wait_for_users(std::vector<ID3D12Resource*>& touched, ID3D12CommandQueue* queue) {
    std::sort(touched.begin(), touched.end());
    touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
    std::erase_if(touched, [](ID3D12Resource* r) { return r->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER; });
    std::vector<std::pair<ID3D12Fence*, UINT64>> waits;
    for (auto* resource : touched) {
        const auto it = last_uses_.find(resource);
        if (it == last_uses_.end() || it->second.queue == queue) continue;
        auto* fence = it->second.fence.Get();
        const auto wait = std::find_if(waits.begin(), waits.end(), [&](const auto& w) { return w.first == fence; });
        if (wait == waits.end()) waits.emplace_back(fence, it->second.value);
        else wait->second = std::max(wait->second, it->second.value);
    }
    for (const auto& [fence, value] : waits)
        if (Submission::completed_value(fence) < value) check(gpu::depend(queue, fence, value, "Wait for a texture on another queue"), "Wait for a texture on another queue");
}

void MetalGraphics::remember_use(const std::vector<ID3D12Resource*>& touched, ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value) {
    for (auto* resource : touched) last_uses_[resource] = {queue, fence, value};
    // A finished use says nothing more, and its texture may be gone.
    if (last_uses_.size() <= last_uses_limit_) return;
    std::erase_if(last_uses_, [](const auto& use) { return gpu::completed(use.second.fence.Get()) >= use.second.value; });
    last_uses_limit_ = std::max<size_t>(1024, last_uses_.size() * 2);
}

// Amortize one allocation and paging request over sixteen 64 KiB textures.
// Only ordinary, non-RT textures. Never recycle bytes: even partial first
// uploads see fresh zeroed memory. No guest heap or makeAliasable rights.
void MetalGraphics::place_small(TextureStorage& t, const D3D12_RESOURCE_DESC& desc, MetalLock* lock) {
    constexpr UINT64 unit = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, bytes = 16 * unit;
    if (!lock || !paging_device_ || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.Flags || desc.SampleDesc.Count != 1 || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 ||
        desc.Width > 256 || desc.Height > 256) return;
    const auto layout = device_->GetResourceAllocationInfo(0, 1, &desc);
    if (layout.SizeInBytes != unit || layout.Alignment != unit) return;
    if (!texture_page_) {
        // Bound stranded space even when one long-lived image pins each page.
        const auto slot = std::find_if(std::begin(texture_pages_), std::end(texture_pages_),
            [](const auto& page) { return page.expired(); });
        if (slot == std::end(texture_pages_)) return;
        *slot = texture_page_ = std::make_shared<TexturePage>();
        const D3D12_HEAP_DESC spec{bytes, heap(D3D12_HEAP_TYPE_DEFAULT), unit,
            D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES | D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT};
        Ptr<ID3D12Heap> storage;
        {
            OutsideMetal outside(lock);
            device_->CreateHeap(&spec, IID_PPV_ARGS(&storage));
        }
        ID3D12Pageable* memory = storage.Get();
        if (!memory || FAILED(paging_device_->EnqueueMakeResident(D3D12_RESIDENCY_FLAG_NONE, 1,
                &memory, resident_fence_.Get(), resident_value_ + 1))) {
            texture_page_.reset();
            return; // fall back to a single committed texture
        }
        ++resident_value_;
        texture_page_->heap = std::move(storage);
    }
    if (!texture_page_->heap) return; // another thread is refilling; don't wait
    t.page = texture_page_;
    const auto offset = t.page->next;
    t.page->next += unit;
    if (t.page->next == bytes) texture_page_.reset();
    OutsideMetal outside(lock);
    if (FAILED(device_->CreatePlacedResource(t.page->heap.Get(), offset, &desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t.resource)))) t.page.reset();
}

ComPtr<ID3D12Resource> MetalGraphics::allocate_resource(const D3D12_RESOURCE_DESC& desc, uint64_t heap_id,
                                                        std::shared_ptr<Placement>& lease, uint64_t offset, MetalLock* lock) {
    ComPtr<ID3D12Resource> resource;
    if (heap_id && live(heaps_, "heap", heap_id)->placement != (offset != kAutomaticPlacement))
        throw std::invalid_argument(offset == kAutomaticPlacement ? "MTLHeap allocation without an offset from a placement heap"
                                                                  : "MTLHeap allocation at an offset from an automatic heap");
    if (offset != kAutomaticPlacement) {
        // MTLHeap.h newBufferWithLength:options:offset: and
        // newTextureWithDescriptor:offset:: the offset is a multiple of the
        // alignment heapBufferSizeAndAlign / heapTextureSizeAndAlign report
        // (allocation_info), and the resource lies inside the heap.
        const auto& h = live(heaps_, "heap", heap_id);
        const auto alloc = allocation_info(desc);
        const auto size = h->resource->GetDesc().SizeInBytes;
        if (offset % alloc.align || alloc.size > size || offset > size - alloc.size)
            throw std::invalid_argument("MTLHeap placement offset " + std::to_string(offset) + " for " +
                                        std::to_string(alloc.size) + " bytes aligned to " + std::to_string(alloc.align));
        auto hr = device_->CreatePlacedResource(h->resource.Get(), offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                nullptr, IID_PPV_ARGS(&resource));
        if (hr == E_OUTOFMEMORY) return {};
        check(hr, "Create MTLHeap placed resource at an offset");
        lease = std::make_shared<Placement>();
        lease->owner = h;
        lease->offset = offset;
        lease->index = &placed_heaps_;
        lease->resource = resource.Get();
        h->placed[resource.Get()] = {offset, alloc.size};
        placed_heaps_[resource.Get()] = h;
        return resource;
    }
    if (!heap_id) {
        auto props = heap(D3D12_HEAP_TYPE_DEFAULT);
        auto hr = create_resident(resource, lock, [&](D3D12_HEAP_FLAGS flags) {
            return device_->CreateCommittedResource(&props, flags, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                    nullptr, IID_PPV_ARGS(&resource));
        });
        if (hr == E_OUTOFMEMORY) return {};
        if (FAILED(hr)) {
            const auto text = "Create Metal committed resource: dimension " + std::to_string(desc.Dimension) + ", " +
                std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + "x" + std::to_string(desc.DepthOrArraySize) +
                ", levels " + std::to_string(desc.MipLevels) + ", DXGI format " + std::to_string(desc.Format) +
                ", samples " + std::to_string(desc.SampleDesc.Count) + ", flags " + std::to_string(desc.Flags);
            check(hr, text.c_str());
        }
        return resource;
    }
    const auto& h = live(heaps_, "heap", heap_id);
    auto alloc = allocation_info(desc);
    auto gap = heap_space(h->ranges, h->resource->GetDesc().SizeInBytes, alloc.align, alloc.size);
    if (gap.offset == UINT64_MAX) return {};
    auto hr = device_->CreatePlacedResource(h->resource.Get(), gap.offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                                            nullptr, IID_PPV_ARGS(&resource));
    if (hr == E_OUTOFMEMORY) return {};
    check(hr, "Create MTLHeap placed resource");
    lease = std::make_shared<Placement>();
    lease->owner = h;
    lease->offset = gap.offset;
    h->ranges.emplace(gap.offset, alloc.size);
    lease->reserved = true;
    return resource;
}

// D3D12 CreatePlacedResource, "Simple model": activate with an aliasing barrier.
// RT/DS storage also requires initialization. Recorded in the first command
// list that uses the resource, in front of that use.
void MetalGraphics::activate(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, bool& pending) {
    // Placement heap: MTLHeap.h leaves the contents of a resource undefined
    // once an overlapping resource is used. D3D12 requires an aliasing
    // barrier (and for render targets and depth an initialization) whenever
    // use moves between overlapping placed resources, so a resource whose
    // range another one took since its own last use is activated again.
    if (auto it = placed_heaps_.find(resource); it != placed_heaps_.end()) {
        const auto h = it->second.lock();
        if (!h || !h->placed.contains(resource)) {
            placed_heaps_.erase(it); // a destroyed resource's address
        } else {
            if (std::find(h->current.begin(), h->current.end(), resource) != h->current.end()) {
                pending = false;
                return;
            }
            const auto [offset, size] = h->placed.at(resource);
            std::erase_if(h->current, [&](ID3D12Resource* other) {
                const auto [o, s] = h->placed.at(other);
                return o < offset + size && offset < o + s;
            });
            h->current.push_back(resource);
            pending = true;
        }
    }
    if (!pending) return;
    pending = false;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceAfter = resource;
    list->ResourceBarrier(1, &barrier);
    const auto flags = resource->GetDesc().Flags;
    if (!(flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) return;
    barrier = {};
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET};
    list->ResourceBarrier(1, &barrier);
    list->DiscardResource(resource, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
}

void MetalGraphics::make_aliasable(uint64_t id) {
    auto it = buffers_.find(id);
    auto p = it != buffers_.end() ? it->second.placement : live(textures_, "texture", id).placement;
    if (!p) throw std::invalid_argument("makeAliasable on a non-heap resource");
    if (p->reserved) {
        p->owner->ranges.erase(p->offset);
        p->reserved = false;
    }
}

void MetalGraphics::Texture::require_nonplanar(const char* operation) const {
    // The shader representation of a video picture has no corresponding
    // packed guest bytes. Only shader reads may consume that representation.
    if (shared->chroma)
        throw std::invalid_argument(std::string("Metal texture over the planes of a video picture: ") + operation + " is not implemented");
}

void MetalGraphics::discard(uint64_t id, GuestMemory& mem) {
    // The guest no longer relies on the bytes. Recreate independent backing
    // so CPU data and GPU data are discarded together, without a fabricated
    // successful discard of an aliased range or sparse heap.
    if (auto it = textures_.find(id); it != textures_.end()) {
        it->second.require_nonplanar("discard");
        if (it->second.placement) throw std::invalid_argument("MTLTexture purgeable Empty for a heap suballocation");
        if (it->second.shared.use_count() > 1) return; // views keep the storage; its contents are undefined now
        auto replacement = create_texture(it->second.descriptor);
        if (!replacement) throw std::runtime_error("MTLTexture discard reallocation");
        try { retire_resource(it->second); }
        catch (...) { textures_.erase(replacement); throw; }
        {
            // Destroy an unretired resource before the page it was placed in.
            // Memberwise assignment would drop the page first.
            const auto old = std::move(it->second);
        }
        it->second = std::move(live(textures_, "texture", replacement));
        textures_.erase(replacement);
        return;
    }
    if (auto it = buffers_.find(id); it != buffers_.end()) {
        auto& b = it->second;
        if (b.placement) throw std::invalid_argument("MTLBuffer purgeable Empty for a heap suballocation");
        if (b.shared_address) {
            static constexpr uint8_t zero[4096]{};
            for (uint64_t offset = 0; offset < b.length; offset += sizeof zero)
                if (!mem.write(b.shared_address+offset, zero, std::min<uint64_t>(sizeof zero, b.length-offset)))
                    throw std::invalid_argument("MTLBuffer discard inaccessible shared contents");
            return;
        }
        auto replacement = new_buffer(b.length, 0, 0, mem);
        if (!replacement) throw std::runtime_error("MTLBuffer discard reallocation");
        try { retire_resource(b); }
        catch (...) { buffers_.erase(replacement); throw; }
        b = std::move(live(buffers_, "buffer", replacement));
        buffers_.erase(replacement);
        return;
    }
    throw std::invalid_argument("MTLHeap setPurgeableState Empty");
}

static ComPtr<ID3D12Resource> transfer_buffer(ID3D12Device* device, UINT64 size, bool upload) {
    auto desc = buffer_desc(size);
    auto props = heap(upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK);
    ComPtr<ID3D12Resource> resource;
    check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
        upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&resource)), "Create buffer staging resource");
    return resource;
}

static void upload_buffer_bytes(ID3D12Resource* staging, GuestMemory& mem, UINT64 address, UINT64 length, uint8_t value = 0) {
    D3D12_RANGE none{};
    void* mapped;
    check(staging->Map(0, &none, &mapped), "Map upload buffer");
    bool ok = true;
    if (address) ok = mem.read(address, mapped, size_t(length));
    else std::memset(mapped, value, size_t(length));
    staging->Unmap(0, nullptr);
    if (!ok) throw std::invalid_argument("MTLBuffer unreadable upload bytes");
}

uint64_t MetalGraphics::new_buffer(uint64_t length, uint64_t shared_address, uint64_t initial, GuestMemory& mem, uint64_t heap_id,
                                   uint64_t offset, MetalLock* lock) {
    if (length > max_buffer_length_) return 0;
    // The client may wrap read-only pages (QuartzCore does with image pixels,
    // 21D61 0x1893fb740). A GPU write to them still fails in GuestMemory::write.
    if (!length || (shared_address && !mem.check(shared_address, length, kProtRead)))
        throw std::invalid_argument("MTLBuffer length or contents address");
    Buffer created{{}, length, shared_address};
    // An `initial` of 1 marks client memory: the task may unmap it while
    // commands that use it wait.
    if (shared_address && initial == 1 && !heap_id) created.pages = mem.hold_for_device(shared_address, length);
    if (!shared_address || heap_id) {
        auto desc = buffer_desc(length);
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        created.resource = allocate_resource(desc, heap_id, created.placement, offset, lock);
        if (!created.resource) return 0;
        created.activate = heap_id != 0;
    }
    // Reserve ownership before recording a copy. If map insertion failed
    // afterwards, the open upload list would reference a destroyed buffer.
    const auto id = next_handle_++;
    auto& buffer = buffers_.emplace(id, std::move(created)).first->second;
    if (!shared_address && initial) try {
        auto& pending = uploads();
        auto& commands = pending.commands;
        const auto staging = pending.uploads.allocate(device_.Get(), length, 16);
        if (!mem.read(initial, staging.data, size_t(length))) throw std::invalid_argument("MTLBuffer unreadable upload bytes");
        activate(commands.list.Get(), buffer.resource.Get(), buffer.activate);
        commands.transition(buffer.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        commands.list->CopyBufferRegion(buffer.resource.Get(), 0, staging.resource, staging.offset, length);
        commands.transition(buffer.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    } catch (...) {
        buffers_.erase(id);
        throw;
    }
    return id;
}

uint64_t MetalGraphics::new_mapped_buffer(uint64_t length, uint64_t& contents, GuestMemory& mem, MetalLock* lock) {
    Ptr<ID3D12Device3> device;
    if (!length || length > (1ull << 30) || FAILED(device_.As(&device))) return 0;
    auto section = std::make_shared<Section>();
    Buffer buffer{{}, length, 0};
    {
        OutsideMetal outside(lock);
        section->memory = &mem;
        const uint64_t size = (length + GuestMemory::kSectionGranularity - 1) & ~(GuestMemory::kSectionGranularity - 1);
        section->handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(size >> 32), DWORD(size), nullptr);
        if (section->handle) section->view = MapViewOfFile(section->handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(size));
        if (!section->view || FAILED(device->OpenExistingHeapFromAddress(section->view, IID_PPV_ARGS(&section->heap)))) return 0;
        auto desc = buffer_desc(size);
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER; // required in an existing heap
        if (FAILED(device_->CreatePlacedResource(section->heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 IID_PPV_ARGS(&buffer.mapped)))) return 0;
        const auto address = mem.map_section(section->handle, size, "metal-buffer");
        if (!address) return 0;
        section->address = *address;
        section->size = size;
        buffer.shared_address = contents = *address;
    }
    buffer.section = std::move(section);
    const auto id = next_handle_++;
    buffers_.emplace(id, std::move(buffer));
    return id;
}

ID3D12Resource* MetalGraphics::writable(Buffer& buffer) {
    if (!buffer.resource) {
        auto desc = buffer_desc(buffer.length);
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        buffer.resource = allocate_resource(desc, 0, buffer.placement);
        if (!buffer.resource) throw std::runtime_error("MTLBuffer GPU storage");
    }
    return buffer.resource.Get();
}

MetalGraphics::BufferView MetalGraphics::readable(PendingCommands& pending, uint64_t handle, unsigned stride) {
    auto& b = live(buffers_, "buffer", handle);
    if (!b.shared_address || std::find(pending.written.begin(), pending.written.end(), handle) != pending.written.end()) {
        activate(pending.commands.list.Get(), writable(b), b.activate);
        return {b.resource.Get(), 0, true};
    }
    if (b.mapped) return {b.mapped.Get(), 0, false}; // buffers are promoted from COMMON by each read
    for (const auto& u : pending.uploaded)
        if (u.handle == handle && (!stride || u.offset % stride == 0)) return {u.resource, u.offset, false};
    // Commit time snapshot. A structured view starts at a multiple of its stride.
    const auto slice = pending.uploads.allocate(device_.Get(), b.length, std::lcm<UINT64>(256, std::max(1u, stride)));
    if (!pending.memory->device_read(b.pages.get(), b.shared_address, slice.data, size_t(b.length)))
        throw std::invalid_argument("MTLBuffer unreadable upload bytes");
    if (measure_submissions) { ++timings.shared_buffers; timings.upload_bytes += b.length; }
    ++whole_copies_;
    whole_bytes_ += b.length;
    pending.uploaded.push_back({handle, stride, slice.resource, slice.offset});
    return {slice.resource, slice.offset, false};
}

void MetalGraphics::keep_until_complete(PendingCommands& pending, Ptr<ID3D12Resource> resource) {
    pending.temporaries.push_back(std::move(resource));
}

bool MetalGraphics::read_shared(PendingCommands& pending, uint64_t handle, uint64_t offset, void* out, size_t size) {
    const auto& b = live(buffers_, "buffer", handle);
    if (!b.shared_address || std::find(pending.written.begin(), pending.written.end(), handle) != pending.written.end()) return false;
    if (!pending.memory->device_read(b.pages.get(), b.shared_address + offset, out, size)) throw std::invalid_argument("MTLBuffer unreadable indirect arguments");
    return true;
}

D3D12_INDEX_BUFFER_VIEW MetalGraphics::upload_indices(PendingCommands& pending, const std::vector<uint32_t>& indices) {
    const auto bytes = indices.size() * sizeof(uint32_t);
    if (bytes > UINT32_MAX) throw std::invalid_argument("Metal line loop or triangle fan of too many vertices");
    const auto slice = pending.uploads.allocate(device_.Get(), bytes, 4);
    std::memcpy(slice.data, indices.data(), bytes);
    return {slice.resource->GetGPUVirtualAddress() + slice.offset, UINT(bytes), DXGI_FORMAT_R32_UINT};
}

MetalGraphics::BufferView MetalGraphics::shader_readable(PendingCommands& pending, uint64_t handle, uint64_t offset, unsigned stride) {
    auto view = readable(pending, handle, stride);
    view.offset += offset;
    if (stride || view.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0) return view;
    // Metal accepts any multiple of four. A raw view starts at a multiple of 16.
    const auto& b = live(buffers_, "buffer", handle);
    if (!b.shared_address || view.tracked) throw std::invalid_argument("Metal private buffer offset " + std::to_string(offset) + " in a raw view");
    const auto slice = pending.uploads.allocate(device_.Get(), b.length - offset, 256);
    if (!pending.memory->device_read(b.pages.get(), b.shared_address + offset, slice.data, size_t(b.length - offset)))
        throw std::invalid_argument("MTLBuffer unreadable upload bytes");
    if (measure_submissions) { ++timings.shared_buffers; timings.upload_bytes += b.length - offset; }
    ++shifted_copies_;
    shifted_bytes_ += b.length - offset;
    return {slice.resource, slice.offset, false};
}

// Framebuffer fetch: D3D12 cannot read the bound render target. Copy the drawn
// area to a texture of its own, unless nothing was drawn since the last copy.
// A pipeline with ordered views (Pipeline::ordered) then reads and writes that
// texture beside the attachment, so it stays current across its draws. Without
// them every fragment of a draw reads the colour from before the draw.
ID3D12DescriptorHeap* MetalGraphics::fetch_attachment(ID3D12GraphicsCommandList* list, PendingCommands& pending, Texture& t,
                                                      const D3D12_RECT& area, ResourceStates& active_states) {
    auto desc = t.resource->GetDesc();
    // A multisample attachment is copied with its samples (CopyTextureRegion
    // takes such a subresource only as a whole) to a multisample texture,
    // which D3D12 creates only as a render target; the function loads the
    // sample it shades (air_to_dxil.cpp air.render_target).
    const bool multisample = desc.SampleDesc.Count != 1;
    if (multisample && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        throw std::invalid_argument("Metal framebuffer fetch from a multisample depth attachment");
    const UINT subresource = t.first_level + t.first_slice * desc.MipLevels;
    if (!t.fetch) {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        if (!multisample) {
            desc.Width = t.descriptor.width;
            desc.Height = t.descriptor.height;
        }
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Alignment = 0;
        desc.Format = texture_format(t.descriptor.format);
        desc.Flags = multisample ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET :
                     ordered_format(t.descriptor.format) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        std::shared_ptr<Placement> none;
        t.fetch = allocate_resource(desc, 0, none);
        D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (!t.fetch) throw std::runtime_error("Metal framebuffer fetch storage");
        check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&t.fetch_srv)), "Metal framebuffer fetch view");
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = desc.Format;
        srv.ViewDimension = multisample ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
        if (!multisample) srv.Texture2D.MipLevels = 1;
        srv.Shader4ComponentMapping = t.descriptor.format == metal_r8_srgb
            ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1)
            : t.descriptor.format == metal_rg8_srgb
            ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1)
            : metal_alpha_one(t.descriptor.format)
            ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 1, 2, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1)
            : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        device_->CreateShaderResourceView(t.fetch.Get(), &srv, t.fetch_srv->GetCPUDescriptorHandleForHeapStart());
    }
    const auto known = pending.tables.fetched.find({t.resource.Get(), subresource});
    if (known != pending.tables.fetched.end() && known->second.left <= area.left && known->second.top <= area.top &&
        known->second.right >= area.right && known->second.bottom >= area.bottom) return t.fetch_srv.Get();
    pending.tables.fetched[{t.resource.Get(), subresource}] = area;
    active_states.use(t.resource.Get(), t.target, D3D12_RESOURCE_STATE_COPY_SOURCE);
    active_states.use(t.fetch.Get(), {}, D3D12_RESOURCE_STATE_COPY_DEST);
    active_states.flush(list);
    if (area.right > area.left && area.bottom > area.top) {
        D3D12_TEXTURE_COPY_LOCATION from{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{t.fetch.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = subresource;
        D3D12_BOX box{UINT(area.left), UINT(area.top), t.plane, UINT(area.right), UINT(area.bottom), t.plane + 1};
        if (multisample) {
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            pending.tables.fetched[{t.resource.Get(), subresource}] = {0, 0, LONG(desc.Width), LONG(desc.Height)};
        } else list->CopyTextureRegion(&to, UINT(area.left), UINT(area.top), 0, &from, &box);
    }
    return t.fetch_srv.Get();
}

void MetalGraphics::submit(uint64_t queue, std::span<const IPAMetalCommand> packets, GuestMemory& mem, MetalLock* lock) {
    complete(schedule(queue, packets, mem, lock) & ~IPAMetalTicketWritesShared, mem, lock);
}

// The bytes of an IOSurface follow the GPU that draws into it (SurfaceReadback).
// On a device the kernel orders the command buffers of all tasks over a
// surface: one that reads it runs after the ones committed before it that
// write it. So the drawing of another process or queue lands in the shared
// bytes before they are read or written here, as IOSurfaceLock does it.
void MetalGraphics::settle_surface(uint64_t address, GuestMemory& mem) {
    if (!address) return;
    if (wide_download_ticket_) settle_wide_downloads(mem);
    const auto found = mem.object_at(address);
    const auto object = found ? found->object : nullptr;
    if (!object) return;
    std::shared_ptr<SurfaceReadback> writer;
    {
        std::lock_guard lock(object->mutex);
        writer = object->surface_readback;
    }
    if (writer) writer->finish(*object);
}

IPAMetalTransfer MetalGraphics::surface_region(const Texture& t) const {
    const auto d = t.resource->GetDesc();
    return {0, 0, 0, uint32_t(d.Width), d.Height, 1, 0, 0, t.shared->address, t.shared->row, 0};
}

uint64_t MetalGraphics::create_420_surface(IPAMetalTextureDescriptor info, const IPAMetal420Surface& s, GuestMemory& mem, MetalLock* lock) {
    // 21D61 MTLPixelFormatRGB8_420_2P: the shader reads component bytes, not
    // matrix-converted RGB. YCBCR8_420_2P: the texture unit converts them, and
    // for _sRGB makes the result linear. Refresh both guest planes on submission.
    const auto planar = video_color::planar_format(info.format);
    if (!planar) throw std::invalid_argument("Metal planar pixelFormat " + std::to_string(info.format));
    const uint64_t h = info.height, ch = (h + planar->down - 1) / planar->down, size = planar->bits > 8 ? 2 : 1;
    if (planar->converted != bool(s.matrix) || s.matrix > 6 || info.type != 2 || !info.width || !h || info.depth != 1 ||
        info.levels != 1 || info.samples != 1 || info.array_length != 1 || (size > 1 && ((s.luma | s.luma_row | s.chroma | s.chroma_row) & 1)) ||
        !s.luma || !s.chroma || s.luma_row < info.width * size ||
        s.chroma_row < (uint64_t(info.width) + planar->across - 1) / planar->across * 2 * size ||
        s.luma_row > (UINT64_MAX - s.luma) / h || s.chroma_row > (UINT64_MAX - s.chroma) / ch ||
        s.chroma < s.luma + s.luma_row * h ||
        !mem.check(s.luma, s.luma_row * h, kProtRead) || !mem.check(s.chroma, s.chroma_row * ch, kProtRead))
        throw std::invalid_argument("Metal planar IOSurface layout, pixelFormat " + std::to_string(info.format) +
                                    " matrix " + std::to_string(s.matrix));
    // Only the host representation: RGBA8Unorm(_sRGB), RGB10A2Unorm, RGBA16Float.
    const uint32_t format = info.format;
    info.format = size == 1 ? (planar->linear ? 71 : 70) : planar->linear ? 115 : 90;
    const auto id = create_texture(info, 0, kAutomaticPlacement, lock);
    if (!id) return 0; // out of memory
    auto& shared = *live(textures_, "texture", id).shared;
    shared.address = s.luma;
    shared.row = s.luma_row;
    shared.chroma = s.chroma;
    shared.planar = format;
    shared.chroma_row = s.chroma_row;
    shared.matrix = uint32_t(s.matrix);
    return id;
}

void MetalGraphics::attach_surface(uint64_t id, uint64_t address, uint64_t row, GuestMemory& mem,
                                   uint64_t alpha, uint64_t alpha_row) {
    // An opaque texture over the surface: the surface stays its storage, and
    // every use of the contents stops (create_texture), so nothing is shared.
    if (opaque_textures_.contains(id)) {
        if (!address || !row || alpha) throw std::invalid_argument("Metal IOSurface storage layout");
        return;
    }
    auto& t = live(textures_, "texture", id);
    t.require_nonplanar("IOSurface reattachment");
    const auto& d = t.descriptor;
    // 21D61 WebKit.GPU 'b3a8' uses two independent pitches (5376 and
    // 1536 at 1290x2796). Never infer the alpha base from the color pitch.
    const bool dual = metal_xr_dual(d.format);
    if (d.type != 2 || d.levels != 1 || d.array_length != 1 || d.samples != 1 ||
        !address || !row || (d.format >= 130 && !metal_xr(d.format) && !metal_422(d.format)) || d.format == 41 ||
        !d.height || row > UINT64_MAX / d.height || !mem.check(address, row * (d.height - 1) + 1, kProtRead) || // transfers check the texels themselves
        dual != bool(alpha) || (dual && (alpha < address || alpha - address < row * d.height ||
            row < uint64_t(d.width) * 4 || alpha_row < d.width || alpha_row > UINT64_MAX / d.height ||
            !mem.check(alpha, alpha_row * d.height, kProtRead | kProtWrite)))) {
        std::ostringstream reason;
        reason << "Metal IOSurface storage layout: type=" << d.type << " format=" << d.format
               << " dimensions=" << d.width << "x" << d.height << " levels=" << d.levels
               << " array=" << d.array_length << " samples=" << d.samples << " row=" << row
               << " address=0x" << std::hex << address;
        throw std::invalid_argument(reason.str());
    }
    const auto pages = mem.held_for_device(address);
    for (const auto& [other, candidate] : textures_) {
        if (other == id || candidate.shared->address != address || candidate.shared->chroma) continue;
        if (candidate.shared->pages && candidate.shared->pages != pages && mem.device_pages_unmapped(*candidate.shared->pages)) continue;
        const auto desc = candidate.resource->GetDesc();
        if ((candidate.descriptor.format != d.format && (metal_compact(candidate.descriptor.format) || metal_compact(d.format))) ||
            !metal_wide_compatible(candidate.descriptor.format, d.format) ||
            candidate.shared->alpha != alpha || candidate.shared->alpha_row != alpha_row ||
            desc.Width != d.width || desc.Height != d.height || candidate.shared->row != row ||
            desc.Format != t.resource->GetDesc().Format || desc.Flags != t.resource->GetDesc().Flags)
            continue; // different views synchronize through the common CPU storage
        t.resource = candidate.resource;
        t.page = candidate.page;
        t.shared = candidate.shared;
        if (!t.shared->pages) t.shared->pages = pages;
        return;
    }
    t.shared->address = address;
    t.shared->pages = pages;
    t.shared->row = row;
    t.shared->alpha = alpha;
    t.shared->alpha_row = alpha_row;
    transfer_pixels(t, surface_region(t), mem, true, {}, nullptr);
}

// MTLBuffer.h newTextureWithDescriptor:offset:bytesPerRow: (and SPI
// newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:, 21D61
// Metal 0x187a7f528): the texels of one 2D image are the buffer's bytes, rows
// bytesPerRow apart. D3D12 lays a texture out in rows of 256-byte multiples
// (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT) where Metal's are multiples of
// deviceLinearTextureAlignmentBytes (16), so the texture keeps a resource of
// its own and sync_linear copies its rows around each use.
void MetalGraphics::link_buffer_texture(uint64_t id, uint64_t buffer, uint64_t offset, uint64_t row) {
    auto& t = live(textures_, "texture", id);
    t.require_nonplanar("buffer alias");
    auto& b = live(buffers_, "buffer", buffer);
    if (b.shared_address) throw std::invalid_argument("Metal linear texture over a buffer with CPU storage");
    const auto f = t.descriptor.format;
    const auto desc = t.resource->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 ||
        desc.SampleDesc.Count != 1 || (f >= 130 && !metal_rgbx_storage(f) && !(metal_xr(f) && !metal_xr_dual(f))))
        throw std::invalid_argument("Metal linear texture of more than one uncompressed 2D image");
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_size, &total);
    if (metal_compact(f)) row_size = desc.Width * compact_bytes(f);
    if (metal_xr(f) && !metal_xr_64(f)) row_size = desc.Width * 4;
    if (!rows || !row_size || row < row_size || offset > b.length || row_size > b.length - offset ||
        (rows - 1) > (b.length - offset - row_size) / row)
        throw std::invalid_argument("Metal linear texture rows past the buffer");
    has_linear_textures_ = true;
    t.shared->sampled_pixels.reset();
    t.shared->linear_buffer = buffer;
    t.shared->linear_offset = offset;
    t.shared->linear_row = row;
}

// Private MTLBuffer aliases never pass through guest memory. Convert the
// copy footprint on the same list, with the same XR codebooks as CPU blits.
// A packed staging row also makes a last partial DWORD safe for R8/RG8.
void MetalGraphics::convert_linear(ID3D12GraphicsCommandList* list, PendingCommands& pending, Texture& t,
                                    bool upload, ResourceStates& states, ID3D12Resource* memory,
                                    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout, UINT64 size) {
    if (!linear_conversion_) {
        D3D12_ROOT_PARAMETER args[4]{};
        args[0].ParameterType = args[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        args[1].Descriptor = {1, 0};
        args[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        args[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        args[3].Constants = {0, 0, 6};
        D3D12_ROOT_SIGNATURE_DESC root{4, args};
        Ptr<ID3DBlob> blob, code, errors;
        check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "Serialize linear conversion root");
        check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&linear_root_)), "Linear conversion root");
        static constexpr char shader[] = R"(
            ByteAddressBuffer src : register(t0);
            ByteAddressBuffer lut : register(t1);
            RWByteAddressBuffer dst : register(u0);
            cbuffer Params : register(b0) { uint width, height, pitch, bytes, shift, upload; }
            uint decode(uint c, uint s) { return (lut.Load(4*(65536+c)) >> s) & 65535; }
            uint encode(uint h, uint s) { return (lut.Load(4*(h & 65535)) >> s) & 1023; }
            [numthreads(8,8,1)]
            void convert(uint3 id : SV_DispatchThreadID) {
                uint x = id.x, row = id.y * pitch;
                if (x >= width || id.y >= height) return;
                if (shift == 34) { // A1BGR5: alpha moves between the lowest and the highest bit
                    if (x*2 >= width) return;
                    uint p = src.Load(row + x*4);
                    dst.Store(row + x*4, upload ? ((p >> 1) & 0x7fff7fff) | ((p & 0x10001) << 15)
                                                : ((p << 1) & 0xfffefffe) | ((p >> 15) & 0x10001));
                    return;
                }
                if (bytes < 4) {
                    uint n = 4 / bytes;
                    if (x * n >= width) return;
                    uint word = 0, mask = (1u << (bytes * 8)) - 1;
                    if (upload) word = src.Load(row + x*4);
                    for (uint i = 0; i < n && x*n+i < width; ++i) {
                        uint pixel = row + 4*(x*n+i);
                        uint v = upload ? (word >> (i*bytes*8)) & mask : src.Load(pixel);
                        if (shift == 33) { // ABGR4, as compact_unpack and compact_pack
                            uint4 c = upload ? (uint4(v >> 12, v >> 8, v >> 4, v) & 15) * 17
                                             : ((uint4(v, v >> 8, v >> 16, v >> 24) & 255) * 15 + 127) / 255;
                            v = upload ? c.r | (c.g << 8) | (c.b << 16) | (c.a << 24) : (c.r << 12) | (c.g << 8) | (c.b << 4) | c.a;
                        } else if (upload) v |= 0xff000000;
                        if (upload) dst.Store(pixel, v);
                        else word |= (v & mask) << (i*bytes*8);
                    }
                    if (!upload) dst.Store(row + x*4, word);
                    return;
                }
                uint at = row + bytes*x;
                if (shift == 32) {
                    uint p = src.Load(at);
                    dst.Store(at, (p & 0xc00ffc00) | ((p & 1023) << 20) | ((p >> 20) & 1023));
                } else if (upload) {
                    uint p = src.Load(at);
                    uint q = bytes == 8 ? src.Load(at+4) : 0;
                    uint r = bytes == 8 ? (q >> 6) & 1023 : (p >> 20) & 1023;
                    uint g = bytes == 8 ? p >> 22 : (p >> 10) & 1023;
                    uint b = bytes == 8 ? (p >> 6) & 1023 : p & 1023;
                    uint a = bytes == 8 ? decode(q >> 22, 0) : 0x3c00;
                    dst.Store2(row + 8*x, uint2(decode(r,shift) | (decode(g,shift) << 16), decode(b,shift) | (a << 16)));
                } else {
                    uint2 h = src.Load2(row + 8*x);
                    uint r = encode(h.x,shift), g = encode(h.x >> 16,shift), b = encode(h.y,shift);
                    if (bytes == 8) dst.Store2(at, uint2((b << 6) | (g << 22), (r << 6) | (encode(h.y >> 16,0) << 22)));
                    else dst.Store(at, b | (g << 10) | (r << 20));
                }
            }
        )";
        check(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "convert", "cs_5_1",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors), "Linear conversion shader");
        D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
        state.pRootSignature = linear_root_.Get();
        state.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        auto lut = transfer_buffer(device_.Get(), (65536+1024)*4, true);
        const auto& plain = xr_codes(false);
        const auto& curved = xr_codes(true);
        D3D12_RANGE none{};
        void* data;
        check(lut->Map(0, &none, &data), "Map linear conversion table");
        auto* words = static_cast<uint32_t*>(data);
        for (UINT i = 0; i < 65536; ++i) words[i] = plain.color[i] | (UINT(curved.color[i]) << 16);
        for (UINT i = 0; i < 1024; ++i) words[65536+i] = xr_rgb_half(i) | (UINT(xr_srgb_half(i)) << 16);
        lut->Unmap(0, nullptr);
        linear_lut_ = std::move(lut);
        check(device_->CreateComputePipelineState(&state, IID_PPV_ARGS(&linear_conversion_)), "Linear conversion pipeline");
    }
    const auto f = t.descriptor.format;
    const UINT bpp = f == 41 ? 2 : metal_compact(f) ? compact_bytes(f) : metal_xr_64(f) ? 8 : 4;
    const auto& s = *t.shared;
    const auto& box = layout.Footprint;
    const UINT constants[] = {box.Width, box.Height, box.RowPitch, bpp, f == metal_bgr10a2 ? 32u :
        f == metal_abgr4 ? 33u : f == 41 ? 34u : metal_xr_srgb(f) ? 16u : 0u, UINT(upload)};
    auto desc = buffer_desc(size);
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    std::shared_ptr<Placement> none;
    auto src = allocate_resource(desc, 0, none), dst = allocate_resource(desc, 0, none);
    if (!src || !dst) throw std::runtime_error("Metal linear conversion storage");
    auto* image = t.resource.Get();
    D3D12_TEXTURE_COPY_LOCATION tex{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION rows{upload ? dst.Get() : src.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    rows.PlacedFootprint = layout;
    states.use(upload ? memory : image, {}, D3D12_RESOURCE_STATE_COPY_SOURCE);
    states.use(src.Get(), {}, D3D12_RESOURCE_STATE_COPY_DEST);
    states.flush(list);
    if (upload) {
        for (UINT y = 0; y < box.Height; ++y)
            list->CopyBufferRegion(src.Get(), UINT64(y)*box.RowPitch, memory, s.linear_offset + y*s.linear_row, box.Width*bpp);
    } else list->CopyTextureRegion(&rows, 0, 0, 0, &tex, nullptr);
    states.use(src.Get(), {}, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    states.use(dst.Get(), {}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    states.flush(list);
    list->SetComputeRootSignature(linear_root_.Get());
    list->SetPipelineState(linear_conversion_.Get());
    list->SetComputeRootShaderResourceView(0, src->GetGPUVirtualAddress());
    list->SetComputeRootShaderResourceView(1, linear_lut_->GetGPUVirtualAddress());
    list->SetComputeRootUnorderedAccessView(2, dst->GetGPUVirtualAddress());
    list->SetComputeRoot32BitConstants(3, 6, constants, 0);
    list->Dispatch((box.Width+7)/8, (box.Height+7)/8, 1);
    states.use(dst.Get(), {}, D3D12_RESOURCE_STATE_COPY_SOURCE);
    states.use(upload ? image : memory, {}, D3D12_RESOURCE_STATE_COPY_DEST);
    states.flush(list);
    if (upload) list->CopyTextureRegion(&tex, 0, 0, 0, &rows, nullptr);
    else for (UINT y = 0; y < box.Height; ++y)
        list->CopyBufferRegion(memory, s.linear_offset + y*s.linear_row, dst.Get(), UINT64(y)*box.RowPitch, box.Width*bpp);
    keep_until_complete(pending, std::move(src));
    keep_until_complete(pending, std::move(dst));
}

void MetalGraphics::sync_linear(ID3D12GraphicsCommandList* list, PendingCommands& pending, Texture& t, bool to_texture, ResourceStates& states) {
    const auto& s = *t.shared;
    auto& b = live(buffers_, "buffer", s.linear_buffer);
    const auto desc = t.resource->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 row_size = 0, total = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_size, &total);
    D3D12_HEAP_PROPERTIES props{};
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    auto* memory = writable(b);
    activate(list, memory, b.activate);
    activate(list, t.resource.Get(), t.shared->activate);
    if (metal_wide_conversion(t.descriptor.format) || metal_compact(t.descriptor.format) || t.descriptor.format == 41)
        return convert_linear(list, pending, t, to_texture, states, memory, footprint, total);
    const auto staging_desc = buffer_desc(total);
    Ptr<ID3D12Resource> staging;
    if (FAILED(device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &staging_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                nullptr, IID_PPV_ARGS(&staging))))
        throw std::runtime_error("Metal linear texture staging");
    D3D12_TEXTURE_COPY_LOCATION texture{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    texture.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION rows_location{staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rows_location.PlacedFootprint = footprint;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {staging.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
    if (to_texture) {
        states.use(memory, {}, D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.flush(list);
        for (UINT y = 0; y < rows; ++y)
            list->CopyBufferRegion(staging.Get(), footprint.Offset + UINT64(y) * footprint.Footprint.RowPitch, memory,
                                   s.linear_offset + UINT64(y) * s.linear_row, row_size);
        list->ResourceBarrier(1, &barrier);
        states.use(t.resource.Get(), {}, D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
        list->CopyTextureRegion(&texture, 0, 0, 0, &rows_location, nullptr);
    } else {
        states.use(t.resource.Get(), {}, D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.flush(list);
        list->CopyTextureRegion(&rows_location, 0, 0, 0, &texture, nullptr);
        list->ResourceBarrier(1, &barrier);
        states.use(memory, {}, D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
        for (UINT y = 0; y < rows; ++y)
            list->CopyBufferRegion(memory, s.linear_offset + UINT64(y) * s.linear_row, staging.Get(),
                                   footprint.Offset + UINT64(y) * footprint.Footprint.RowPitch, row_size);
    }
    keep_until_complete(pending, std::move(staging));
}

// For the CPU's own copies of the texture.
void MetalGraphics::sync_linear_now(Texture& t, bool to_texture) {
    auto commands = new_commands();
    ResourceStates states(&commands->commands.touched);
    sync_linear(commands->commands.list.Get(), *commands, t, to_texture, states);
    states.finish(commands->commands.list.Get());
    commands->commands.command.name = "linear sync";
    if (linear_) throw std::logic_error("previous linear Metal submission failed");
    linear_ = std::move(commands);
    submit_list(linear_->commands, read_queue_.Get());
    linear_->commands.wait();
    linear_.reset();
}

void MetalGraphics::set_drawable_space(uint64_t texture, uint64_t flags) {
    auto& t = live(textures_, "texture", texture);
    if (!metal_wide_conversion(t.descriptor.format) || flags > 3)
        throw std::invalid_argument("Metal wide drawable space");
    t.shared->presentation = uint8_t(4 | flags);
}

void MetalGraphics::wrote_xr(std::vector<XRWrite>& writes, Texture& t, UINT mip) {
    if (!metal_xr(t.descriptor.format) || t.descriptor.samples > 1) return;
    XRWrite w{t.resource.Get(), t.descriptor.format, t.first_level + mip, t.first_slice, t.target.levels ? t.target.slices : 1};
    if (std::find(writes.begin(), writes.end(), w) == writes.end()) writes.push_back(w);
}

// Render and UAV storage is FP16 so filtering and blending see linear
// light. Round a completed write to the XR lattice before the next consumer,
// including GPU-only consumers. Use the CPU codebook for all 65536 half
// patterns, so values at either side of a threshold agree with getBytes.
void MetalGraphics::initialize_xr(bool multisample) {
    auto& signature = multisample ? xr_ms_root_ : xr_root_;
    if (!signature) {
        D3D12_DESCRIPTOR_RANGE range{multisample ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
                                     1, multisample ? 1u : 0u, 0, 0};
        D3D12_ROOT_PARAMETER args[3]{};
        args[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        args[0].DescriptorTable = {1, &range};
        args[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        args[1].Descriptor = {0, 0};
        args[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        args[2].Constants = {0, 0, 5};
        D3D12_ROOT_SIGNATURE_DESC root{3, args};
        Ptr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "Serialize XR root");
        check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature)), "Create XR root");
    }
    if (!xr_lut_) {
        // Low/high halves: linear and sRGB. The second word is the
        // independent UNORM8 alpha codebook of a two-plane surface.
        auto lut = transfer_buffer(device_.Get(), 65536*8, true);
        const auto& plain = xr_codes(false);
        const auto& curved = xr_codes(true);
        D3D12_RANGE none{};
        void* data;
        check(lut->Map(0, &none, &data), "Map XR codebook");
        auto* words = static_cast<uint32_t*>(data);
        for (UINT i = 0; i < 65536; ++i) {
            words[2*i] = xr_half<false>(plain.color[i]) | (uint32_t(xr_srgb_half(curved.color[i])) << 16);
            words[2*i+1] = xr_half<true>(plain.alpha[i]);
        }
        lut->Unmap(0, nullptr);
        xr_lut_ = std::move(lut);
    }
}

// The same codebook and rounding apply to UAVs and individual MSAA samples.
static constexpr char xr_shader[] = R"(
        ByteAddressBuffer lut : register(t0);
        cbuffer Params : register(b0) { uint3 extent; uint shift; uint alphaMode; };
        float color(uint n) { return f16tof32((lut.Load(n*8) >> shift) & 65535); }
        float4 rounded(float4 value) {
            uint4 c = f32tof16(value) & 65535;
            float a = alphaMode == 2 ? 1 : f16tof32(lut.Load(8*c.a + 4*(alphaMode & 1)) & 65535);
            return float4(color(c.r), color(c.g), color(c.b), a);
        }
        #if DIM == 0
        Texture2DMS<float4> samples : register(t1);
        float4 vertex(uint i : SV_VertexID) : SV_Position {
            return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1);
        }
        float4 pixel(float4 pos : SV_Position, uint i : SV_SampleIndex) : SV_Target {
            return rounded(samples.Load(int2(pos.xy), i));
        }
        #else
        #if DIM == 1
        RWTexture1DArray<float4> image : register(u0);
        #define AT p.xz
        #elif DIM == 2
        RWTexture2DArray<float4> image : register(u0);
        #define AT p
        #else
        RWTexture3D<float4> image : register(u0);
        #define AT p
        #endif
        [numthreads(8,8,1)]
        void quantize(uint3 p : SV_DispatchThreadID) {
            if (any(p >= extent)) return;
            image[AT] = rounded(image[AT]);
        }
        #endif
    )";

// A multisample resource cannot have a UAV. Snapshot the samples like
// framebuffer fetch, then shade once per sample before blending or resolve.
void MetalGraphics::finish_xr_samples(ID3D12GraphicsCommandList* list, PendingCommands& pending,
                                      ResourceStates& states, Texture& t) {
    if (pending.counting) throw std::invalid_argument("Metal multisample XR draw inside visibility query");
    initialize_xr(true);
    const auto d = t.resource->GetDesc();
    auto& pipeline = xr_ms_pipelines_[d.SampleDesc.Count == 4];
    if (!pipeline) {
        Ptr<ID3DBlob> vs, ps, errors;
        const D3D_SHADER_MACRO macros[]{{"DIM","0"}, {nullptr,nullptr}};
        check(D3DCompile(xr_shader, sizeof(xr_shader)-1, nullptr, macros, nullptr, "vertex", "vs_5_0",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &errors), "XR sample vertex shader");
        check(D3DCompile(xr_shader, sizeof(xr_shader)-1, nullptr, macros, nullptr, "pixel", "ps_5_0",
                         D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &errors), "XR sample pixel shader");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
        state.pRootSignature = xr_ms_root_.Get();
        state.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        state.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        state.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        state.SampleMask = UINT_MAX;
        state.SampleDesc = d.SampleDesc;
        state.NumRenderTargets = 1;
        state.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        state.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        check(device_->CreateGraphicsPipelineState(&state, IID_PPV_ARGS(&pipeline)), "XR sample pipeline");
    }
    auto& pages = pending.tables;
    pages.fetched.clear();
    const D3D12_RECT area{0, 0, LONG(d.Width), LONG(d.Height)};
    const auto source = fetch_attachment(list, pending, t, area, states);
    D3D12_DESCRIPTOR_HEAP_DESC spec{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    Ptr<ID3D12DescriptorHeap> heap, rtv;
    check(device_->CreateDescriptorHeap(&spec, IID_PPV_ARGS(&heap)), "XR sample view");
    device_->CopyDescriptorsSimple(1, heap->GetCPUDescriptorHandleForHeapStart(),
                                   source->GetCPUDescriptorHandleForHeapStart(), spec.Type);
    pages.bound[0] = pages.bound[1] = nullptr;
    list->SetDescriptorHeaps(1, heap.GetAddressOf());
    list->SetGraphicsRootSignature(xr_ms_root_.Get());
    list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootShaderResourceView(1, xr_lut_->GetGPUVirtualAddress());
    const auto f = t.descriptor.format;
    const UINT constants[] = {0,0,0, metal_xr_srgb(f) ? 16u : 0u, metal_alpha_one(f) ? 2u : metal_xr_dual(f) ? 1u : 0u};
    list->SetGraphicsRoot32BitConstants(2, 5, constants, 0);
    list->SetPipelineState(pipeline.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT viewport{0, 0, float(d.Width), float(d.Height), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &area);
    auto target = render_view(t);
    if (t.descriptor.array_length > 1) {
        spec = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        check(device_->CreateDescriptorHeap(&spec, IID_PPV_ARGS(&rtv)), "XR sample slice");
        target = rtv->GetCPUDescriptorHandleForHeapStart();
    }
    for (UINT i = 0; i < t.descriptor.array_length; ++i) {
        const UINT slice = t.first_slice + i;
        if (i) {
            states.use(t.resource.Get(), {0,1,slice,1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
            states.use(t.fetch.Get(), {}, D3D12_RESOURCE_STATE_COPY_DEST);
            states.flush(list);
            D3D12_TEXTURE_COPY_LOCATION from{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            from.SubresourceIndex = slice;
            D3D12_TEXTURE_COPY_LOCATION to{t.fetch.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
        if (rtv) {
            D3D12_RENDER_TARGET_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
            view.Texture2DMSArray = {slice, 1};
            device_->CreateRenderTargetView(t.resource.Get(), &view, target);
        }
        states.use(t.fetch.Get(), {}, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        states.use(t.resource.Get(), {0,1,slice,1}, D3D12_RESOURCE_STATE_RENDER_TARGET);
        states.flush(list);
        list->OMSetRenderTargets(1, &target, FALSE, nullptr);
        list->DrawInstanced(3, 1, 0, 0);
    }
    pages.compute.push_back(std::move(heap));
    pages.fetched.clear();
}

void MetalGraphics::finish_xr(ID3D12GraphicsCommandList* list, DescriptorTables& pages, ResourceStates& states,
                              std::span<const XRWrite> writes) {
    initialize_xr(false);
    D3D12_DESCRIPTOR_HEAP_DESC spec{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(writes.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    Ptr<ID3D12DescriptorHeap> heap;
    check(device_->CreateDescriptorHeap(&spec, IID_PPV_ARGS(&heap)), "XR write views");
    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
    pages.bound[0] = pages.bound[1] = nullptr;
    list->SetDescriptorHeaps(1, heap.GetAddressOf());
    list->SetComputeRootSignature(xr_root_.Get());
    list->SetComputeRootShaderResourceView(1, xr_lut_->GetGPUVirtualAddress());
    for (const auto& [resource, f, level, slice, slices] : writes) {
        const auto d = resource->GetDesc();
        const unsigned dim = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 3 :
                             d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? 1 : 2;
        auto& pipeline = xr_pipelines_[dim-1];
        if (!pipeline) {
            const D3D_SHADER_MACRO macros[]{{"DIM",dim == 1 ? "1" : dim == 2 ? "2" : "3"}, {nullptr,nullptr}};
            Ptr<ID3DBlob> cs, errors;
            check(D3DCompile(xr_shader, sizeof(xr_shader)-1, nullptr, macros, nullptr, "quantize", "cs_5_1",
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &errors), "XR quantize shader");
            D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
            state.pRootSignature = xr_root_.Get();
            state.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            check(device_->CreateComputePipelineState(&state, IID_PPV_ARGS(&pipeline)), "XR quantize pipeline");
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        const UINT depth = dim == 3 ? std::max(1u, UINT(d.DepthOrArraySize) >> level) : slices;
        if (dim == 1) {
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            view.Texture1DArray = {level, slice, slices};
        } else if (dim == 2) {
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            view.Texture2DArray = {level, slice, slices, 0};
        } else {
            view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            view.Texture3D = {level, 0, depth};
        }
        device_->CreateUnorderedAccessView(resource, nullptr, &view, cpu);
        states.use(resource, {level, 1, slice, slices}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        states.flush(list);
        const UINT constants[] = {std::max(1u, UINT(d.Width >> level)), std::max(1u, d.Height >> level), depth,
                                  metal_xr_srgb(f) ? 16u : 0u, metal_alpha_one(f) ? 2u : metal_xr_dual(f) ? 1u : 0u};
        list->SetPipelineState(pipeline.Get());
        list->SetComputeRootDescriptorTable(0, gpu);
        list->SetComputeRoot32BitConstants(2, 5, constants, 0);
        list->Dispatch((constants[0]+7)/8, (constants[1]+7)/8, depth);
        gpu.ptr += descriptor_step_[0];
        cpu.ptr += descriptor_step_[0];
    }
    pages.compute.push_back(std::move(heap));
    // An ordered framebuffer fetch writes an independent, unrounded copy.
    // Even a UAV barrier cannot update its contents after this dispatch.
    pages.fetched.clear();
}

void MetalGraphics::finish_xr_pass(ID3D12GraphicsCommandList* list, PendingCommands& pending, ResourceStates& states, XRPass& open) {
    static const bool trace = std::getenv("IPA_METAL_TRACE") != nullptr;
    if (trace) std::fprintf(stderr, "[metal] XR rounding of %zu attachments, %zu multisample\n", open.writes.size(), open.samples.size());
    // Another texture may have replaced these handles only after the list.
    auto writes = std::exchange(open.writes, {});
    auto samples = std::exchange(open.samples, {});
    if (!writes.empty()) finish_xr(list, pending.tables, states, writes);
    for (const auto id : samples) finish_xr_samples(list, pending, states, live(textures_, "texture", id));
}

static constexpr uint64_t metal_blit_depth_from_depth_stencil = 1;
static constexpr uint64_t metal_blit_stencil_from_depth_stencil = 2;

// A packed linear texture has no IOSurface writer. Publish its packed rows
// before another queue snapshots guest bytes, even via another buffer
// handle. Complete waits unlocked, but consumes downloads under this lock.
void MetalGraphics::settle_wide_downloads(GuestMemory& mem) {
    auto& p = *pending_.at(wide_download_ticket_);
    p.commands.wait();
    std::erase_if(p.downloads, [&](const PendingCommands::Download& d) {
        if (!d.format) return false;
        d.finish(mem);
        return true;
    });
    wide_download_ticket_ = 0;
}

uint64_t MetalGraphics::schedule(uint64_t queue, std::span<const IPAMetalCommand> packets, GuestMemory& mem, MetalLock* lock) {
    // Before acquiring any packet references or submitting a partial list.
    if (lock) used_queue(queue, lock);
    if (wide_download_ticket_) settle_wide_downloads(mem);
    std::vector<uint64_t> cold;
    size_t start = 0;
    double started = 0;
    std::vector<std::wstring> groups;
    std::set<uint64_t> written; // buffers whose bytes in guest memory are older than the GPU's
    for (size_t i=0; i<packets.size(); ++i) {
        const auto& cmd = packets[i];
        if (cmd.kind == IPAMetalCopyBuffer || cmd.kind == IPAMetalFillBuffer) written.insert(cmd.copy.destination);
        if (cmd.kind == IPAMetalDispatchCall) {
            const auto dispatch = mem.load<IPAMetalDispatch>(cmd.draw_address);
            if (!dispatch) throw std::invalid_argument("unreadable Metal compute dispatch");
            for (auto handle : written_by(*dispatch, mem, lock && !start ? &cold : nullptr)) written.insert(handle);
        }
        if (cmd.kind != IPAMetalBufferToTexture && cmd.kind != IPAMetalTextureToBuffer) continue;
        if (copy_stays_on_gpu(cmd.texture_copy) ||
            (cmd.kind == IPAMetalBufferToTexture && live(buffers_, "buffer", cmd.texture_copy.buffer).shared_address && !written.contains(cmd.texture_copy.buffer))) {
            if (cmd.kind == IPAMetalTextureToBuffer) written.insert(cmd.texture_copy.buffer);
            continue; // part of the command list
        }
        if (!cold.empty()) break; // no unlock after the first CPU-mediated blit or partial submission
        if (i != start) {
            const auto part = complete(schedule_buffers(queue, packets.subspan(start,i-start), mem, groups) & ~IPAMetalTicketWritesShared, mem);
            if (!started) started = part.start;
        }
        if (cmd.kind == IPAMetalTextureToBuffer &&
            (cmd.texture_copy.options == metal_blit_depth_from_depth_stencil ||
             cmd.texture_copy.options == metal_blit_stencil_from_depth_stencil ||
             (!cmd.texture_copy.options && live(textures_, "texture", cmd.texture_copy.texture).descriptor.format == 253))) {
            const auto part = copy_depth_stencil_to_buffer(queue,cmd.texture_copy,mem,groups);
            if (!started) started = part.start;
            start = i+1;
            written.clear();
            continue;
        }
        flush_uploads();
        for (const auto& group : groups) PIXBeginEvent(read_queue_.Get(), PIX_COLOR_DEFAULT, group.c_str());
        try {
            auto& texture = live(textures_, "texture", cmd.texture_copy.texture);
            // The rows of a texture over a private buffer: in before the copy,
            // out after one that writes the texture.
            if (texture.shared->linear_buffer) sync_linear_now(texture, true);
            // This CPU-mediated blit bypasses schedule_buffers. Apply the same
            // IOSurface coherency boundary, preserving texels outside the copy.
            if (texture.shared->address) transfer_pixels(texture, surface_region(texture), mem, true, {}, nullptr);
            buffer_texture_copy(cmd.texture_copy,cmd.kind == IPAMetalBufferToTexture,mem);
            if (texture.shared->address && cmd.kind == IPAMetalBufferToTexture)
                transfer_pixels(texture, surface_region(texture), mem, false, {}, nullptr);
            if (texture.shared->linear_buffer && cmd.kind == IPAMetalBufferToTexture) sync_linear_now(texture, false);
        } catch (...) {
            for (size_t n = groups.size(); n; --n) PIXEndEvent(read_queue_.Get());
            throw;
        }
        for (size_t n = groups.size(); n; --n) PIXEndEvent(read_queue_.Get());
        start = i+1;
        written.clear();
    }
    if (!cold.empty()) {
        // No queue, list or resource state has been touched yet. Re-scan
        // under the lock: even argument-buffer contents could have changed.
        // Pass no lock to bound the retry to one, including on mutable input.
        for (auto id : cold) prepare_compute(id, lock);
        return schedule(queue, packets, mem);
    }
    // Even a blit-only/empty suffix gets a real queue fence. Prior CPU-mediated
    // texture transfers complete before this scheduling point.
    const auto ticket = schedule_buffers(queue, packets.subspan(start), mem, groups);
    live(pending_, "command list", ticket & ~IPAMetalTicketWritesShared)->started = started;
    return ticket;
}


MetalGraphics::GpuTimes MetalGraphics::copy_depth_stencil_to_buffer(uint64_t queue, const IPAMetalBufferTextureCopy& copy,
                                                                    GuestMemory& mem, std::vector<std::wstring>& groups) {
    const auto& source = live(textures_, "texture", copy.texture);
    auto& buffer = live(buffers_, "buffer", copy.buffer);
    const bool shared = buffer.shared_address != 0;
    const bool stencil = copy.options != metal_blit_depth_from_depth_stencil;
    const auto& r = copy.region;
    const auto desc = source.resource->GetDesc();
    const auto& info = source.descriptor;
    // Component copies of ordinary D32F/S8 have to cover a whole physical subresource.
    if ((info.format != 260 && !(stencil && info.format == 253)) || (info.type != 2 && info.type != 3) || source.plane || source.shared->address ||
        source.shared->linear_buffer || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.Format != DXGI_FORMAT_R32G8X24_TYPELESS || desc.SampleDesc.Count != 1 ||
        !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
        source.first_level >= desc.MipLevels || r.level >= info.levels || r.level >= desc.MipLevels - source.first_level ||
        source.first_slice >= desc.DepthOrArraySize || r.slice >= info.array_length || r.slice >= desc.DepthOrArraySize - source.first_slice ||
        r.x || r.y || r.z || r.depth != 1)
        throw std::invalid_argument("Metal depth/stencil-option blit requires a single-sample D32Float/S8 subresource");
    if (!shared) {
        D3D12_HEAP_PROPERTIES properties{};
        D3D12_HEAP_FLAGS flags{};
        if (!buffer.resource || buffer.placement || buffer.mapped ||
            FAILED(buffer.resource->GetHeapProperties(&properties,&flags)) || properties.Type != D3D12_HEAP_TYPE_DEFAULT)
            throw std::invalid_argument("Metal depth/stencil-option blit requires an ordinary private or shared buffer");
    }
    const UINT level = source.first_level + r.level;
    if (r.width != std::max<UINT64>(1,desc.Width >> level) || r.height != std::max<UINT>(1,desc.Height >> level))
        throw std::invalid_argument("Metal depth-option blit requires a whole mip rectangle");
    const uint64_t element_bytes = stencil ? 1 : 4;
    const uint64_t row_bytes = uint64_t(r.width) * element_bytes, pitch = r.row_stride;
    if (pitch < row_bytes || pitch % element_bytes || copy.offset % element_bytes ||
        (r.height > 1 && pitch > (UINT64_MAX-row_bytes)/(r.height-1)))
        throw std::invalid_argument("Metal depth-option blit bytesPerRow or offset");
    const uint64_t length = (r.height-1)*pitch + row_bytes;
    if (copy.offset > buffer.length || length > buffer.length-copy.offset)
        throw std::invalid_argument("Metal depth-option blit exceeds destination buffer");
    if (shared && (copy.offset > UINT64_MAX-buffer.shared_address ||
                   !mem.check(buffer.shared_address+copy.offset,length,kProtWrite)))
        throw std::invalid_argument("Metal depth/stencil-option blit exceeds shared destination mapping");

    // Both private component paths use DEFAULT staging. With the staging
    // copy completed in the list, write just the logical rows to the target.
    const auto make_gpu_staging = [&](UINT64 bytes) {
        Ptr<ID3D12Resource> staging;
        const auto properties = heap(D3D12_HEAP_TYPE_DEFAULT);
        const auto staging_desc = buffer_desc(bytes);
        check(device_->CreateCommittedResource(&properties,D3D12_HEAP_FLAG_NONE,&staging_desc,
            D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&staging)), "Metal private plane blit staging");
        return staging;
    };
    const auto record_private_rows = [&](Submission& commands, ID3D12Resource* staging,
                                         const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout, UINT rows) {
        activate(commands.list.Get(),buffer.resource.Get(),buffer.activate);
        commands.transition(staging,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COPY_SOURCE);
        commands.transition(buffer.resource.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT y=0;y<rows;++y)
            commands.list->CopyBufferRegion(buffer.resource.Get(),copy.offset+uint64_t(y)*pitch,
                staging,layout.Offset+uint64_t(y)*layout.Footprint.RowPitch,row_bytes);
        commands.transition(buffer.resource.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
        commands.transition(staging,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
    };

    if (stencil) {
        D3D12_FEATURE_DATA_FORMAT_INFO plane_info{desc.Format,0};
        if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO,&plane_info,sizeof plane_info)) || plane_info.PlaneCount != 2)
            throw std::invalid_argument("Metal stencil-option blit requires a two-plane footprint");
        constexpr UINT stencil_plane = 1;
        const UINT subresource = level + (source.first_slice+r.slice)*desc.MipLevels +
            stencil_plane*desc.MipLevels*desc.DepthOrArraySize;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT rows = 0;
        UINT64 row_size = 0, total = 0;
        device_->GetCopyableFootprints(&desc,subresource,1,0,&layout,&rows,&row_size,&total);
        const auto& fp = layout.Footprint;
        // Use the native plane as one byte per element only if its queried
        // layout proves it; never infer bytes from packed depth/stencil data.
        if ((fp.Format != DXGI_FORMAT_R8_TYPELESS && fp.Format != DXGI_FORMAT_R8_UINT) ||
            fp.Width != r.width || fp.Height != r.height || fp.Depth != 1 || rows != r.height ||
            row_size != row_bytes || fp.RowPitch < row_bytes || fp.RowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT ||
            layout.Offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || total == UINT64_MAX ||
            layout.Offset > total || uint64_t(r.height-1)*fp.RowPitch+row_bytes > total-layout.Offset)
            throw std::invalid_argument("Metal stencil-option blit lacks a native R8 stencil footprint");
        auto staging = shared ? transfer_buffer(device_.Get(),total,false) : make_gpu_staging(total);
        auto* direct = used_queue(queue);
        // Like schedule_buffers: retain caller-queue order and honor CPU
        // uploads already issued on another queue.
        flush_uploads(direct);
        for (const auto upload : upload_tickets_) {
            auto& pending = live(pending_, "command list", upload)->commands;
            check(gpu::depend(direct, pending.fence.Get(),pending.target(), "Wait for stencil blit uploads"), "Wait for stencil blit uploads");
        }
        auto pending = new_commands();
        pending->memory = &mem;
        pending->queue = direct;
        pending->temporaries.push_back(staging);
        pending->stamp(0,device_.Get());
        auto& commands = pending->commands;
        for (const auto& group : groups) PIXBeginEvent(commands.list.Get(),PIX_COLOR_DEFAULT,group.c_str());
        activate(commands.list.Get(),source.resource.Get(),source.shared->activate);
        commands.transition(source.resource.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE,subresource);
        if (!shared) commands.transition(staging.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION from{source.resource.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = subresource;
        D3D12_TEXTURE_COPY_LOCATION to{staging.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = layout;
        commands.list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        commands.transition(source.resource.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON,subresource);
        if (!shared) record_private_rows(commands,staging.Get(),layout,rows);
        for (size_t n=groups.size(); n; --n) PIXEndEvent(commands.list.Get());
        pending->stamp(1,device_.Get());
        const auto ticket = next_handle_++;
        commands.command = {"stencil blit", direct, commands.list.Get(), ticket, queue};
        pending_.emplace(ticket,std::move(pending));
        submit_list(commands, direct);
        const auto times = complete(ticket,mem);
        if (!shared) return times;

        void* mapped = nullptr;
        const D3D12_RANGE range{SIZE_T(layout.Offset),SIZE_T(total)}, not_written{};
        check(staging->Map(0,&range,&mapped),"Map Metal stencil blit readback");
        try {
            const auto addr = buffer.shared_address+copy.offset;
            const auto* bytes = static_cast<const uint8_t*>(mapped)+layout.Offset;
            for (UINT y=0;y<rows;++y)
                if (!mem.write(addr+uint64_t(y)*pitch,bytes+uint64_t(y)*fp.RowPitch,row_bytes))
                    throw std::invalid_argument("Metal stencil-option shared row became inaccessible");
        } catch (...) {
            staging->Unmap(0,&not_written);
            throw;
        }
        staging->Unmap(0,&not_written);
        return times;
    }

    // Do not derive a packed depth/stencil byte stride from a driver-specific
    // footprint. Reuse the depth-plane copy, then read a plain D32F texture.
    const auto scratch = create_texture({2,252,r.width,r.height,1,1,1,1,4});
    if (!scratch) throw std::runtime_error("Metal depth-option blit scratch allocation");
    GpuTimes times;
    try {
        IPAMetalCommand plane{};
        plane.kind = IPAMetalCopyDepthPlane;
        plane.image_copy.source = copy.texture;
        plane.image_copy.destination = scratch;
        plane.image_copy.source_level = r.level;
        plane.image_copy.source_slice = r.slice;
        // Queue the copy behind preceding potentially asynchronous draws on
        // this queue. Read the plain scratch only after that queue's fence.
        const auto ticket = schedule_buffers(queue,{&plane,1},mem,groups);
        times = complete(ticket & ~IPAMetalTicketWritesShared, mem);
        if (shared) {
            transfer(scratch,{0,0,0,r.width,r.height,1,0,0,buffer.shared_address+copy.offset,pitch,0},mem,false);
        } else {
            const auto& depth = live(textures_, "texture", scratch);
            const auto plain = depth.resource->GetDesc();
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
            UINT rows = 0;
            UINT64 bytes = 0, native_row_bytes = 0;
            device_->GetCopyableFootprints(&plain,0,1,0,&layout,&rows,&native_row_bytes,&bytes);
            if (bytes == UINT64_MAX || !bytes || rows != r.height || native_row_bytes != row_bytes ||
                layout.Footprint.RowPitch < row_bytes)
                throw std::invalid_argument("Metal private depth blit footprint");

            auto staging = make_gpu_staging(bytes);
            Submission commands(device_.Get());
            commands.transition(depth.resource.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands.transition(staging.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION from{depth.resource.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION to{staging.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            to.PlacedFootprint = layout;
            commands.list->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            record_private_rows(commands,staging.Get(),layout,rows);
            commands.transition(depth.resource.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
            commands.staging = staging;
            commands.command.name = "depth copy";
            submit_list(commands, used_queue(queue), true);
        }
    } catch (const GpuCancelled&) { throw; }
    catch (...) {
        if (!submission_failed_ && !linear_) release(scratch);
        throw;
    }
    release(scratch);
    return times;
}

// PowerVR SDK TwiddleUV: Y occupies the low bit of each Morton pair, then
// the wider dimension supplies the remaining high bits.
static unsigned pvrtc_word(unsigned x, unsigned y, unsigned cols, unsigned rows) {
    unsigned code = 0, bit = 0;
    while ((1u << bit) < std::min(cols, rows)) {
        code |= ((y>>bit)&1u) << (2*bit);
        code |= ((x>>bit)&1u) << (2*bit+1);
        ++bit;
    }
    return code | (((cols > rows ? x : y) >> bit) << (2*bit));
}

void MetalGraphics::buffer_texture_copy(const IPAMetalBufferTextureCopy& c, bool upload, GuestMemory& mem, PendingCommands* into) {
    auto& t = live(textures_, "texture", c.texture);
    auto& b = live(buffers_, "buffer", c.buffer);
    auto r = c.region;
    r.level += t.first_level;
    r.slice += t.first_slice;
    clip_to_level(t, r.level, r.x, r.y, r.width, r.height);
    auto desc = t.resource->GetDesc();
    if (r.level >= desc.MipLevels || !r.width || !r.height || !r.depth ||
        r.width > desc.Width || r.height > desc.Height ||
        r.depth > (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1))
        throw std::invalid_argument("Metal buffer/texture blit dimensions");
    uint32_t format = t.descriptor.format;
    if (metal_xr_dual(format))
        throw std::invalid_argument("Metal buffer copy requires a single plane, format " + std::to_string(format));
    bool pvrtc = format >= 160 && format <= 167;
    const auto astc = astc_format(format);
    if (c.options && (c.options != 4 || !pvrtc))
        throw std::invalid_argument("MTLBlitOption " + std::to_string(c.options));
    uint64_t bytes_per_row;
    unsigned rows, cols = 0;
    if (pvrtc) {
        bool two_bpp = format == 160 || format == 161 || format == 164 || format == 165;
        cols = std::max(2u,r.width/(two_bpp ? 8 : 4));
        rows = std::max(2u,r.height/4);
        bytes_per_row = size_t(cols)*8;
    } else if (metal_compact(format) || metal_xr(format)) {
        rows = r.height;
        bytes_per_row = uint64_t(r.width) * (metal_xr(format) ? (metal_xr_64(format) ? 8 : 4) : compact_bytes(format));
    } else if (const auto etc = etc_format(format)) {
        rows = (r.height + 3) / 4;
        bytes_per_row = uint64_t((r.width + 3) / 4) * etc->block_bytes;
    } else if (astc) {
        rows = (r.height + astc->height - 1) / astc->height;
        bytes_per_row = (r.width + astc->width - 1) / astc->width * 16ull;
    } else {
        auto region_desc = desc;
        region_desc.Width = r.width;
        region_desc.Height = r.height;
        region_desc.DepthOrArraySize = UINT16(r.depth);
        region_desc.MipLevels = 1;
        region_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        UINT64 total;
        device_->GetCopyableFootprints(&region_desc,0,1,0,nullptr,&rows,&bytes_per_row,&total);
        if (total == UINT64_MAX || !bytes_per_row || !rows) throw std::invalid_argument("Metal buffer/texture footprint");
    }
    const uint64_t pitch = r.row_stride ? r.row_stride : bytes_per_row;
    if (pitch < bytes_per_row || (rows > 1 && pitch > (UINT64_MAX-bytes_per_row)/(rows-1)))
        throw std::invalid_argument("Metal buffer/texture bytesPerRow");
    uint64_t length = (rows-1)*pitch + bytes_per_row;
    if (r.depth > 1) {
        if (r.image_stride < length || r.image_stride > (UINT64_MAX-length)/(r.depth-1))
            throw std::invalid_argument("Metal buffer/texture bytesPerImage");
        length += (r.depth-1)*r.image_stride;
    }
    if (c.offset > b.length || length > b.length-c.offset) throw std::invalid_argument("Metal buffer/texture copy exceeds buffer");
    if (into && b.shared_address && !pvrtc) {
        r.row_stride = pitch;
        r.bytes = b.shared_address + c.offset;
        return transfer_data(t, r, mem, true, {}, into, b.pages.get());
    }
    std::vector<uint8_t> data(length);
    // Snapshot only the copied span. For readback blits preserve caller-owned
    // row/image padding and restore it with the pixel bytes after the fence.
    if (b.shared_address) {
        if (!mem.device_read(b.pages.get(),b.shared_address+c.offset,data.data(),data.size())) throw std::invalid_argument("Metal blit shared bytes");
    } else {
        auto stage = transfer_buffer(device_.Get(),length,false);
        Submission cmd(device_.Get());
        activate(cmd.list.Get(), b.resource.Get(), b.activate);
        cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd.list->CopyBufferRegion(stage.Get(),0,b.resource.Get(),c.offset,length);
        cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        cmd.staging = stage;
        cmd.command.name = "blit source";
        submit_list(cmd, read_queue_.Get(), true);
        void* mapped;
        D3D12_RANGE range{0,size_t(length)}, none{};
        check(stage->Map(0,&range,&mapped),"Map Metal blit source");
        std::memcpy(data.data(),mapped,data.size());
        stage->Unmap(0,&none);
    }
    if (pvrtc) {
        if (r.width != std::max(1u,UINT(desc.Width) >> r.level) || r.height != std::max(1u,desc.Height >> r.level))
            throw std::invalid_argument("PVRTC blit requires a whole mip");
        std::vector<uint8_t> twiddled(size_t(cols)*rows*8);
        r.row_stride = 0;
        auto reorder = [&] {
            for (unsigned y=0; y<rows; ++y) for (unsigned x=0; x<cols; ++x) {
                auto* linear = data.data()+y*pitch+x*8;
                auto* word = twiddled.data()+size_t(c.options ? pvrtc_word(x,y,cols,rows) : y*cols+x)*8;
                if (upload) std::memcpy(word,linear,8); else std::memcpy(linear,word,8);
            }
        };
        if (upload) reorder();
        transfer_data(t,r,mem,upload,twiddled,into);
        if (!upload) reorder();
    } else {
        r.row_stride = pitch;
        transfer_data(t,r,mem,upload,data,into);
    }
    if (upload) return;
    if (b.shared_address) {
        if (!mem.device_write(b.pages.get(),b.shared_address+c.offset,data.data(),length)) throw std::invalid_argument("Metal blit destination bytes");
        return;
    }
    auto stage = transfer_buffer(device_.Get(), length, true);
    D3D12_RANGE none{};
    void* mapped;
    check(stage->Map(0,&none,&mapped),"Map Metal blit destination upload");
    std::memcpy(mapped,data.data(),length);
    stage->Unmap(0,nullptr);
    Submission cmd(device_.Get());
    activate(cmd.list.Get(), b.resource.Get(), b.activate);
    cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
    cmd.list->CopyBufferRegion(b.resource.Get(),c.offset,stage.Get(),0,length);
    cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    cmd.staging = stage;
    cmd.command.name = "blit destination";
    submit_list(cmd, read_queue_.Get(), true);
}

std::unique_ptr<MetalGraphics::PendingCommands> MetalGraphics::new_commands() {
    if (spare_commands_.empty()) return std::make_unique<PendingCommands>(device_.Get());
    auto pending = std::move(spare_commands_.back());
    spare_commands_.pop_back();
    return pending;
}

MetalGraphics::PendingCommands& MetalGraphics::uploads() {
    if (open_uploads_ && live(pending_, "command list", open_uploads_)->uploads.total() > 64ull << 20) flush_uploads();
    if (!open_uploads_) {
        // Memory of finished lists first. A loading screen must not collect more than a few.
        while (upload_tickets_.size() >= 4) {
            live(pending_, "command list", upload_tickets_.front())->commands.wait();
            recycle_uploads();
        }
        recycle_uploads();
        auto pending = new_commands();
        open_uploads_ = next_handle_++;
        pending_.emplace(open_uploads_, std::move(pending));
    }
    return *live(pending_, "command list", open_uploads_);
}

void MetalGraphics::recycle_uploads(ReleaseBatch* ready) {
    while (!upload_tickets_.empty()) {
        const auto ticket = upload_tickets_.front();
        const auto& commands = live(pending_, "command list", ticket)->commands;
        if (Submission::completed_value(commands.fence.Get()) < commands.target()) return;
        upload_tickets_.erase(upload_tickets_.begin());
        recycle(ticket, ready);
    }
}

void MetalGraphics::flush_uploads(ID3D12CommandQueue* queue) {
    if (!open_uploads_) return;
    const auto ticket = std::exchange(open_uploads_, 0);
    upload_tickets_.push_back(ticket);
    auto& commands = live(pending_, "command list", ticket)->commands;
    commands.command = {"upload", nullptr, nullptr, ticket};
    submit_list(commands, queue ? queue : read_queue_.Get());
}

// A copy that a D3D12 list can do by itself: same texel layout, aligned rows, no bytes for the guest's memory.
bool MetalGraphics::copy_stays_on_gpu(const IPAMetalBufferTextureCopy& c) {
    const auto& t = live(textures_, "texture", c.texture);
    // Called before either the aligned GPU path or the CPU fallback.
    t.require_nonplanar("buffer copy");
    const auto& b = live(buffers_, "buffer", c.buffer);
    const uint32_t format = t.descriptor.format;
    const auto desc = t.resource->GetDesc();
    const auto& r = c.region;
    if (b.shared_address || c.options || metal_compact(format) || metal_wide_conversion(format) ||
        etc_format(format) || astc_format(format) || (format >= 160 && format <= 167) || format == 41 ||
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || t.descriptor.samples != 1 ||
        c.offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT || !r.row_stride || r.row_stride % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)
        return false;
    if (r.depth <= 1 || r.image_stride % r.row_stride == 0) return true;

    // The split volume encoder only needs each image's buffer start to
    // satisfy D3D12 offset alignment, not a multiple of its row pitch.
    // Select it for the ordinary RGBA8 case; preserve all other fallbacks.
    if (format != 70 || t.descriptor.type != 7 || desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) ||
        !b.resource || b.placement || b.mapped || t.shared->address || t.shared->linear_buffer || t.plane ||
        t.first_slice || r.slice || t.first_level >= desc.MipLevels || r.level >= t.descriptor.levels ||
        r.level >= desc.MipLevels - t.first_level || !r.width || !r.height || r.row_stride > UINT32_MAX ||
        r.image_stride % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)
        return false;
    const UINT level = t.first_level + r.level;
    const UINT64 w = std::max<UINT64>(1,desc.Width >> level);
    const UINT h = std::max<UINT>(1,desc.Height >> level), d = std::max<UINT>(1,UINT(desc.DepthOrArraySize) >> level);
    if (r.x > w || r.width > w-r.x || r.y > h || r.height > h-r.y || r.z > d || r.depth > d-r.z)
        return false;
    const auto row_bytes = uint64_t(r.width)*4;
    if (row_bytes > r.row_stride || r.image_stride < r.row_stride*r.height) return false;
    const auto tail = uint64_t(r.height-1)*r.row_stride + row_bytes;
    if (r.image_stride > (UINT64_MAX-tail)/(r.depth-1)) return false;
    const auto span = uint64_t(r.depth-1)*r.image_stride + tail;
    return c.offset <= b.length && span <= b.length-c.offset;
}

void MetalGraphics::copy_buffer_texture(PendingCommands& pending, const IPAMetalBufferTextureCopy& c, bool upload) {
    auto& t = live(textures_, "texture", c.texture);
    auto& b = live(buffers_, "buffer", c.buffer);
    auto r = c.region;
    r.level += t.first_level;
    r.slice += t.first_slice;
    clip_to_level(t, r.level, r.x, r.y, r.width, r.height);
    auto& commands = pending.commands;
    const auto desc = t.resource->GetDesc();
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const UINT w = std::max(1u, UINT(desc.Width) >> r.level), h = std::max(1u, desc.Height >> r.level), d = volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> r.level) : 1u;
    if (r.level >= desc.MipLevels || r.slice >= (volume ? 1 : desc.DepthOrArraySize) || !r.width || !r.height || !r.depth ||
        r.x > w || r.width > w - r.x || r.y > h || r.height > h - r.y || r.z > d || r.depth > d - r.z)
        throw std::invalid_argument("Metal buffer/texture blit dimensions");
    auto region = desc;
    region.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    region.Width = r.width;
    region.Height = r.height;
    region.DepthOrArraySize = UINT16(r.depth);
    region.MipLevels = 1;
    region.Alignment = 0;
    region.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_TEXTURE_COPY_LOCATION texture{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, buffer{b.resource.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    UINT rows;
    UINT64 row_bytes, total;
    device_->GetCopyableFootprints(&region, 0, 1, 0, &buffer.PlacedFootprint, &rows, &row_bytes, &total);
    if (total == UINT64_MAX || !rows || !row_bytes || r.row_stride < row_bytes || r.row_stride > UINT32_MAX)
        throw std::invalid_argument("Metal buffer/texture row or image stride");
    const uint64_t packed_image_bytes = r.row_stride * rows;
    const bool padded_volume = r.depth > 1 && r.image_stride != packed_image_bytes;
    if (padded_volume) {
        // A single D3D12 footprint stacks images at RowPitch*Height. A
        // Metal volume may instead place each image at an aligned gap.
        if (!volume || t.descriptor.format != 70 ||
            (desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) ||
            !b.resource || b.shared_address || b.placement || b.mapped || t.shared->address || t.shared->linear_buffer ||
            r.image_stride < packed_image_bytes || r.image_stride % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT)
            throw std::invalid_argument("Metal buffer/texture padded volume image stride");
        const auto format = buffer.PlacedFootprint.Footprint.Format;
        region.DepthOrArraySize = 1;
        device_->GetCopyableFootprints(&region,0,1,0,&buffer.PlacedFootprint,&rows,&row_bytes,&total);
        const auto& one = buffer.PlacedFootprint.Footprint;
        if (total == UINT64_MAX || one.Format != format || one.Depth != 1 || one.Width != r.width ||
            one.Height != r.height || rows != r.height || row_bytes != uint64_t(r.width)*4)
            throw std::invalid_argument("Metal buffer/texture volume image footprint");
    }
    const uint64_t last_image_bytes = uint64_t(rows-1)*r.row_stride + row_bytes;
    const uint64_t image_stride = padded_volume ? r.image_stride : packed_image_bytes;
    if (r.depth > 1 && image_stride > (UINT64_MAX-last_image_bytes)/(r.depth-1))
        throw std::invalid_argument("Metal buffer/texture volume span");
    const uint64_t length = uint64_t(r.depth-1)*image_stride + last_image_bytes;
    if (c.offset > b.length || length > b.length - c.offset) throw std::invalid_argument("Metal buffer/texture copy exceeds buffer");
    buffer.PlacedFootprint.Offset = c.offset;
    buffer.PlacedFootprint.Footprint.RowPitch = UINT(r.row_stride);
    texture.SubresourceIndex = r.level + r.slice * desc.MipLevels;
    activate(commands.list.Get(), b.resource.Get(), b.activate);
    activate(commands.list.Get(), t.resource.Get(), t.shared->activate);
    const auto from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
    commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COMMON, upload ? to : from, texture.SubresourceIndex);
    commands.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON, upload ? from : to);
    if (padded_volume) {
        const D3D12_BOX image{0,0,0,r.width,r.height,1};
        for (UINT z=0;z<r.depth;++z) {
            buffer.PlacedFootprint.Offset = c.offset + uint64_t(z)*image_stride;
            if (upload) commands.list->CopyTextureRegion(&texture,r.x,r.y,r.z+z,&buffer,&image);
            else {
                const D3D12_BOX slice{r.x,r.y,r.z+z,r.x+r.width,r.y+r.height,r.z+z+1};
                commands.list->CopyTextureRegion(&buffer,0,0,0,&texture,&slice);
            }
        }
        if (measure_submissions) {
            if (upload) ++timings.gpu_padded_volume_uploads;
            else ++timings.gpu_padded_volume_downloads;
        }
    } else {
        const D3D12_BOX in_buffer{0, 0, 0, r.width, r.height, r.depth}, in_texture{r.x, r.y, r.z, r.x + r.width, r.y + r.height, r.z + r.depth};
        if (upload) commands.list->CopyTextureRegion(&texture, r.x, r.y, r.z, &buffer, &in_buffer);
        else commands.list->CopyTextureRegion(&buffer, 0, 0, 0, &texture, &in_texture);
    }
    commands.transition(b.resource.Get(), upload ? from : to, D3D12_RESOURCE_STATE_COMMON);
    commands.transition(t.resource.Get(), upload ? to : from, D3D12_RESOURCE_STATE_COMMON, texture.SubresourceIndex);
}

// The buffer, texture or sampler a binding of a function refers to: the one
// bound at its index, or for a member of an argument buffer the one whose
// handle the client stored in that buffer. 0 when nothing is bound. Used to
// find what a command list writes before it is encoded; encoding reads the
// argument buffer again (argument_handle).
uint64_t MetalGraphics::bound_object(GuestMemory& mem, const IPAMetalStageBindings& b, const MetalShaderBinding& arg) {
    if (arg.argument_buffer < 0) {
        if (arg.kind == MetalShaderBinding::Buffer) return arg.slot < std::size(b.buffers) ? b.buffers[arg.slot].handle : 0;
        if (arg.kind == MetalShaderBinding::Texture) return arg.slot < std::size(b.textures) ? b.textures[arg.slot] : 0;
        if (arg.kind == MetalShaderBinding::Sampler) return arg.slot < std::size(b.samplers) ? b.samplers[arg.slot] : 0;
        return 0;
    }
    if (arg.argument_buffer >= int(std::size(b.buffers))) return 0;
    const auto& holder = b.buffers[arg.argument_buffer];
    if (!holder.handle) return 0;
    const auto& buffer = live(buffers_, "buffer", holder.handle);
    uint64_t stored = 0;
    if (!buffer.shared_address || holder.offset > buffer.length || buffer.length - holder.offset < uint64_t(arg.argument_offset) + 8 ||
        !mem.device_read(buffer.pages.get(), buffer.shared_address + holder.offset + arg.argument_offset, &stored, sizeof stored)) return 0;
    return arg.kind == MetalShaderBinding::Buffer ? stored >> kMetalAddressOffsetBits : stored;
}

std::vector<uint64_t> MetalGraphics::written_by(const IPAMetalDispatch& snapshot, GuestMemory& mem, std::vector<uint64_t>* cold) {
    std::vector<uint64_t> handles;
    const auto& fn = live(functions_, "function", snapshot.function);
    // A zero-sized indirect dispatch can return without needing a PSO.
    if (cold && !snapshot.indirect_buffer && !fn->compute_state && fn->unexecutable.empty())
        cold->push_back(snapshot.function);
    for (const auto& arg : fn->bindings)
        if (arg.kind == MetalShaderBinding::Buffer && arg.writable)
            if (const auto handle = bound_object(mem, snapshot.bindings, arg); handle && buffers_.contains(handle)) handles.push_back(handle);
    return handles;
}

// Sample counts of an earlier command buffer that this one reads through shared
// memory: wait for them and write them now, not when that buffer is retired.
void MetalGraphics::settle_visibility(uint64_t handle, GuestMemory& mem) {
    const auto& b = live(buffers_, "buffer", handle);
    if (!b.shared_address) return; // the queue's order is enough
    for (auto& [ticket, pending] : pending_) {
        if (std::none_of(pending->visible.begin(), pending->visible.end(), [&](const auto& v) { return v.buffer == handle; })) continue;
        gpu::wait(pending->commands.fence.Get(), pending->commands.target(), pending->commands.command);
        for (const auto& d : pending->downloads) {
            if (d.staging != pending->visible_values || d.address < b.shared_address || d.address - b.shared_address >= b.length) continue;
            void* data;
            D3D12_RANGE range{size_t(d.offset), size_t(d.offset + d.length)}, none{};
            check(d.staging->Map(0, &range, &data), "Map visibility results");
            const bool ok = mem.device_write(d.pages.get(), d.address, static_cast<const uint8_t*>(data) + d.offset, size_t(d.length));
            d.staging->Unmap(0, &none);
            if (!ok) throw std::invalid_argument("Metal visibility results destination");
        }
    }
}

// A list that writes a shared buffer copies all of it to its GPU storage first. Another Metal queue may be writing
// other parts of the same buffer: that copy would replace them before they are read back, and a kernel's buffer goes
// back whole, with the old bytes there. One queue does not get here with such a list open (IPAMetalTicketWritesShared).
void MetalGraphics::settle_writes(uint64_t handle, GuestMemory& mem) {
    const auto& b = live(buffers_, "buffer", handle);
    for (auto& [ticket, pending] : pending_) {
        if (std::find(pending->written.begin(), pending->written.end(), handle) == pending->written.end()) continue;
        gpu::wait(pending->commands.fence.Get(), pending->commands.target(), pending->commands.command);
        std::erase_if(pending->downloads, [&](const PendingCommands::Download& d) {
            if (d.address < b.shared_address || d.address - b.shared_address >= b.length) return false;
            d.finish(mem);
            return true;
        });
        std::erase(pending->written, handle);
    }
}

// Scrolling can sample the same large IOSurface tiles on every refresh. A seed
// cannot detect raw CPU stores or another mapping. Compare ALL logical bytes
// against the exact input of the last upload on this queue, after settling
// remote writers. Views share this state, never key it by guest address.
bool MetalGraphics::sample_surface(Texture& t, GuestMemory& mem, PendingCommands& pending, uint64_t queue, bool& captured) {
    auto& s = *t.shared;
    const auto desc = t.resource->GetDesc();
    const size_t width = desc.Width * 4, bytes = width * desc.Height;
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_TYPELESS || (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 ||
        desc.SampleDesc.Count != 1 || t.placement || placed_heaps_.contains(t.resource.Get()) || s.linear_buffer || s.chroma || s.alpha ||
        bytes < (2u << 20) || bytes > (10u << 20) || s.row < width ||
        s.row > (UINT64_MAX - s.address) / desc.Height) return false;
    if (!s.sample_queue) {
        s.sample_queue = queue;
        return false; // don't copy a one-off picture
    }
    if (s.sample_queue != queue) return false;
    if (!s.sampled) {
        // One saved upload does not pay for the copy and the comparisons. A page
        // paints a tile a few times and then keeps it. Try one that goes on
        // changing after that less and less often, up to 15 uses apart.
        if (std::exchange(s.sample_tried, false)) {
            s.sample_misses = s.sample_hits < 2 ? std::min(s.sample_misses + 1, 8u) : 0;
            s.sample_wait = s.sample_misses > 4 ? (1u << (s.sample_misses - 4)) - 1 : 0;
        }
        if (s.sample_wait) {
            --s.sample_wait;
            return false;
        }
    }
    if (!s.sampled_pixels) {
        const auto found = mem.object_at(s.address);
        if (!found || !found->object || !found->object->host_view) return false;
        // Take the place of one no longer in use. More surfaces in turn than
        // places would otherwise push each other out before every use.
        constexpr uint64_t idle_lists = 8;
        std::weak_ptr<Texture::Shared>* slot = nullptr;
        uint64_t oldest = UINT64_MAX;
        for (auto& candidate : sampled_surfaces_) {
            const auto old = candidate.lock();
            const uint64_t at = old && old->sampled_pixels ? old->sampled_at : 0;
            if ((!at || sampled_lists_ - at > idle_lists) && at < oldest) { oldest = at; slot = &candidate; }
        }
        if (!slot) return false;
        if (auto old = slot->lock()) old->sampled_pixels.reset();
        *slot = t.shared;
        s.sampled_pixels.reset(new (std::nothrow) uint8_t[bytes]);
        if (!s.sampled_pixels) return false;
        s.sampled = false;
    }
    // Bound each map lock as in transfer_pixels. No access to row padding.
    const UINT batch = UINT(std::max<uint64_t>(1, 262144 / s.row));
    for (UINT y = 0; y < desc.Height; y += batch) {
        const UINT n = std::min(batch, desc.Height - y);
        auto access = mem.device_access(s.pages.get(), s.address + y*s.row, (n-1)*s.row + width, kProtRead);
        if (!access) return false;
        for (UINT i = 0; i < n; ++i) {
            auto* saved = s.sampled_pixels.get() + (y+i)*width;
            if (!s.sampled) std::memcpy(saved, access->data + i*s.row, width);
            else if (std::memcmp(saved, access->data + i*s.row, width)) return false;
        }
    }
    s.sampled_at = sampled_lists_;
    if (s.sampled) {
        s.sample_hits = std::min(s.sample_hits + 1, 2u);
    } else {
        s.sample_tried = true;
        s.sample_hits = 0;
        auto region = surface_region(t);
        region.row_stride = width;
        transfer_pixels(t, region, mem, true, {s.sampled_pixels.get(), bytes}, &pending);
        captured = true; // publish only after successful queue submission
    }
    return true;
}

uint64_t MetalGraphics::schedule_buffers(uint64_t queue, std::span<const IPAMetalCommand> packets, GuestMemory& mem,
                                         std::vector<std::wstring>& debug_groups) {
    auto* direct = used_queue(queue);
    flush_uploads(direct); // behind the lists that may still use these textures
    for (const auto ticket : upload_tickets_) {
        auto& commands = live(pending_, "command list", ticket)->commands;
        check(gpu::depend(direct, commands.fence.Get(), commands.target(), "Wait for uploads"), "Wait for uploads");
    }
    auto pending = new_commands();
    pending->memory = &mem;
    pending->queue = direct;
    pending->stamp(0, device_.Get());
    auto& commands = pending->commands;
    auto& temporaries = pending->temporaries;
    auto& downloads = pending->downloads;
    using Clock = std::chrono::steady_clock;
    static const bool trace_cost = std::getenv("IPA_METAL_RETIRE_TRACE") != nullptr;
    const auto encode_start = trace_cost ? Clock::now() : Clock::time_point{};
    // Shared buffers keep their bytes in guest memory between command buffers.
    // One that this list writes is copied to GPU storage first and back after
    // completion, so that every command in between sees the GPU's version.
    auto writes = [&](uint64_t handle) {
        if (live(buffers_, "buffer", handle).shared_address &&
            std::find(pending->written.begin(), pending->written.end(), handle) == pending->written.end())
            pending->written.push_back(handle);
    };
    // Sample counts are written at the end of the list, for the CPU. Buffers of
    // them that a later command here reads (WebGL adds up its queries in a
    // kernel) get the counts before that command, in GPU storage as well.
    size_t visible_total = 0;
    std::set<uint64_t> counted, counts_read;
    std::set<const IPAMetalCommand*> reads_counts;
    const auto reads = [&](const IPAMetalCommand& cmd, uint64_t handle) {
        if (!visibility_buffers_.contains(handle)) return;
        if (!counted.contains(handle)) return settle_visibility(handle, mem);
        counts_read.insert(handle);
        reads_counts.insert(&cmd);
        writes(handle);
    };
    const auto reads_bindings = [&](const IPAMetalCommand& cmd, const IPAMetalStageBindings& b, const Function& fn) {
        if (visibility_buffers_.empty()) return;
        for (const auto& arg : fn.bindings)
            if (arg.kind == MetalShaderBinding::Buffer)
                if (const auto handle = bound_object(mem, b, arg)) reads(cmd, handle);
    };
    const auto patch_inputs = [](const IPAMetalDraw& d, const Pipeline& pipeline, auto visit) {
        for (auto h : {d.factors.handle, d.patch_indices.handle, d.index_buffer, d.indirect_buffer})
            if (h) visit(h);
        for (const auto& a : pipeline.info.attributes)
            if (a.format && a.slot < 31)
                if (auto h = d.stages[0].buffers[a.slot].handle) visit(h);
    };
    std::vector<IPAMetalDraw> draws;
    std::vector<IPAMetalDispatch> dispatches;
    std::vector<uint64_t> drawn; // shared buffers written by render stages, read back after the list
    // Deduplicate aliases by their shared backing. Copy only surfaces used by
    // this list, and only copy GPU results back for surfaces the list writes.
    struct SurfaceUse {
        Texture* texture = nullptr;
        bool written = false;
        bool needs_pixels = true;
        bool captured = false;
    };
    std::map<Texture::Shared*, SurfaceUse> surfaces;
    auto surface = [&](uint64_t handle, bool write, bool replaces_all = false) {
        if (!handle) return;
        auto& t = live(textures_, "texture", handle);
        if (!t.shared->address) return;
        if (write) t.require_nonplanar("surface write");
        auto& entry = surfaces[t.shared.get()];
        // attach_surface admits only one mip, slice and sample. A full
        // ClearRenderTargetView or ResolveSubresource defines every texel.
        // Only the FIRST access across all aliases can discard CPU pixels.
        // Draws, writable bindings and partial copies may read old values.
        if (!entry.texture) entry.needs_pixels = !replaces_all;
        entry.texture = &t;
        entry.written |= write;
    };
    auto bindings = [&](const IPAMetalStageBindings& b, const Function& fn) {
        for (const auto& arg : fn.bindings)
            if (arg.kind == MetalShaderBinding::Texture)
                if (const auto handle = bound_object(mem, b, arg); handle && textures_.contains(handle)) surface(handle, arg.writable);
    };
    // A function the translator could link but not express (Function::
    // unexecutable) stops the commit that would run it, before any work.
    const auto executable = [](const Function& fn) {
        if (!fn.unexecutable.empty())
            throw std::runtime_error("Metal function " + fn.name + " cannot execute: " + fn.unexecutable);
    };
    for (const auto& cmd : packets) {
        if ((cmd.kind == IPAMetalCopyBuffer || cmd.kind == IPAMetalFillBuffer) && cmd.copy.length) writes(cmd.copy.destination);
        if (cmd.kind == IPAMetalBeginVisibility) {
            ++visible_total;
            visibility_buffers_.insert(cmd.visibility.buffer);
            counted.insert(cmd.visibility.buffer);
        }
        if (cmd.kind == IPAMetalCopyBuffer) reads(cmd, cmd.copy.source);
        if (cmd.kind == IPAMetalBufferToTexture) reads(cmd, cmd.texture_copy.buffer);
        if (cmd.kind == IPAMetalDispatchCall) {
            // Derive the write set and encode from the same checked copy.
            // Guest pages can disappear between two reads even under the Metal lock.
            auto& d = dispatches.emplace_back();
            if (!mem.read(cmd.draw_address, &d, sizeof(d))) throw std::invalid_argument("unreadable Metal compute dispatch");
            for (auto handle : written_by(d, mem)) writes(handle);
            executable(*live(functions_, "function", d.function));
            bindings(d.bindings, *live(functions_, "function", d.function));
            reads_bindings(cmd, d.bindings, *live(functions_, "function", d.function));
        }
        if (cmd.kind == IPAMetalDrawCall || cmd.kind == IPAMetalRasterDraw) {
            auto& snapshot = draws.emplace_back();
            const size_t bytes = cmd.kind == IPAMetalDrawCall ? offsetof(IPAMetalDraw, depth_bias) : sizeof(snapshot);
            if (!mem.read(cmd.draw_address, &snapshot, bytes)) throw std::invalid_argument("unreadable Metal draw bindings");
            for (auto color : snapshot.color) surface(color, true);
            surface(snapshot.depth_texture, true);
            const auto& pipeline = *live(pipelines_, "pipeline", snapshot.pipeline);
            if (!pipeline.unexecutable.empty()) throw std::runtime_error("Metal render pipeline cannot draw: " + pipeline.unexecutable);
            if (snapshot.patch_draw) patch_inputs(snapshot, pipeline, [&](uint64_t h) {
                settle_writes(h, mem);
                reads(cmd, h);
            });
            executable(*pipeline.vertex);
            if (pipeline.fragment) executable(*pipeline.fragment);
            bindings(snapshot.stages[0], *pipeline.vertex);
            reads_bindings(cmd, snapshot.stages[0], *pipeline.vertex);
            if (pipeline.fragment) {
                bindings(snapshot.stages[1], *pipeline.fragment);
                reads_bindings(cmd, snapshot.stages[1], *pipeline.fragment);
            }
            // Device buffers that a vertex or fragment function writes.
            for (unsigned stage = 0; stage < 2; ++stage) {
                const auto* fn = stage ? pipeline.fragment.get() : pipeline.vertex.get();
                if (!fn) continue;
                for (const auto& arg : fn->bindings) {
                    if (arg.kind != MetalShaderBinding::Buffer || !arg.writable) continue;
                    const auto handle = bound_object(mem, snapshot.stages[stage], arg);
                    if (!handle || !buffers_.contains(handle)) continue;
                    writes(handle);
                    if (live(buffers_, "buffer", handle).shared_address &&
                        std::find(drawn.begin(), drawn.end(), handle) == drawn.end()) drawn.push_back(handle);
                }
            }
        }
        if (cmd.kind == IPAMetalClearColor || cmd.kind == IPAMetalGenerateMipmaps)
            surface(cmd.clear.texture, true, cmd.kind == IPAMetalClearColor);
        if (cmd.kind == IPAMetalClearDepthStencil) surface(cmd.depth_clear.texture, true);
        if (cmd.kind == IPAMetalKeepContents) surface(cmd.image_copy.source, false);
        if (cmd.kind == IPAMetalCopyTexture || cmd.kind == IPAMetalCopyDepthPlane || cmd.kind == IPAMetalResolveDepth) {
            live(textures_, "texture", cmd.image_copy.source).require_nonplanar("texture copy");
            surface(cmd.image_copy.source, false);
            surface(cmd.image_copy.destination, true);
        }
        if (cmd.kind == IPAMetalResolveColor) {
            live(textures_, "texture", cmd.resolve.source).require_nonplanar("resolve");
            surface(cmd.resolve.source, false);
            surface(cmd.resolve.destination, true, true);
        }
        if (cmd.kind == IPAMetalBufferToTexture || cmd.kind == IPAMetalTextureToBuffer)
            surface(cmd.texture_copy.texture, cmd.kind == IPAMetalBufferToTexture);
    }
    // Views with different dimensions/formats cannot share a D3D12 resource.
    // Preserve command order by completing each operation when the list uses
    // overlapping CPU storage through more than one such resource. Ordinary
    // textures and same-layout views retain the batched GPU path.
    bool overlaps = false;
    for (auto a = surfaces.begin(); a != surfaces.end(); ++a)
        for (auto b = std::next(a); b != surfaces.end(); ++b)
            if (a->first->pages == b->first->pages &&
                (a->first->address == b->first->address || a->first->chroma == b->first->address ||
                 b->first->chroma == a->first->address) && (a->second.written || b->second.written)) overlaps = true;
    // The same for a linear texture and the shared buffer whose bytes are its texels, which this list keeps apart.
    std::vector<uint64_t> used; // every buffer of this list, once
    const auto collect_used = [&] {
        const auto conflicts = [&](uint64_t handle) { if (handle) used.push_back(handle); };
        const auto conflicting = [&](const IPAMetalStageBindings& b, const Function& fn) {
            for (const auto& bound : b.buffers) conflicts(bound.handle); // vertex attributes too
            for (const auto& arg : fn.bindings)
                if (arg.kind == MetalShaderBinding::Buffer && arg.argument_buffer >= 0) conflicts(bound_object(mem, b, arg));
        };
        for (const auto& d : draws) {
            const auto& pipeline = *live(pipelines_, "pipeline", d.pipeline);
            if (d.patch_draw) { conflicts(d.factors.handle); conflicts(d.patch_indices.handle); }
            conflicts(d.index_buffer);
            conflicts(d.indirect_buffer);
            conflicting(d.stages[0], *pipeline.vertex);
            if (pipeline.fragment) conflicting(d.stages[1], *pipeline.fragment);
        }
        for (const auto& d : dispatches) {
            conflicts(d.indirect_buffer);
            conflicting(d.bindings, *live(functions_, "function", d.function));
        }
        for (const auto& cmd : packets) {
            if (cmd.kind == IPAMetalCopyBuffer) conflicts(cmd.copy.source);
            if (cmd.kind == IPAMetalCopyBuffer || cmd.kind == IPAMetalFillBuffer) conflicts(cmd.copy.destination);
            if (cmd.kind == IPAMetalBufferToTexture || cmd.kind == IPAMetalTextureToBuffer) conflicts(cmd.texture_copy.buffer);
        }
        std::sort(used.begin(), used.end());
        used.erase(std::unique(used.begin(), used.end()), used.end());
        std::erase_if(used, [&](uint64_t handle) {
            const auto b = buffers_.find(handle);
            return b == buffers_.end() || !b->second.shared_address;
        });
    };
    bool collected = false;
    for (const auto& [shared, entry] : surfaces) {
        if (overlaps) break;
        const auto found = mem.object_at(shared->address);
        if (!found || (found->object && found->object->host_view)) continue; // an IOSurface's
        if (!collected) collect_used();
        collected = true;
        const uint64_t begin = shared->address, end = begin + shared->row * entry.texture->resource->GetDesc().Height;
        for (const auto handle : used) {
            const auto& b = live(buffers_, "buffer", handle);
            if (b.shared_address < end && begin < b.shared_address + b.length &&
                (entry.written || std::find(pending->written.begin(), pending->written.end(), handle) != pending->written.end())) overlaps = true;
        }
    }
    if (overlaps) {
        if (packets.size() <= 1) throw std::invalid_argument("Metal simultaneous read/write through incompatible IOSurface views");
        double started = 0;
        for (size_t i = 0; i + 1 < packets.size(); ++i) {
            const auto times = complete(schedule_buffers(queue, packets.subspan(i,1), mem, debug_groups) & ~IPAMetalTicketWritesShared, mem);
            if (!started) started = times.start;
        }
        const auto ticket = schedule_buffers(queue, packets.last(1), mem, debug_groups);
        live(pending_, "command list", ticket & ~IPAMetalTicketWritesShared)->started = started;
        return ticket;
    }
    if (!surfaces.empty()) ++sampled_lists_;
    for (auto& [shared, entry] : surfaces) {
        const auto region = surface_region(*entry.texture);
        // Keep the existing transfer validation for unusual mappings or
        // changed protections. Readback still writes only logical row bytes.
        bool upload = entry.needs_pixels || !mem.device_check(shared->pages.get(), shared->address, shared->row * region.height, kProtRead);
        static const bool trace = std::getenv("IPA_METAL_SURFACE_TRACE") != nullptr;
        settle_surface(shared->address, mem);
        // Keep reuse local to one queue even with submit_list tracking texture fences.
        if (shared->sample_queue && shared->sample_queue != queue) {
            shared->sample_queue = UINT64_MAX;
            shared->sampled_pixels.reset();
        }
        const bool handled = upload && !entry.written && sample_surface(*entry.texture, mem, *pending, queue, entry.captured);
        if (!handled) shared->sampled = false;
        else upload = entry.captured;
        if (trace) {
            uint32_t sum = 0; // of the pixels before this command list
            for (uint32_t y = region.height / 8; y < region.height; y += region.height / 4 + 1)
                for (uint32_t x = 0; x < region.width; x += 7)
                    if (const auto v = mem.load<uint8_t>(shared->address + y * shared->row + x)) sum = sum * 31 + *v;
            std::fprintf(stderr, "[surface-sync] %ux%u upload=%d download=%d queue=%llu at=%llx sum=%08x ms=%lld pid=%u format=%u usage=%u\n",
                         region.width, region.height, int(upload), int(entry.written), static_cast<unsigned long long>(queue),
                         static_cast<unsigned long long>(shared->address), sum,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()),
                         guest_pid_, entry.texture->descriptor.format, entry.texture->descriptor.usage);
        }
        if (upload && !handled) transfer_pixels(*entry.texture, region, mem, true, {}, pending.get());
    }
    size_t next_draw = 0, next_dispatch = 0;
    for (auto id : pending->written) {
        settle_writes(id, mem);
        auto& b = live(buffers_, "buffer", id);
        const auto slice = pending->uploads.allocate(device_.Get(), b.length, 256);
        if (!mem.device_read(b.pages.get(), b.shared_address, slice.data, size_t(b.length))) throw std::invalid_argument("MTLBuffer unreadable upload bytes");
        auto* resource = writable(b);
        activate(commands.list.Get(), resource, b.activate);
        commands.transition(resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        commands.list->CopyBufferRegion(resource, 0, slice.resource, slice.offset, b.length);
        commands.transition(resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (measure_submissions) { ++timings.shared_buffers; timings.upload_bytes += b.length; }
    }
    auto* list = commands.list.Get();
    // Keep render targets and shader inputs in their last explicitly recorded
    // state across consecutive draws, clears and dispatches. Transfers start in COMMON.
    ResourceStates draw_states(&commands.touched);
    // Textures over private buffers (link_buffer_texture) outside dispatches,
    // which copy their own: the rows are read before the first command that
    // uses one and written back before anything else can read the buffer.
    // AppleMetalGLRenderer draws to one when the layer has no free surface.
    struct LinearUse { Texture* texture; bool written; };
    std::map<Texture::Shared*, LinearUse> linear;
    auto leave_linear = [&] {
        for (auto& [shared, use] : linear) if (use.written) sync_linear(list, *pending, *use.texture, false, draw_states);
        linear.clear();
    };
    auto enter_linear = [&](uint64_t handle, bool write, bool replaces_all = false) {
        if (!handle || !textures_.contains(handle)) return;
        auto& t = live(textures_, "texture", handle);
        if (!t.shared->linear_buffer) return;
        auto found = linear.find(t.shared.get());
        if (found == linear.end()) {
            for (const auto& [shared, use] : linear) if (shared->linear_buffer == t.shared->linear_buffer) { leave_linear(); break; }
            if (!replaces_all) sync_linear(list, *pending, t, true, draw_states);
            found = linear.emplace(t.shared.get(), LinearUse{&t, false}).first;
        }
        found->second.written |= write;
    };
    auto enter_draw = [&](const IPAMetalDraw& d) {
        const auto& pipeline = *live(pipelines_, "pipeline", d.pipeline);
        if (d.patch_draw) patch_inputs(d, pipeline, [&](uint64_t handle) {
            for (const auto& [shared, use] : linear) if (shared->linear_buffer == handle) { leave_linear(); break; }
        });
        for (unsigned pass = 0; pass < 2; ++pass) // the buffers first: their rows may be in a texture
            for (unsigned stage = 0; stage < 2; ++stage) {
                const auto* fn = stage ? pipeline.fragment.get() : pipeline.vertex.get();
                if (!fn) continue;
                for (const auto& arg : fn->bindings) {
                    if (arg.kind != (pass ? MetalShaderBinding::Texture : MetalShaderBinding::Buffer)) continue;
                    const auto handle = bound_object(mem, d.stages[stage], arg);
                    if (pass) enter_linear(handle, arg.writable);
                    else for (const auto& [shared, use] : linear) if (shared->linear_buffer == handle) { leave_linear(); break; }
                }
            }
        for (auto color : d.color) enter_linear(color, true);
    };
    size_t early_counts = 0; // downloads made before the end
    const auto write_counts = [&] {
        const size_t end = pending->visible.size() - pending->counting;
        for (; pending->visible_done < end; ++pending->visible_done) {
            const auto& v = pending->visible[pending->visible_done];
            auto& b = live(buffers_, "buffer", v.buffer);
            if (v.offset % 8 || v.offset > b.length || b.length - v.offset < 8) throw std::invalid_argument("Metal visibility result offset");
            const auto type = v.counting ? D3D12_QUERY_TYPE_OCCLUSION : D3D12_QUERY_TYPE_BINARY_OCCLUSION;
            auto* heap = pending->queries[v.index / PendingCommands::queries_per_heap].Get();
            const UINT query = v.index % PendingCommands::queries_per_heap;
            if (b.shared_address) {
                if (!pending->visible_values) pending->visible_values = transfer_buffer(device_.Get(), visible_total * 8, false);
                const UINT64 at = pending->visible_done * 8;
                list->ResolveQueryData(heap, type, query, 1, pending->visible_values.Get(), at);
                downloads.push_back({pending->visible_values, b.shared_address + v.offset, 8, at, b.pages});
                ++early_counts;
            }
            if (!b.shared_address || counts_read.contains(v.buffer)) {
                auto* resource = writable(b);
                activate(list, resource, b.activate);
                commands.transition(resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                list->ResolveQueryData(heap, type, query, 1, resource, v.offset);
                commands.transition(resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
            }
        }
    };
    // Select once per list. No XR tracking in ordinary draws or dispatches.
    const auto record = [&]<bool XR>() {
    bool linear_render = false;
    XRPass open;
    for (const auto& group : debug_groups) PIXBeginEvent(list, PIX_COLOR_DEFAULT, group.c_str());
    for (const auto& cmd : packets) {
        // A pass goes on through its draws and debug marks. The rounding of
        // samples is a draw: it stays out of the visibility counts.
        if constexpr (XR) if (!open.empty() && cmd.kind != IPAMetalDrawCall && cmd.kind != IPAMetalRasterDraw &&
            cmd.kind != IPAMetalEndVisibility && cmd.kind != IPAMetalBeginGroup && cmd.kind != IPAMetalEndGroup && cmd.kind != IPAMetalSignpost)
            finish_xr_pass(list, *pending, draw_states, open);
        const bool draws_now = cmd.kind == IPAMetalDrawCall || cmd.kind == IPAMetalRasterDraw || cmd.kind == IPAMetalClearColor;
        if (!linear.empty() && !(draws_now && linear_render)) leave_linear();
        linear_render = draws_now;
        if (reads_counts.contains(&cmd)) {
            draw_states.finish(list);
            write_counts();
        }
        if (cmd.kind == IPAMetalClearColor) enter_linear(cmd.clear.texture, true, true);
        if (cmd.kind == IPAMetalKeepContents) enter_linear(cmd.image_copy.source, false);
        if (cmd.kind == IPAMetalCopyTexture) {
            enter_linear(cmd.image_copy.source, false);
            enter_linear(cmd.image_copy.destination, true);
        }
        if (cmd.kind == IPAMetalResolveColor) enter_linear(cmd.resolve.destination, true);
        if (cmd.kind == IPAMetalBufferToTexture || cmd.kind == IPAMetalTextureToBuffer)
            enter_linear(cmd.texture_copy.texture, cmd.kind == IPAMetalBufferToTexture);
        if (cmd.kind == IPAMetalBeginGroup || cmd.kind == IPAMetalSignpost) {
            // Windows SDK pix.h accepts a literal UTF-16 string on a D3D12 list.
            auto bytes = cmd.label.length;
            if (bytes % sizeof(wchar_t) || bytes > UINT32_MAX - sizeof(wchar_t) ||
                (bytes && !mem.check(cmd.label.address, bytes, kProtRead)))
                throw std::invalid_argument("Metal debug label range");
            std::wstring label(bytes / sizeof(wchar_t), L'\0');
            if (bytes && !mem.read(cmd.label.address, label.data(), bytes))
                throw std::invalid_argument("unreadable Metal debug label");
            if (cmd.kind == IPAMetalSignpost) PIXSetMarker(list, PIX_COLOR_DEFAULT, label.c_str());
            else {
                debug_groups.push_back(std::move(label));
                PIXBeginEvent(list, PIX_COLOR_DEFAULT, debug_groups.back().c_str());
            }
            continue;
        }
        if (cmd.kind == IPAMetalEndGroup) {
            if (debug_groups.empty()) throw std::invalid_argument("Metal debug group stack underflow");
            PIXEndEvent(list);
            debug_groups.pop_back();
            continue;
        }
        if (cmd.kind == IPAMetalDrawCall || cmd.kind == IPAMetalRasterDraw) {
            // IPA_METAL_TRACE=2: one line per draw, for diagnosis.
            static const bool trace_draws = [] { const char* v = std::getenv("IPA_METAL_TRACE"); return v && v[0] == '2'; }();
            if (trace_draws) {
                const IPAMetalDraw& d = draws[next_draw];
                std::fprintf(stderr, "[metal-draw] pipeline=%llu color=%llu depth=%llu ds=%llu prim=%u count=%u inst=%u stencil=%u "
                             "viewport=%.0f,%.0f,%.0fx%.0f scissor=%u,%u,%ux%u\n",
                             (unsigned long long)d.pipeline, (unsigned long long)d.color[0], (unsigned long long)d.depth_texture,
                             (unsigned long long)d.depth_state, d.primitive, d.count, d.instances, d.stencil_ref,
                             d.viewport[0], d.viewport[1], d.viewport[2], d.viewport[3], d.scissor[0], d.scissor[1], d.scissor[2], d.scissor[3]);
            }
            if (has_linear_textures_) enter_draw(draws[next_draw]);
            const auto& draw = draws[next_draw++];
            IPAMetalRasterArray raster;
            if (draw.raster_array && (!mem.read(draw.raster_array, &raster, sizeof raster) ||
                !raster.count || raster.count > IPAMetalMaxViewports))
                throw std::invalid_argument("invalid Metal viewport/scissor array");
            encode_draw<XR>(list, *pending, pending->tables, draw, draw.raster_array ? &raster : nullptr, draw_states, open);
            continue;
        }
        if (cmd.kind == IPAMetalBeginVisibility) { pending->begin_visibility(device_.Get(), cmd.visibility.buffer, cmd.visibility.offset, cmd.visibility.counting); continue; }
        if (cmd.kind == IPAMetalEndVisibility) { pending->end_visibility(); continue; }
        pending->tables.fetched.clear();
        if (cmd.kind == IPAMetalClearDepthStencil) {
            const auto& c = cmd.depth_clear;
            auto& t = live(textures_, "texture", c.texture);
            const auto view = depth_view(t);
            activate(list, t.resource.Get(), t.shared->activate);
            draw_states.use(t.resource.Get(), t.target, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            draw_states.flush(list);
            list->ClearDepthStencilView(view,D3D12_CLEAR_FLAGS(c.flags),c.depth,UINT8(c.stencil),0,nullptr);
            continue;
        }
        if (cmd.kind == IPAMetalClearColor) {
            auto& t = live(textures_, "texture", cmd.clear.texture);
            const auto view = render_view(t);
            activate(list, t.resource.Get(), t.shared->activate);
            draw_states.use(t.resource.Get(), t.target, D3D12_RESOURCE_STATE_RENDER_TARGET);
            draw_states.flush(list);
            clear_color_target(list, view, texture_format(t.descriptor.format), t.descriptor.format, cmd.clear.color);
            continue;
        }
        if (cmd.kind == IPAMetalDispatchCall) {
            const auto& d = dispatches[next_dispatch++];
            encode_dispatch<XR>(list,*pending,pending->tables,d,draw_states);
            std::set<uint64_t> copied;
            for (const auto& arg : live(functions_, "function", d.function)->bindings) {
                if (!arg.writable || arg.kind != MetalShaderBinding::Buffer) continue;
                const auto id = bound_object(mem, d.bindings, arg);
                if (!id || !buffers_.contains(id)) continue; // a null binding writes nothing
                auto& b = live(buffers_, "buffer", id);
                if (!b.shared_address || !copied.insert(id).second) continue;
                draw_states.finish(list);
                auto staging = transfer_buffer(device_.Get(),b.length,false);
                commands.transition(b.resource.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->CopyBufferRegion(staging.Get(),0,b.resource.Get(),0,b.length);
                commands.transition(b.resource.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
                downloads.push_back({std::move(staging),b.shared_address,b.length,0,b.pages});
            }
            continue;
        }
        if (cmd.kind == IPAMetalKeepContents) {
            auto& t = live(textures_, "texture", cmd.image_copy.source);
            const auto& attachment = live(textures_, "texture", cmd.image_copy.destination);
            // Other levels or slices are read as they are.
            if (t.resource == attachment.resource && t.all.overlaps(attachment.target))
                keep_contents(list, t, cmd.image_copy.source_level, draw_states);
            continue;
        }
        draw_states.finish(list);
        // These record barriers of their own.
        const auto touches = [&](uint64_t id) { commands.touched.push_back(live(textures_, "texture", id).resource.Get()); };
        if (cmd.kind == IPAMetalGenerateMipmaps) touches(cmd.clear.texture);
        if (cmd.kind == IPAMetalCopyTexture || cmd.kind == IPAMetalCopyDepthPlane || cmd.kind == IPAMetalResolveDepth) { touches(cmd.image_copy.source); touches(cmd.image_copy.destination); }
        if (cmd.kind == IPAMetalCopyTexture) { copy_texture(list, temporaries, cmd.image_copy); continue; }
        if (cmd.kind == IPAMetalCopyDepthPlane) { copy_depth_plane(list, temporaries, cmd.image_copy); continue; }
        if (cmd.kind == IPAMetalResolveDepth) { resolve_depth(list, pending->tables, cmd.image_copy); continue; }
        if (cmd.kind == IPAMetalGenerateMipmaps) {
            generate_mipmaps(list, pending->tables, temporaries, cmd.clear.texture);
            continue;
        }
        if (cmd.kind == IPAMetalBufferToTexture || cmd.kind == IPAMetalTextureToBuffer) {
            const bool upload = cmd.kind == IPAMetalBufferToTexture;
            if (copy_stays_on_gpu(cmd.texture_copy)) copy_buffer_texture(*pending, cmd.texture_copy, upload);
            else buffer_texture_copy(cmd.texture_copy, upload, mem, pending.get());
            continue;
        }
        if (cmd.kind == IPAMetalResolveColor) {
            const auto& r = cmd.resolve;
            auto& source = live(textures_, "texture", r.source);
            auto& destination = live(textures_, "texture", r.destination);
            const auto src = source.resource->GetDesc(), dst = destination.resource->GetDesc();
            const auto format = texture_format(source.descriptor.format);
            // PixelFormatView may change either allocation to typeless.
            // Use the explicit resolve format of the matching Metal views.
            const auto family = format == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_FORMAT_R16G16B16A16_TYPELESS :
                                source.descriptor.format == metal_bgr10a2 ? DXGI_FORMAT_R10G10B10A2_TYPELESS : DXGI_FORMAT_UNKNOWN;
            const bool mixed = family != DXGI_FORMAT_UNKNOWN && source.descriptor.format == destination.descriptor.format &&
                ((src.Format == format && dst.Format == family) || (src.Format == family && dst.Format == format));
            if (mixed &&
                (source.descriptor.type != 4 || (destination.descriptor.type != 2 && destination.descriptor.type != 3) ||
                 source.plane || destination.plane || source.shared->address || (destination.shared->address && !metal_wide_conversion(destination.descriptor.format)) ||
                 source.shared->linear_buffer || (destination.shared->linear_buffer && !metal_wide_conversion(destination.descriptor.format)) ||
                 source.first_level || source.first_slice >= src.DepthOrArraySize ||
                 destination.first_level >= dst.MipLevels || destination.first_slice >= dst.DepthOrArraySize ||
                 r.destination_level >= destination.descriptor.levels || r.destination_slice >= destination.descriptor.array_length ||
                 r.destination_level >= dst.MipLevels - destination.first_level ||
                 r.destination_slice >= dst.DepthOrArraySize - destination.first_slice))
                throw std::invalid_argument("Metal mixed color resolve subresource or backing");
            const UINT destination_level = destination.first_level + r.destination_level, destination_slice = destination.first_slice + r.destination_slice;
            if (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dst.Dimension != src.Dimension ||
                !(src.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || src.SampleDesc.Count < 2 || dst.SampleDesc.Count != 1 ||
                (src.Format != dst.Format && !mixed) ||
                (source.descriptor.format != destination.descriptor.format &&
                 (metal_compact(source.descriptor.format) || metal_compact(destination.descriptor.format))) ||
                !metal_wide_compatible(source.descriptor.format, destination.descriptor.format) ||
                destination_level >= dst.MipLevels || destination_slice >= dst.DepthOrArraySize ||
                src.Width != std::max<UINT64>(1, dst.Width >> destination_level) ||
                src.Height != std::max<UINT>(1, dst.Height >> destination_level))
                throw std::invalid_argument("Metal color resolve source/destination dimensions, format or sample count");
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
            check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "color resolve format support");
            if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE))
                throw std::invalid_argument("D3D12 color resolve unsupported for Metal format " + std::to_string(source.descriptor.format));
            activate(list, source.resource.Get(), source.shared->activate);
            activate(list, destination.resource.Get(), destination.shared->activate);
            UINT subresource = destination_level + dst.MipLevels * destination_slice;
            commands.transition(source.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, source.first_slice);
            commands.transition(destination.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RESOLVE_DEST, subresource);
            list->ResolveSubresource(destination.resource.Get(), subresource, source.resource.Get(), source.first_slice, format);
            commands.transition(destination.resource.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COMMON, subresource);
            commands.transition(source.resource.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_COMMON, source.first_slice);
            if constexpr (XR) if (metal_xr(destination.descriptor.format)) {
                // ShaderRead-only textures can be resolve destinations.
                // Leave their allocation alone and round via a scratch UAV.
                auto* target = destination.resource.Get();
                const bool scratch = !(dst.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
                if (scratch) {
                    auto temp = src;
                    temp.Alignment = 0;
                    temp.SampleDesc = {1, 0};
                    temp.DepthOrArraySize = 1;
                    temp.Format = format;
                    temp.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                    std::shared_ptr<Placement> none;
                    auto work = allocate_resource(temp, 0, none);
                    if (!work) throw std::runtime_error("XR resolve temporary");
                    target = work.Get();
                    temporaries.push_back(std::move(work));
                }
                const auto copy = [&](bool into) {
                    D3D12_TEXTURE_COPY_LOCATION a{destination.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                    a.SubresourceIndex = subresource;
                    const D3D12_TEXTURE_COPY_LOCATION b{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                    const auto from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
                    draw_states.use(a.pResource, {destination_level, 1, destination_slice, 1}, into ? from : to);
                    draw_states.use(target, {}, into ? to : from);
                    draw_states.flush(list);
                    list->CopyTextureRegion(into ? &b : &a, 0, 0, 0, into ? &a : &b, nullptr);
                };
                if (scratch) copy(true);
                const XRWrite w{target, destination.descriptor.format, scratch ? 0u : destination_level, scratch ? 0u : destination_slice, 1};
                finish_xr(list, pending->tables, draw_states, {&w, 1});
                if (scratch) copy(false);
            }
            continue;
        }
        if (cmd.kind != IPAMetalCopyBuffer && cmd.kind != IPAMetalFillBuffer)
            throw std::invalid_argument("unsupported Metal command " + std::to_string(cmd.kind));
        const auto& c = cmd.copy;
        auto& dst = live(buffers_, "buffer", c.destination);
        if (c.destination_offset > dst.length || c.length > dst.length-c.destination_offset)
            throw std::invalid_argument("MTLBlitCommandEncoder destination range");
        if (!c.length) continue;
        activate(list, writable(dst), dst.activate);
        if (cmd.kind == IPAMetalFillBuffer) {
            auto fill = transfer_buffer(device_.Get(), c.length, true);
            upload_buffer_bytes(fill.Get(), mem, 0, c.length, c.fill_value);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            commands.list->CopyBufferRegion(dst.resource.Get(), c.destination_offset, fill.Get(), 0, c.length);
            temporaries.push_back(std::move(fill));
        } else {
            auto& src = live(buffers_, "buffer", c.source);
            if (c.source_offset > src.length || c.length > src.length-c.source_offset)
                throw std::invalid_argument("MTLBlitCommandEncoder source range");
            if (c.source == c.destination)
                throw std::invalid_argument("MTLBlitCommandEncoder same-buffer copy");
            const auto view = readable(*pending, c.source, 0);
            if (view.tracked) commands.transition(view.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            commands.list->CopyBufferRegion(dst.resource.Get(), c.destination_offset, view.resource, view.offset + c.source_offset, c.length);
            if (view.tracked) commands.transition(view.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (dst.shared_address) {
            auto readback = transfer_buffer(device_.Get(), c.length, false);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands.list->CopyBufferRegion(readback.Get(), 0, dst.resource.Get(), c.destination_offset, c.length);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            downloads.push_back({std::move(readback), dst.shared_address+c.destination_offset, c.length, 0, dst.pages});
        } else commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    }
    if constexpr (XR) if (!open.empty()) finish_xr_pass(list, *pending, draw_states, open);
    };
    if (xr_active_) record.operator()<true>();
    else record.operator()<false>();
    leave_linear();
    draw_states.finish(list);
    // Render-stage writes stay in GPU storage for the rest of the list; the
    // final contents return to the shared bytes once, after the last command.
    for (const auto id : drawn) {
        auto& b = live(buffers_, "buffer", id);
        auto staging = transfer_buffer(device_.Get(), b.length, false);
        commands.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyBufferRegion(staging.Get(), 0, b.resource.Get(), 0, b.length);
        commands.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        downloads.push_back({std::move(staging), b.shared_address, b.length, 0, b.pages});
    }
    const auto draw_end = trace_cost ? Clock::now() : Clock::time_point{};
    // One write-back for each object: the planes of a surface lie in one, and a texture has one of them.
    struct PlaneWrites {
        std::shared_ptr<SharedAnonymousObject> object;
        std::vector<std::pair<uint64_t, uint64_t>> ranges;
        std::vector<std::function<void()>> copies;
    };
    std::vector<PlaneWrites> plane_writes;
    bool wide_download = false;
    for (auto& [shared, entry] : surfaces) if (entry.written) {
        auto& t = *entry.texture;
        const auto desc = t.resource->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT rows;
        UINT64 row_bytes, size;
        device_->GetCopyableFootprints(&desc, 0, 1, 0, &layout, &rows, &row_bytes, &size);
        auto staging = transfer_buffer(device_.Get(), size, false);
        D3D12_TEXTURE_COPY_LOCATION src{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = layout;
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        const auto format = t.descriptor.format;
        const bool wide = metal_wide_conversion(format);
        const UINT64 guest_row = metal_compact(format) ? desc.Width * compact_bytes(format) :
                                 metal_xr(format) && !metal_xr_64(format) ? desc.Width * 4 : row_bytes;
        // IOSurfaceLock can precede IPAMetalComplete, even in a different
        // process. Retain the shared storage and fence, never a task VA or
        // a reference to a recyclable command list. Map all rows together.
        const auto found = mem.object_at(shared->address);
        auto object = found ? found->object : nullptr;
        const auto pitch = shared->row;
        const uint64_t offset = found ? shared->address - found->origin : 0;
        if ((!object || !object->host_view) && guest_row <= pitch && !shared->alpha) {
            // Memory of this task alone: a linear texture over an MTLBuffer. Its rows return as a buffer's bytes do.
            // Expanded R/RG rows need the same cross-queue publication as XR.
            const bool packed = wide || metal_compact(format);
            wide_download |= packed;
            downloads.push_back({std::move(staging), shared->address, guest_row, layout.Offset, shared->pages, rows,
                                 layout.Footprint.RowPitch, packed ? format : 0, pitch});
            continue;
        }
        if (!object || !object->host_view || guest_row > pitch || offset > object->host_view_size ||
            uint64_t(rows - 1) * pitch + guest_row > object->host_view_size - offset)
            throw std::invalid_argument("Metal IOSurface readback storage: format " + std::to_string(format) + ", " +
                std::to_string(desc.Width) + "x" + std::to_string(rows) + ", row " + std::to_string(pitch) + ", offset " +
                std::to_string(offset) + " of " + std::to_string(object ? object->host_view_size : 0));
        const auto alpha_pitch = shared->alpha_row;
        const auto alpha_offset = shared->alpha ? shared->alpha - found->origin : 0;
        if (shared->alpha) {
            const auto second = mem.object_at(shared->alpha);
            if (!second || second->object != object || second->origin != found->origin ||
                alpha_offset > object->host_view_size || desc.Width > alpha_pitch ||
                rows > (object->host_view_size - alpha_offset) / alpha_pitch)
                throw std::invalid_argument("Metal IOSurface alpha readback storage");
        }
        auto writes = std::find_if(plane_writes.begin(), plane_writes.end(), [&](const auto& w) { return w.object == object; });
        if (writes == plane_writes.end()) writes = plane_writes.insert(plane_writes.end(), {object, {}, {}});
        const auto claim = [&](uint64_t begin, uint64_t end) {
            // Two textures over the same pixels would each write back what the other does not have.
            for (const auto& [from, to] : writes->ranges)
                if (begin < to && from < end) throw std::invalid_argument("Metal overlapping IOSurface writes");
            writes->ranges.emplace_back(begin, end);
        };
        claim(offset, offset + uint64_t(rows - 1) * pitch + guest_row);
        if (shared->alpha) claim(alpha_offset, alpha_offset + uint64_t(rows) * alpha_pitch);
        writes->copies.push_back([=, view = object->host_view] {
            void* data;
            D3D12_RANGE range{0, size_t(size)}, none{};
            check(staging->Map(0, &range, &data), "Map IOSurface readback");
            auto* dst = static_cast<uint8_t*>(view.get()) + offset;
            const auto* src = static_cast<const uint8_t*>(data) + layout.Offset;
            const auto stride = layout.Footprint.RowPitch;
            // Keep format conversion out of the ordinary IOSurface copy loop.
            if (!wide && !metal_compact(format)) {
                for (UINT64 y = 0; y < rows; ++y)
                    std::memcpy(dst + y*pitch, src + y*stride, size_t(guest_row));
            } else if (wide) {
                for (UINT64 y = 0; y < rows; ++y)
                    wide_pack(format, src + y*stride, dst + y*pitch, desc.Width, alpha_pitch ?
                        static_cast<uint8_t*>(view.get()) + alpha_offset + y*alpha_pitch : nullptr);
            } else {
                for (UINT64 y = 0; y < rows; ++y)
                    compact_pack(format, src + y*stride, dst + y*pitch, desc.Width);
            }
            _mm_sfence();
            staging->Unmap(0, &none);
        });
    }
    const auto ticket = next_handle_++;
    commands.command = {"Metal command buffer", direct, commands.list.Get(), ticket, queue};
    for (auto& writes : plane_writes) {
        auto writer = std::make_shared<SurfaceReadback>();
        writer->await = [fence = commands.fence, value = commands.value + 1, cmd = commands.command] {
            gpu::wait(fence.Get(), value, cmd);
        };
        writer->copy = [copies = std::move(writes.copies)] { for (const auto& copy : copies) copy(); };
        pending->surface_writes.emplace_back(std::move(writes.object), std::move(writer));
    }
    const bool writes_shared = downloads.size() > early_counts || !pending->surface_writes.empty();
    const auto copy_end = trace_cost ? Clock::now() : Clock::time_point{};
    // Sample counts do not make the next command buffer wait: one that reads
    // them on the GPU fetches them itself (settle_visibility).
    write_counts();
    for (size_t n = debug_groups.size(); n; --n) PIXEndEvent(list);
    pending->stamp(1, device_.Get());
    auto& writes_to_publish = pending->surface_writes;
    pending_.emplace(ticket, std::move(pending));
    submit_list(commands, direct);
    if (wide_download) wide_download_ticket_ = ticket;
    for (auto& [shared, entry] : surfaces) if (entry.captured && shared->sampled_pixels) shared->sampled = true;
    if (trace_cost && (!writes_to_publish.empty() || !draws.empty())) {
        const auto& tables = pending_.at(ticket)->tables;
        const auto us = [](auto delta) { return std::chrono::duration_cast<std::chrono::microseconds>(delta).count(); };
        std::fprintf(stderr, "[metal-encode] pid=%u ticket=%llu draws=%zu pages=%zu reused=%u upload_bytes=%llu encode_us=%lld surface_us=%lld submit_us=%lld\n", guest_pid_,
                     static_cast<unsigned long long>(ticket), draws.size(),
                     tables.pages[0].size() + tables.pages[1].size(), tables.reused,
                     static_cast<unsigned long long>(pending_.at(ticket)->uploads.total()),
                     us(draw_end-encode_start), us(copy_end-draw_end), us(Clock::now()-copy_end));
    }
    for (auto& [object, writer] : writes_to_publish)
        for (;;) {
            std::shared_ptr<SurfaceReadback> earlier;
            {
                std::lock_guard lock(object->mutex);
                if (!object->surface_readback) { object->surface_readback = writer; break; }
                earlier = object->surface_readback;
            }
            // Another process drew into it since this one looked. On a device
            // the last to finish wins; here that is this command buffer.
            earlier->finish(*object);
        }
    return ticket | (writes_shared ? IPAMetalTicketWritesShared : 0);
}

MetalGraphics::GpuTimes MetalGraphics::complete(uint64_t ticket, GuestMemory& mem, std::unique_lock<std::mutex>* metal_lock) {
    auto& pending = *live(pending_, "command list", ticket);
    // Upload tickets are private to recycle_uploads(). A second completion
    // must not reset or free the list while its first caller waits unlocked.
    if (!pending.queue || pending.completing) throw std::invalid_argument("invalid Metal completion ticket");
    using Clock = std::chrono::steady_clock;
    static const bool trace = std::getenv("IPA_METAL_RETIRE_TRACE") != nullptr;
    const auto begin = trace ? Clock::now() : Clock::time_point{};
    Clock::time_point signaled{}, published{};
    pending.completing = true;
    if (metal_lock) metal_lock->unlock();
    try {
        {
            std::optional<HostWait> waiting;
            if (metal_lock) waiting.emplace();
            pending.commands.wait();
        }
        if (trace) signaled = Clock::now();
        for (auto& [object, writer] : pending.surface_writes) writer->finish(*object);
        if (trace) published = Clock::now();
    } catch (...) {
        if (metal_lock) metal_lock->lock();
        pending.completing = false;
        throw;
    }
    if (metal_lock) metal_lock->lock();
    pending.completing = false;
    for (const auto& d : pending.downloads) d.finish(mem);
    if (ticket == wide_download_ticket_) wide_download_ticket_ = 0;
    const auto times = pending.times();
    if (trace) {
        const auto us = [](auto delta) { return std::chrono::duration_cast<std::chrono::microseconds>(delta).count(); };
        std::fprintf(stderr, "[metal-retire] pid=%u ticket=%llu surfaces=%zu downloads=%zu gpu_us=%.0f wait_us=%lld surface_us=%lld tail_us=%lld\n", guest_pid_,
                     static_cast<unsigned long long>(ticket), pending.surface_writes.size(), pending.downloads.size(),
                     (times.end-times.start)*1e6, us(signaled-begin), us(published-signaled), us(Clock::now()-published));
    }
    ReleaseBatch ready;
    recycle_uploads(metal_lock ? &ready : nullptr);
    recycle(ticket, metal_lock ? &ready : nullptr);
    trace_memory();
    if (!ready.empty()) {
        OutsideMetal outside(metal_lock);
        ready.clear();
    }
    return times;
}

// Every heap, and every resource outside one, once: a view shares the resource
// of its texture. A shared buffer takes its bytes of guest memory.
uint64_t MetalGraphics::allocated_size() const {
    uint64_t total = 0;
    std::set<ID3D12Resource*> seen;
    for (const auto& [id, heap] : heaps_) total += heap->resource->GetDesc().SizeInBytes;
    for (const auto& [id, t] : textures_) {
        if (t.placement || !t.resource || !seen.insert(t.resource.Get()).second) continue;
        const auto desc = t.resource->GetDesc();
        total += device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    }
    for (const auto& [id, b] : buffers_)
        if (!b.placement) total += b.length;
    return total;
}

// IPA_METAL_MEMORY=1: what this process keeps on the GPU, every two seconds.
void MetalGraphics::trace_memory() {
    static const bool trace = std::getenv("IPA_METAL_MEMORY") != nullptr;
    const auto now = std::chrono::steady_clock::now();
    if (!trace || now - memory_traced_ < std::chrono::seconds(2)) return;
    memory_traced_ = now;
    uint64_t texture_bytes = 0, buffer_bytes = 0, shared = 0, uploads = 0, temporaries = 0;
    std::set<ID3D12Resource*> seen;
    std::map<std::string, std::pair<unsigned, uint64_t>> kinds;
    for (const auto& [id, t] : textures_) {
        if (!t.resource || !seen.insert(t.resource.Get()).second) continue;
        const auto desc = t.resource->GetDesc();
        const auto size = device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        texture_bytes += size;
        auto& kind = kinds[std::to_string(desc.Width) + "x" + std::to_string(desc.Height) + "/" + std::to_string(t.descriptor.format) +
                            (t.shared && t.shared->address ? "s" : t.descriptor.usage & 4 ? "t" : "")]; // over client memory, a render target
        ++kind.first;
        kind.second += size;
    }
    for (const auto& [id, b] : buffers_) {
        if (b.shared_address) ++shared;
        if (b.resource) buffer_bytes += b.length;
    }
    for (const auto& [id, p] : pending_) { uploads += p->uploads.total(); temporaries += p->temporaries.size(); }
    std::fprintf(stderr, "[metal-memory] pid=%u layers=%zu textures=%zu/%zu %.0f MB buffers=%zu (%llu shared) %.0f MB retired=%zu pending=%zu oldest=%llu next=%llu uploads=%.0f MB temporaries=%zu copied whole=%llu/%.0f MB shifted=%llu/%.0f MB",
                 guest_pid_, layers_.size(), textures_.size(), seen.size(), texture_bytes / 1e6, buffers_.size(), (unsigned long long)shared, buffer_bytes / 1e6, retired_.size(),
                 pending_.size(), pending_.empty() ? 0ull : (unsigned long long)pending_.begin()->first, (unsigned long long)next_handle_, uploads / 1e6, temporaries,
                 (unsigned long long)whole_copies_, whole_bytes_ / 1e6, (unsigned long long)shifted_copies_, shifted_bytes_ / 1e6);
    whole_copies_ = whole_bytes_ = shifted_copies_ = shifted_bytes_ = 0;
    std::set<ID3D12CommandQueue*> used;
    for (const auto& [id, queue] : queues_) if (queue) used.insert(queue.Get());
    std::fprintf(stderr, " queues=%zu/%zu", queues_.size(), used.size());
    uint64_t busy = 0, spare = 0;
    for (const auto& [id, p] : pending_) busy += p->uploads.held();
    for (const auto& p : spare_commands_) spare += p->uploads.held();
    std::fprintf(stderr, " upload-memory=%.0f+%.0f MB", busy / 1e6, spare / 1e6);
    std::vector<std::pair<uint64_t, std::string>> most;
    for (const auto& [name, kind] : kinds) most.push_back({kind.second, name + " x" + std::to_string(kind.first)});
    std::sort(most.rbegin(), most.rend());
    for (size_t i = 0; i < std::min<size_t>(5, most.size()); ++i) std::fprintf(stderr, " | %s", most[i].second.c_str());
    std::fputc('\n', stderr);
}

void MetalGraphics::recycle(uint64_t ticket, ReleaseBatch* ready) { // after its fence
    auto finished = std::move(live(pending_, "command list", ticket));
    pending_.erase(ticket);
    const uint64_t oldest = pending_.empty() ? UINT64_MAX : pending_.begin()->first;
    // Retirements append in nondecreasing next_handle_ order. Detach only
    // the prefix past its last possible user, including open upload lists.
    auto end = retired_.begin();
    for (; end != retired_.end() && end->before_ticket <= oldest; ++end) {
        if (!ready || !end->independent) continue;
        try { ready->push_back(std::move(end->object)); }
        catch (const std::bad_alloc&) { ready = nullptr; } // release the rest under the lock
    }
    retired_.erase(retired_.begin(), end);
    // D3D12 SetDescriptorHeaps: shader-visible entries must stay intact
    // through GPU execution. Only recycle after queue completion, with
    // the device lock held. encode_draw rewrites all referenced slots
    // (including null views) and binds the new list's own table bases.
    // Bound idle memory even when a single frame uses thousands of draws.
    for (unsigned kind = 0; kind < 2; ++kind) {
        auto& idle = idle_draw_pages_[kind];
        auto& used = finished->tables.pages[kind];
        for (auto& page : used) {
            if (idle.size() == 16) break;
            idle.push_back(std::move(page));
        }
        used.clear();
    }
    if (spare_commands_.size() < 4) {
        finished->restart();
        finished->recycled = ++recycled_lists_;
        spare_commands_.push_back(std::move(finished));
    }
    // The last one is taken first; the others wait for a deeper queue.
    for (const auto& spare : spare_commands_)
        if (recycled_lists_ - spare->recycled > 256) spare->uploads.keep(spare->uploads.recent = 0);
}

// Copies of compressed textures move complete blocks. Their size may be that of
// the blocks, where the last one covers more than is left of the level.
void MetalGraphics::clip_to_level(const Texture& t, UINT level, uint32_t x, uint32_t y, uint32_t& width, uint32_t& height) {
    const uint32_t format = t.descriptor.format;
    UINT block_width = 4, block_height = 4;
    if (const auto astc = astc_format(format)) block_width = astc->width, block_height = astc->height;
    else if (format >= 160 && format <= 167) { if (!(format & 2)) block_width = 8; } // PVRTC: 160, 161, 164 and 165 have 2 bits
    else if (!etc_format(format) && (format < 130 || format > 153)) return; // ETC2/EAC and BC use 4x4 blocks
    const auto desc = t.resource->GetDesc();
    const auto clip = [](uint32_t origin, uint32_t& size, UINT left, UINT block) {
        if (origin < left && size > left - origin && size <= (left - origin + block - 1) / block * block) size = left - origin;
    };
    clip(x, width, std::max(1u, UINT(desc.Width) >> level), block_width);
    clip(y, height, std::max(1u, desc.Height >> level), block_height);
}

void MetalGraphics::transfer(uint64_t id, const IPAMetalTransfer& region, GuestMemory& mem, bool upload) {
    auto& t = live(textures_, "texture", id);
    t.require_nonplanar("CPU transfer");
    auto r = region;
    r.level += t.first_level;
    r.slice += t.first_slice;
    clip_to_level(t, r.level, r.x, r.y, r.width, r.height);
    if (t.shared->linear_buffer) sync_linear_now(t, true);
    if (t.shared->address) transfer_pixels(t, surface_region(t), mem, true, {}, nullptr);
    transfer_data(t, r, mem, upload);
    if (upload && t.shared->address) transfer_pixels(t, surface_region(t), mem, false, {}, nullptr);
    if (upload && t.shared->linear_buffer) sync_linear_now(t, false);
}

void MetalGraphics::transfer_compressed_blocks(Texture& t, const IPAMetalTransfer& r, GuestMemory& mem, bool upload, std::span<uint8_t> host,
                                               PendingCommands* into, const DevicePages* pages) {
    const auto astc = astc_format(t.descriptor.format);
    const auto etc = etc_format(t.descriptor.format);
    const unsigned block_width = astc ? astc->width : 4;
    const unsigned block_height = astc ? astc->height : 4;
    const unsigned block_bytes = astc ? 16 : etc->block_bytes;
    const std::string codec = astc ? "ASTC" : "ETC2/EAC";
    const auto desc = t.resource->GetDesc();
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (r.level >= desc.MipLevels || r.slice >= (volume ? 1 : desc.DepthOrArraySize)) throw std::invalid_argument(codec + " mip level or slice");
    const UINT w = std::max(1u, UINT(desc.Width) >> r.level), h = std::max(1u, desc.Height >> r.level);
    const UINT d = volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> r.level) : 1u;
    // Metal uses complete blocks. The last ones can cover less than their size.
    const auto geometry = compressed_block_box({w, h, d}, {r.x, r.y, r.z, r.width, r.height, r.depth},
                                              {block_width, block_height, block_bytes});
    if (!geometry) throw std::invalid_argument(codec + " block-aligned region");
    const size_t row = geometry->row_bytes, rows = geometry->rows;
    const uint64_t pitch = r.row_stride ? r.row_stride : row, last = (rows - 1) * pitch + row;
    if (pitch < row || pitch > UINT32_MAX || (!r.row_stride && rows > 1 && host.empty()) || (r.depth > 1 && (r.image_stride < last || r.image_stride > UINT32_MAX)) ||
        (host.empty() ? !r.bytes : last + (r.depth - 1) * r.image_stride > host.size()))
        throw std::invalid_argument(codec + " transfer bytes or row stride");
    // The original blocks are kept for getBytes, and for store_region.
    const size_t mip_row = geometry->mip_row_bytes, mip_rows = geometry->mip_rows;
    const size_t first = geometry->first;
    auto& mip = t.shared->compressed_mips[r.level + r.slice * desc.MipLevels];
    if (!upload && mip.empty()) throw std::invalid_argument(codec + " readback of blocks written by the GPU");
    if (mip.empty()) mip.resize(mip_row * mip_rows * d);
    for (UINT z = 0; z < r.depth; ++z) {
        const uint64_t from = z * r.image_stride;
        for (size_t y = 0; y < rows; ++y) {
            uint8_t* kept = mip.data() + (r.z + z) * mip_row * mip_rows + first + y * mip_row;
            const bool ok = upload
                ? (host.empty() ? mem.device_read(pages, r.bytes + from + y * pitch, kept, row) : (std::memcpy(kept, host.data() + from + y * pitch, row), true))
                : (host.empty() ? mem.device_write(pages, r.bytes + from + y * pitch, kept, row) : (std::memcpy(host.data() + from + y * pitch, kept, row), true));
            if (!ok) throw std::invalid_argument(codec + " transfer guest bytes");
        }
        if (!upload) continue;
        const auto stored = store_region(t, r.level, mip.data() + (r.z + z) * mip_row * mip_rows, r.x, r.y, r.width, r.height);
        auto plain = r;
        plain.x = stored.x, plain.y = stored.y, plain.z = r.z + z;
        plain.width = stored.width, plain.height = stored.height, plain.depth = 1;
        plain.row_stride = stored.row;
        plain.image_stride = 0;
        transfer_pixels(t, plain, mem, true, {stored.bytes.get(), stored.size}, into);
    }
}

void MetalGraphics::transfer_data(Texture& t, const IPAMetalTransfer& r, GuestMemory& mem, bool upload, std::span<uint8_t> host,
                                  PendingCommands* into, const DevicePages* pages) {
    uint32_t format = t.descriptor.format;
    t.require_nonplanar("CPU transfer");
    if (metal_xr_dual(format))
        throw std::invalid_argument("Metal CPU transfer requires a single plane, format " + std::to_string(format));
    if (astc_format(format) || etc_format(format)) return transfer_compressed_blocks(t, r, mem, upload, host, into, pages);
    if (format < 160 || format > 167) return transfer_pixels(t, r, mem, upload, host, into, pages);
    // PVRTC's modulation interpolates adjacent twiddled words. Metal uploads
    // whole levels with bytesPerRow=0. Each stream is at least 2x2 words.
    auto desc = t.resource->GetDesc();
    if (r.level >= desc.MipLevels || r.slice >= desc.DepthOrArraySize)
        throw std::invalid_argument("PVRTC mip level or slice");
    UINT w = std::max(1u, UINT(desc.Width) >> r.level), h = std::max(1u, desc.Height >> r.level);
    if (r.x || r.y || r.z || r.width != w || r.height != h || r.depth != 1 || r.row_stride)
        throw std::invalid_argument("MTLTexture PVRTC transfer requires a whole mip with zero row stride");
    const auto layout = pvrtc_mip_layout(format, w, h);
    const size_t compressed_size = layout.compressed_bytes;
    if (!host.empty() && host.size() < compressed_size) throw std::invalid_argument("PVRTC host transfer range");
    UINT sub = r.level + r.slice*desc.MipLevels;
    auto& compressed = t.shared->compressed_mips[sub];
    if (!upload) {
        if (compressed.empty()) compressed.resize(compressed_size);
        if (!host.empty()) std::memcpy(host.data(), compressed.data(), compressed.size());
        else if (!mem.write(r.bytes, compressed.data(), compressed.size())) throw std::invalid_argument("PVRTC getBytes destination");
        return;
    }
    std::vector<uint8_t> stream(compressed_size);
    if (!host.empty()) std::memcpy(stream.data(), host.data(), stream.size());
    else if (!mem.read(r.bytes, stream.data(), stream.size())) throw std::invalid_argument("PVRTC replaceRegion input");
    const auto stored = store_region(t, r.level, stream.data(), 0, 0, w, h);
    auto region = r;
    region.row_stride = stored.row;
    transfer_pixels(t, region, mem, true, {stored.bytes.get(), stored.size}, into);
    compressed = std::move(stream);
}

void MetalGraphics::transfer_pixels(Texture& t, const IPAMetalTransfer& r, GuestMemory& mem, bool upload,
                                    std::span<uint8_t> host_bytes, PendingCommands* into, const DevicePages* pages) {
    if (upload) t.shared->sampled = false; // also CPU blits, reattachment and replaceRegion
    auto* texture = t.resource.Get();
    auto desc = texture->GetDesc();
    bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (r.level >= desc.MipLevels || r.slice >= (volume ? 1 : desc.DepthOrArraySize))
        throw std::invalid_argument("MTLTexture transfer mipmap or slice");
    const UINT width = std::max(1u, UINT(desc.Width) >> r.level);
    const UINT height = std::max(1u, desc.Height >> r.level);
    const UINT depth = volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> r.level) : 1u;
    const bool depth_stencil = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    // MTLPixelFormat.h: Depth16Unorm and Depth32Float have one component.
    // Metal Feature Set Tables: nonprivate depth/stencil textures (Apple2+).
    // ID3D12GraphicsCommandList::CopyTextureRegion permits only a whole
    // subresource with zero destination offsets and a null source box for depth.
    const bool whole_depth = (desc.Format == DXGI_FORMAT_R16_TYPELESS || desc.Format == DXGI_FORMAT_R32_TYPELESS) &&
        !r.x && !r.y && !r.z && r.width == width && r.height == height && r.depth == depth;
    if (desc.SampleDesc.Count != 1 || (depth_stencil && !whole_depth)) {
        const char* operation = host_bytes.empty() ? (upload ? "MTLTexture replaceRegion" : "MTLTexture getBytes") :
            (upload ? "MTLBlitCommandEncoder buffer to texture" : "MTLBlitCommandEncoder texture to buffer");
        std::ostringstream detail;
        detail << operation << " unsupported transfer: pixelFormat=" << t.descriptor.format
               << " type=" << t.descriptor.type << " samples=" << t.descriptor.samples
               << " usage=" << t.descriptor.usage << " texture=" << t.descriptor.width << 'x'
               << t.descriptor.height << 'x' << t.descriptor.depth
               << " mip=" << r.level << " slice=" << r.slice << " origin=" << r.x << ',' << r.y << ',' << r.z
               << " size=" << r.width << 'x' << r.height << 'x' << r.depth
               << " bytesPerRow=" << r.row_stride << " bytesPerImage=" << r.image_stride;
        throw std::invalid_argument(detail.str());
    }
    if (!r.width || !r.height || !r.depth || r.x > width || r.width > width-r.x ||
        r.y > height || r.height > height-r.y || r.z > depth || r.depth > depth-r.z)
        throw std::invalid_argument("MTLTexture CPU transfer region exceeds mip dimensions");
    const bool bc = (desc.Format >= DXGI_FORMAT_BC1_TYPELESS && desc.Format <= DXGI_FORMAT_BC5_SNORM) ||
                    (desc.Format >= DXGI_FORMAT_BC6H_TYPELESS && desc.Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
    if (bc && ((r.x % 4) || (r.y % 4) || (r.width % 4 && r.x+r.width != width) ||
               (r.height % 4 && r.y+r.height != height)))
        throw std::invalid_argument("MTLTexture BC transfer is not block aligned");
    const UINT subresource = r.level + r.slice * desc.MipLevels;
    // Ask D3D12 for its copy layout for just the requested box. Copy only
    // logical bytes in each row; both Metal row padding and image padding
    // belong to the caller.
    // Direct3D copies whole BC blocks, also at the edge of a small level.
    const UINT copied_width = bc ? (r.width + 3) & ~3u : r.width, copied_height = bc ? (r.height + 3) & ~3u : r.height;
    auto box_desc = desc;
    box_desc.Width = copied_width;
    box_desc.Height = copied_height;
    box_desc.DepthOrArraySize = UINT16(r.depth);
    box_desc.MipLevels = 1;
    box_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT rows;
    UINT64 row_bytes, size;
    device_->GetCopyableFootprints(depth_stencil ? &desc : &box_desc, depth_stencil ? subresource : 0,
                                  1, 0, &layout, &rows, &row_bytes, &size);
    if (size == UINT64_MAX || !size || !row_bytes || !rows)
        throw std::invalid_argument("MTLTexture transfer footprint");
    // The copy footprint describes native RGBA storage. Metal strides and
    // address checks below count the original guest components.
    const auto format = t.descriptor.format;
    const bool compact = metal_compact(format);
    if (metal_422(format) && ((r.x | r.width) & 1))
        throw std::invalid_argument("Metal 422 transfer splits a pixel pair");
    if (compact) row_bytes = uint64_t(r.width) * compact_bytes(format);
    const bool planar = t.shared->chroma != 0;
    const auto plan = planar ? *video_color::planar_format(t.shared->planar) : video_color::PlanarFormat{8, 1, 1};
    const auto uv_bytes = (size_t(r.width) + plan.across - 1) / plan.across * 2 * (plan.bits > 8 ? 2 : 1);
    if (planar) {
        if (!upload || !host_bytes.empty() || r.bytes != t.shared->address || r.row_stride != t.shared->row ||
            r.x || r.y || r.depth != 1 || r.width != desc.Width || r.height != desc.Height ||
            !mem.check(t.shared->chroma, t.shared->chroma_row * ((rows + plan.down - 1) / plan.down), kProtRead))
            throw std::invalid_argument("Metal planar surface transfer");
        row_bytes = uint64_t(r.width) * (plan.bits > 8 ? 2 : 1);
    }
    const bool dual = metal_xr_dual(format), wide = metal_wide_conversion(format);
    if (metal_xr(format) && !metal_xr_64(format)) row_bytes = uint64_t(r.width) * 4;
    if (dual && (!host_bytes.empty() || !t.shared->alpha || r.bytes != t.shared->address ||
        r.x || r.y || r.depth != 1 || r.width != desc.Width || r.height != desc.Height ||
        !mem.check(t.shared->alpha, t.shared->alpha_row * rows, upload ? kProtRead : kProtWrite)))
        throw std::invalid_argument("Metal IOSurface alpha transfer");
    const UINT64 row = rows == 1 && !r.row_stride ? row_bytes : r.row_stride;
    if (row < row_bytes || (rows > 1 && row > (UINT64_MAX-row_bytes)/(rows-1)))
        throw std::invalid_argument("MTLTexture transfer bytesPerRow");
    const UINT64 last_row_end = (rows-1)*row + row_bytes;
    if ((!r.bytes && host_bytes.empty()) || last_row_end > UINT64_MAX-r.bytes ||
        (r.depth > 1 && (r.image_stride < last_row_end ||
         r.image_stride > (UINT64_MAX-r.bytes-last_row_end)/(r.depth-1))))
        throw std::invalid_argument("MTLTexture transfer bytesPerImage or address");
    if (!host_bytes.empty() && last_row_end + (r.depth-1)*r.image_stride > host_bytes.size())
        throw std::invalid_argument("MTLTexture host transfer exceeds source/destination");
    if (!pages && r.bytes == t.shared->address) pages = t.shared->pages.get();
    for (UINT z = 0; z < r.depth; ++z) {
        // Rows with nothing mapped between them are looked at one by one.
        if (!host_bytes.empty() || mem.device_check(pages, r.bytes + z*r.image_stride, last_row_end, upload ? kProtRead : kProtWrite)) continue;
        for (UINT y = 0; y < rows; ++y)
            if (const auto at = r.bytes + z*r.image_stride + y*row; host_bytes.empty() && !mem.device_check(pages, at, row_bytes, upload ? kProtRead : kProtWrite)) {
                const auto region = mem.region_at(at);
                std::ostringstream detail;
                detail << "MTLTexture transfer inaccessible guest bytes: " << (upload ? "read" : "write") << " row " << y << " of "
                       << rows << " at 0x" << std::hex << at << std::dec << " (" << row_bytes << " bytes, stride " << row
                       << "), pixelFormat=" << t.descriptor.format << ' ' << r.width << 'x' << r.height
                       << (r.bytes == t.shared->address ? ", IOSurface texture, " : ", ");
                if (region) detail << "in " << region->tag << " protection " << region->prot;
                else detail << "nothing mapped";
                throw std::invalid_argument(detail.str());
            }
    }

    if (host_bytes.empty() && r.bytes == t.shared->address) settle_surface(r.bytes, mem);
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer.Width = size;
    buffer.DepthOrArraySize = buffer.Height = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    auto memory = heap(D3D12_HEAP_TYPE_READBACK);
    Ptr<ID3D12Resource> staging;
    UploadArena::Slice slice{};
    if (upload) {
        if (!into) into = &uploads();
        slice = into->uploads.allocate(device_.Get(), size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    } else {
        flush_uploads();
        check(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&staging)), "MTLTexture staging buffer");
    }
    const int alpha_bits = t.descriptor.format == 41 ? 1 : 0;
    std::vector<uint8_t> packed(alpha_bits || compact || wide || planar ? size_t(row_bytes) : 0);
    std::vector<uint8_t> uv(planar ? uv_bytes : 0);
    std::vector<uint8_t> opacity(dual ? r.width : 0);
    static const bool trace_video = std::getenv("IPA_TRACE_VIDEO_COST") != nullptr;
    using VideoClock = std::chrono::steady_clock;
    const bool trace_planes = planar && trace_video;
    const auto begin_pixels = trace_planes ? VideoClock::now() : VideoClock::time_point{};
    VideoClock::duration converting{};
    unsigned middle = 0;
    auto copy_rows = [&] {
        void* mapped = slice.data;
        D3D12_RANGE range{0, SIZE_T(size)};
        if (!upload) check(staging->Map(0, &range, &mapped), "Map MTLTexture staging");
        // Plain rows are copied many at a time. The map stays locked meanwhile, so not all at once.
        const UINT together = packed.empty() && host_bytes.empty() && !dual ? UINT(std::clamp<UINT64>(262144 / row, 1, rows)) : 1;
        for (UINT z = 0; z < r.depth; ++z)
            for (UINT y = 0; y < rows; ++y) {
                auto guest = r.bytes + z*r.image_stride + y*row;
                if (together > 1 && y % together == 0) {
                    const UINT n = std::min(together, rows - y);
                    if (const auto access = mem.device_access(pages, guest, (n-1)*row + row_bytes, upload ? kProtRead : kProtWrite)) {
                        auto* at = static_cast<uint8_t*>(mapped) + (size_t(z)*rows+y)*layout.Footprint.RowPitch;
                        // A single upload copy is safe only if neither side has
                        // row padding. Keep the same bounded map lock interval.
                        if (upload && row == row_bytes && row == layout.Footprint.RowPitch) {
                            std::memcpy(at, access->data, size_t(n * row_bytes));
                        } else for (UINT i = 0; i < n; ++i, at += layout.Footprint.RowPitch) {
                            if (upload) std::memcpy(at, access->data + i*row, size_t(row_bytes));
                            else std::memcpy(access->data + i*row, at, size_t(row_bytes));
                        }
                        y += n - 1;
                        continue;
                    }
                }
                auto* host = static_cast<uint8_t*>(mapped) + (size_t(z)*rows+y)*layout.Footprint.RowPitch;
                auto* cpu = packed.empty() ? host : packed.data();
                auto convert = [&](const uint8_t* from, uint8_t* to) {
                    for (size_t i = 0; i < row_bytes; i += 2) {
                        uint16_t word;
                        std::memcpy(&word,from+i,2);
                        word = std::rotr(word,upload ? alpha_bits : -alpha_bits);
                        std::memcpy(to+i,&word,2);
                    }
                };
                if (alpha_bits && !upload) convert(host,cpu);
                if (compact && !upload) compact_pack(format, host, cpu, r.width);
                if (wide && !upload) wide_pack(format, host, cpu, r.width, dual ? opacity.data() : nullptr);
                bool ok = true;
                if (!host_bytes.empty()) {
                    auto* external = host_bytes.data() + z*r.image_stride + y*row;
                    if (upload) std::memcpy(cpu, external, size_t(row_bytes));
                    else std::memcpy(external, cpu, size_t(row_bytes));
                } else ok = upload ? mem.device_read(pages,guest,cpu,row_bytes) : mem.device_write(pages,guest,cpu,row_bytes);
                if (dual && ok) {
                    const auto a = t.shared->alpha + y * t.shared->alpha_row;
                    ok = upload ? mem.read(a, opacity.data(), r.width) : mem.write(a, opacity.data(), r.width);
                }
                if (!ok) {
                    if (!upload) staging->Unmap(0, nullptr);
                    throw std::invalid_argument("MTLTexture guest bytes became inaccessible");
                }
                if (alpha_bits && upload) convert(cpu,host);
                if (planar) {
                    if (!(y % plan.down) && !mem.read(t.shared->chroma + (y / plan.down) * t.shared->chroma_row, uv.data(), uv_bytes))
                        throw std::invalid_argument("Metal IOSurface chroma became inaccessible");
                    const auto start = trace_planes ? VideoClock::now() : VideoClock::time_point{};
                    if (trace_planes && y == rows/2) middle = cpu[(r.width/2)*(plan.bits > 8 ? 2 : 1)];
                    if (plan.bits == 8) video_color::planar_row_to_rgba8(cpu, uv.data(), r.width, plan.across, t.shared->matrix, host);
                    else video_color::planar_row_to_rgb10(reinterpret_cast<const uint16_t*>(cpu), reinterpret_cast<const uint16_t*>(uv.data()),
                                                          r.width, plan.across, t.shared->matrix, plan.linear, host);
                    if (trace_planes) converting += VideoClock::now() - start;
                }
                if (wide && upload) wide_unpack(format, cpu, host, r.width, dual ? opacity.data() : nullptr);
                if (compact && upload) compact_unpack(format, cpu, host, r.width);
            }
        D3D12_RANGE written{0, 0};
        if (!upload) staging->Unmap(0, &written);
    };
    if (upload) copy_rows();
    if (trace_planes) {
        const auto elapsed = VideoClock::now() - begin_pixels;
        const auto us = [](auto dt) { return (long long)std::chrono::duration_cast<std::chrono::microseconds>(dt).count(); };
        std::fprintf(stderr, "[video-planes] pid=%u w=%u h=%u format=%u matrix=%u middle=%u convert=%lld other=%lld\n",
                     guest_pid_, r.width, r.height, t.shared->planar, t.shared->matrix, middle, us(converting), us(elapsed-converting));
    }
    D3D12_TEXTURE_COPY_LOCATION tex{}, cpu{};
    tex.pResource = texture;
    tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    tex.SubresourceIndex = subresource;
    cpu.pResource = upload ? slice.resource : staging.Get();
    cpu.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    cpu.PlacedFootprint = layout;
    cpu.PlacedFootprint.Offset += slice.offset;
    std::optional<Submission> own;
    auto& commands = upload ? into->commands : own.emplace(device_.Get());
    activate(commands.list.Get(), texture, t.shared->activate);
    auto state = upload ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
    commands.transition(texture, D3D12_RESOURCE_STATE_COMMON, state, subresource);
    if (upload) {
        D3D12_BOX box{0, 0, 0, copied_width, copied_height, r.depth};
        commands.list->CopyTextureRegion(&tex, r.x, r.y, r.z, &cpu, depth_stencil ? nullptr : &box);
    } else {
        D3D12_BOX box{r.x,r.y,r.z,r.x+copied_width,r.y+copied_height,r.z+r.depth};
        commands.list->CopyTextureRegion(&cpu, 0, 0, 0, &tex, depth_stencil ? nullptr : &box);
    }
    commands.transition(texture, state, D3D12_RESOURCE_STATE_COMMON, subresource);
    if (upload) return;
    commands.staging = staging;
    commands.command.name = "texture readback";
    submit_list(commands, read_queue_.Get(), true);
    copy_rows();
}

uint64_t MetalGraphics::new_layer() {
    const auto id = next_handle_++;
    layers_.try_emplace(id);
    return id;
}

void MetalGraphics::detach_surface(uint64_t id) {
    if (auto it = layers_.find(id); it != layers_.end()) {
        if (it->second.surface) it->second.surface->retire();
        it->second.surface.reset();
        it->second.copying.reset();
        it->second.placement.reset();
    }
}

void MetalGraphics::snapshot_overlays(std::span<const OverlaySnapshot> batch, std::unique_lock<std::mutex>& lock) {
    if (batch.empty()) return;
    if (batch.size() > 128) throw std::invalid_argument("GPU overlay snapshot count");
    // The present lock owns every destination until its frame completes.
    // Detach the reusable submission while recording so a failed validation
    // can never leave a partially recorded list in the next frame's pool.
    if (snapshot_commands_ && snapshot_commands_->busy) throw std::logic_error("overlay snapshot still pending");
    auto commands = std::move(snapshot_commands_);
    if (commands) commands->restart();
    else commands = std::make_unique<SnapshotCommands>(device_.Get());
    commands->sources.reserve(batch.size());
    // Coalescing helps the software adapter in measured batches. Hardware
    // keeps the original barrier ordering unless selected for comparison.
    static const bool coalesce_sources = [] {
        const char* mode = std::getenv("IPA_D3D12_COALESCE_SNAPSHOT_SOURCE");
        if (mode && (mode[0] == '0' || mode[0] == '1') && mode[1] == '\0') return mode[0] == '1';
        return GetEnvironmentVariableW(L"IPA_D3D12_WARP", nullptr, 0) != 0;
    }();
    ID3D12Resource* active_source = nullptr;
    const auto finish_source = [&] {
        if (!active_source) return;
        commands->transition(active_source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        active_source = nullptr;
    };
    const auto record = [&](uint64_t id, WindowOverlay& overlay) {
        const auto& source = live(textures_, "texture", id);
        source.require_nonplanar("overlay snapshot");
        const auto desc = source.resource->GetDesc();
        const auto source_format = texture_format(source.descriptor.format);
        // The compositor consumes encoded SDR values. Like the swap chain,
        // snapshot using the UNORM view of the same byte-compatible family;
        // CopyResource leaves the sRGB codes unchanged rather than decoding.
        const auto format = source_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_R8G8B8A8_UNORM :
                            source_format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ? DXGI_FORMAT_B8G8R8A8_UNORM : source_format;
        if ((format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
            desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels != 1 ||
            desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1)
            throw std::invalid_argument("GPU overlay texture layout");
        auto copy_desc = desc;
        copy_desc.Format = format;
        copy_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (!overlay.texture || overlay.texture->GetDesc().Width != desc.Width ||
            overlay.texture->GetDesc().Height != desc.Height || overlay.texture->GetDesc().Format != format) {
            auto properties = heap(D3D12_HEAP_TYPE_DEFAULT);
            check(device_->CreateCommittedResource(&properties,D3D12_HEAP_FLAG_NONE,&copy_desc,D3D12_RESOURCE_STATE_COMMON,
                  nullptr,IID_PPV_ARGS(overlay.texture.ReleaseAndGetAddressOf())),"Create GPU overlay snapshot");
        }
        // Snapshot rather than retain the drawable: CAMetalLayer can reuse its
        // texture as soon as the guest command buffer releases the drawable.
        // accept_overlay() and present() return after the drawing of a drawable is
        // complete, and the layer does not give out the one that it displays.
        if (active_source != source.resource.Get()) {
            finish_source();
            active_source = commands->sources.emplace_back(source).resource.Get();
            if (source.placement) commands->placements.push_back(source.placement);
            if (source.page) activate(commands->list.Get(), active_source, source.shared->activate);
            commands->transition(active_source,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        // Keep each destination independent and preserve request order, even
        // when adjacent requests copy from the same read-only resource.
        commands->transition(overlay.texture.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
        commands->targets.push_back(overlay.texture);
        commands->list->CopyResource(overlay.texture.Get(),active_source);
        if (!coalesce_sources) finish_source();
        commands->transition(overlay.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    };
    for (const auto& item : batch) record(item.texture, *item.target);
    finish_source();
    // One signal and wait for the complete ordered list. Keep all source
    // resources alive while releasing the device lock for other submitters.
    commands->command.name = "overlay snapshot";
    auto& submitted = *commands;
    submitted.busy = true;
    snapshot_commands_ = std::move(commands);
    submit_list(submitted, read_queue_.Get());
    {
        OutsideMetal outside(&lock);
        submitted.wait();
    }
    submitted.busy = false;
    for (const auto& item : batch) ++item.target->revision;
    static const bool trace = std::getenv("IPA_TRACE_OVERLAY") != nullptr;
    if (trace) std::fprintf(stderr, "[d3d12-snapshot-source] copies=%zu groups=%zu\n", batch.size(), submitted.sources.size());
    submitted.sources.clear();
    submitted.placements.clear();
    submitted.targets.clear();
}

double MetalGraphics::accept_overlay(uint64_t texture, std::unique_lock<std::mutex>& lock) {
    // An upper CAMetalLayer is consumed by the window compositor. It has no
    // independent display to swap: wait for the submitted drawing, retaining
    // its storage, then let the compositor snapshot it in layer order.
    const auto& source = live(textures_, "texture", texture);
    source.require_nonplanar("overlay presentation");
    const TextureStorage retained = source;
    const auto queue = read_queue_;
    flush_uploads(queue.Get());
    for (const auto& [ticket, pending] : pending_)
        check(gpu::depend(queue.Get(), pending->commands.fence.Get(), pending->commands.target(), "Wait for overlay drawable"), "Wait for overlay drawable");
    // Signal is itself queued after those waits and preceding read-queue work.
    // No command allocator or empty command list is needed for this marker.
    if (!overlay_ready_fence_)
        check(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&overlay_ready_fence_)), "Create overlay ready fence");
    const auto fence = overlay_ready_fence_;
    const auto value = overlay_ready_value_ + 1;
    const gpu::Command marker{"overlay ready", queue.Get()};
    check(gpu::signal(fence.Get(), value, marker), "Signal overlay ready");
    overlay_ready_value_ = value;
    lock.unlock();
    // A CPU waiter needs its own event if the signal has not reached the GPU.
    try { gpu::wait(fence.Get(), value, marker); }
    catch (...) { lock.lock(); throw; }
    LARGE_INTEGER ticks{}, frequency{};
    QueryPerformanceCounter(&ticks); QueryPerformanceFrequency(&frequency);
    lock.lock();
    return double(ticks.QuadPart)/double(frequency.QuadPart);
}

D3D12_RESOURCE_DESC MetalGraphics::read_presented(uint64_t id, std::vector<uint8_t>& pixels) {
    const auto it = layers_.find(id);
    if (it == layers_.end() || !it->second.surface) { pixels.clear(); return {}; }
    return it->second.surface->read_presented(pixels);
}

void MetalGraphics::finish_frame(uint64_t id, std::unique_lock<std::mutex>& lock) {
    const auto it = layers_.find(id);
    if (it == layers_.end() || !it->second.surface) return;
    const auto surface = it->second.surface;
    lock.unlock();
    try { surface->wait_for_gpu(); }
    catch (...) { lock.lock(); throw; }
    lock.lock();
}

D3D12_RESOURCE_DESC MetalGraphics::present(uint64_t id, uint64_t texture, RenderWindow* window, std::vector<uint8_t>* pixels,
                                          double& time, std::unique_lock<std::mutex>& lock,
                                          const WindowOverlay* overlay, double* changed) {
    return present_impl(id,texture,window,nullptr,pixels,time,lock,overlay,changed);
}

D3D12_RESOURCE_DESC MetalGraphics::present_impl(uint64_t id, uint64_t texture, RenderWindow* window, HWND probe_window,
                                               std::vector<uint8_t>* pixels, double& time, std::unique_lock<std::mutex>& lock,
                                               const WindowOverlay* overlay, double* changed) {
    if (submission_failed_) throw std::runtime_error("cannot present after failed Metal submission");
    auto& layer = live(layers_, "layer", id);
    const auto* source = texture ? &live(textures_, "texture", texture) : nullptr;
    if (source) source->require_nonplanar("presentation");
    auto* resource = source ? source->resource.Get() : nullptr;
    if (!resource && !layer.surface) throw std::runtime_error("UIKit composition without a presented Metal drawable");
    auto desc = resource ? resource->GetDesc() : layer.desc;
    if (resource) desc.Format = texture_format(source->descriptor.format);
    // 21D61 CAMetalLayer setPixelFormat: maps both XR variants to
    // extended sRGB. Only the sRGB texture already holds linear light.
    const auto pixel_format = source ? source->descriptor.format : 0u;
    const auto space = source ? source->shared->presentation : 0;
    // An ABI 31 shim without the extension cannot describe the layer.
    // Keep the legacy stop instead of presenting encoded RGB as scRGB.
    if (!space && metal_xr(pixel_format) && !metal_xr_dual(pixel_format))
        throw std::invalid_argument("presenting XR10 requires a wide-color shim");
    const bool wide = space && (pixel_format != metal_bgr10a2 || (space & 3));
    if (wide) desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    // Reject host overlay metadata before resizing a surface, copying a drawable,
    // or setting the surface's recording state. Keep the checked view for blending.
    const auto planes=overlay_contract::PresentOverlayPlanes<WindowOverlay>::check(overlay);
    const bool composite=!planes.empty();
    // Decide geometry before resetting an existing surface or calling its
    // resize path. Window fitting still uses the original drawable aspect.
    const auto extent = present_extent::checked(desc.Width, desc.Height, D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION,
        composite ? present_extent::Extent{overlay->display_width, overlay->display_height} : present_extent::Extent{});
    if (!extent) throw std::invalid_argument("invalid presentation output dimensions");
    const auto [width, height] = *extent;
    if (!layer.surface || desc.Width != layer.desc.Width || desc.Height != layer.desc.Height || desc.Format != layer.desc.Format) {
        detach_surface(id);
        if (GpuCall::cancelled()) throw GpuCancelled();
        layer.surface = std::make_shared<D3D12Surface>(window ? window->fit_drawable(UINT(desc.Width), desc.Height) : probe_window,
                                                      width, height, device_.Get(), desc.Format);
        layer.desc = desc;
    } else layer.surface->set_output_size(width, height);
    if (resource) {
        // A guest can present directly from its scheduled handler. The Metal
        // queue has submitted its draws, but the separate DXGI copy queue may
        // otherwise copy a partly drawn texture. GPU waits do not retire the
        // guest's tickets or interfere with its completion handlers.
        // Direct replaceRegion uploads can also precede present without a
        // Metal command-buffer commit. Schedule them before reading fences.
        if (source->page && source->shared->activate) activate(uploads().commands.list.Get(), resource, source->shared->activate);
        flush_uploads();
        if (resident_fence_) layer.surface->wait_for_submission(resident_fence_.Get(), resident_value_); // if never drawn to
        for (const auto& [ticket, pending] : pending_)
            layer.surface->wait_for_submission(pending->commands.fence.Get(), pending->commands.target());
        // Hold the source before ExecuteCommandLists. Any later failure,
        // including a failed Signal or overlay recording, leaves it owned.
        if (layer.copying) throw std::logic_error("previous drawable copy did not finish");
        layer.copying.emplace(*source);
        layer.placement = source->placement;
        submission_failed_ = true;
        layer.surface->copy_texture(resource, wide ? pixel_format : 0,
                                    (space & IPAMetalPresentLinear) != 0, (space & IPAMetalPresentP3) != 0);
        remember_use({resource}, layer.surface->queue(), layer.surface->fence(), layer.surface->base_copied());
        submission_failed_ = false;
    } else layer.surface->restore_drawable();
    if (composite) layer.surface->blend_overlay(planes);
    layer.surface->submit(pixels, changed);
    layer.surface->show_at(std::exchange(present_due, {}));
    save_pipeline_library();
    const auto surface = layer.surface;
    {
        OutsideMetal outside(&lock);
        surface->finish(pixels, changed);
    }
    if (auto it = layers_.find(id); it != layers_.end() && it->second.surface == surface) {
        it->second.copying.reset();
        it->second.placement.reset();
    }
    time = surface->presented_time();
    present_held = surface->held();
    desc.Width = width;
    desc.Height = height;
    return desc;
}

void MetalGraphics::commit(uint64_t queue, std::span<const IPAMetalClear> clears) {
    Submission commands(device_.Get());
    for (const auto& clear : clears) {
        auto& t = live(textures_, "texture", clear.texture);
        t.shared->sampled = false;
        t.require_nonplanar("clear");
        const auto view = render_view(t);
        activate(commands.list.Get(), t.resource.Get(), t.shared->activate);
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        clear_color_target(commands.list.Get(), view, texture_format(t.descriptor.format), t.descriptor.format, clear.color);
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    }
    commands.command = {"clear", nullptr, nullptr, 0, queue};
    submit_list(commands, used_queue(queue), true);
}

std::vector<uint8_t> MetalGraphics::read(uint64_t id, const IPAMetalReadRegion& r) {
    auto& source = live(textures_, "texture", id);
    source.require_nonplanar("readback");
    flush_uploads();
    auto* texture = source.resource.Get();
    auto desc = texture->GetDesc();
    if (!r.width || !r.height || r.x > desc.Width || r.width > desc.Width-r.x ||
        r.y > desc.Height || r.height > desc.Height-r.y || r.row_bytes < size_t(r.width)*4)
        throw std::invalid_argument("invalid MTLTexture getBytes region or row stride");
    desc.Width = r.width;
    desc.Height = r.height;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 byte_count;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &byte_count);
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buf.Width = byte_count;
    buf.DepthOrArraySize = buf.Height = buf.MipLevels = buf.SampleDesc.Count = 1;
    Ptr<ID3D12Resource> staging;
    auto memory = heap(D3D12_HEAP_TYPE_READBACK);
    check(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST,
                                           nullptr, IID_PPV_ARGS(&staging)), "Create readback buffer");
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = staging.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = layout;
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_BOX box{r.x,r.y,0,r.x+r.width,r.y+r.height,1};
    Submission commands(device_.Get());
    activate(commands.list.Get(), texture, live(textures_, "texture", id).shared->activate);
    commands.transition(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    commands.transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    commands.staging = staging;
    commands.command.name = "texture readback";
    submit_list(commands, read_queue_.Get(), true);
    const size_t row = size_t(r.width)*4;
    std::vector<uint8_t> pixels(row*r.height);
    void* data = nullptr;
    D3D12_RANGE range{0, SIZE_T(byte_count)};
    check(staging->Map(0, &range, &data), "Map readback");
    // Legacy IPAMetalReadPixels is the CPU layer compositor's 4-byte
    // snapshot, independent of MTLTexture getBytes (transfer_pixels).
    const auto f = source.descriptor.format;
    if (!metal_wide_conversion(f)) {
        for (UINT y = 0; y < r.height; ++y)
            std::memcpy(pixels.data()+row*y, static_cast<uint8_t*>(data)+size_t(layout.Footprint.RowPitch)*y, row);
    } else for (UINT y = 0; y < r.height; ++y) {
        auto* dst = pixels.data() + row*y;
        const auto* src = static_cast<const uint8_t*>(data) + size_t(layout.Footprint.RowPitch)*y;
        if (metal_xr(f)) {
            const auto& rgb = xr_codes(metal_xr_srgb(f)).color;
            for (UINT x = 0; x < r.width; ++x) {
                uint16_t p[4];
                std::memcpy(p, src + 8*x, 8);
                for (unsigned k = 0; k < 3; ++k)
                    dst[4*x+k] = uint8_t(std::clamp(int(rgb[p[k]]) - 384 + 1, 0, 510) / 2);
                dst[4*x+3] = metal_alpha_one(f) ? 255 : xr_alpha_code(p[3]);
            }
        } else if (f == metal_bgr10a2) {
            for (UINT x = 0; x < r.width; ++x) {
                uint32_t p;
                std::memcpy(&p, src + 4*x, 4);
                for (unsigned k = 0; k < 3; ++k)
                    dst[4*x+k] = uint8_t((((p >> (10*k)) & 1023)*255 + 511)/1023);
                dst[4*x+3] = uint8_t((p >> 30)*85);
            }
        }
    }
    D3D12_RANGE none{};
    staging->Unmap(0, &none);
    return pixels;
}
} // namespace ipa
