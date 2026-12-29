// CPU-side D3D12 allocation latency, without a guest, command lists or a window.
// Build with src/d3d12_sdk.cpp and the runner's D3D12 directory next to the exe.
// Optional argument: maximum MiB of temporary local budget pressure (discrete only).
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
constexpr UINT64 MiB = 1 << 20;
constexpr UINT64 large = 16 * MiB;

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        std::fprintf(stderr, "%s: 0x%08lx\n", what, hr);
        std::exit(1);
    }
}
struct Times {
    std::vector<double> values;
    void add(Clock::time_point start) {
        values.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
    }
    void report(const char* label) {
        if (values.empty()) return;
        std::sort(values.begin(), values.end());
        const size_t n = values.size();
        std::printf("%-16s %6zu %8.2f %8.2f %9.2f\n", label, n, values[(n-1)/2], values[n-1-n/100], values.back());
    }
};
D3D12_HEAP_PROPERTIES props(D3D12_HEAP_TYPE type) {
    return {type, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
}
const auto local = props(D3D12_HEAP_TYPE_DEFAULT);
const auto upload = props(D3D12_HEAP_TYPE_UPLOAD);
const D3D12_RESOURCE_DESC sampled{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 128, 128, 1, 1,
    DXGI_FORMAT_B8G8R8A8_TYPELESS, {1, 0}};
const D3D12_RESOURCE_DESC drawable{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 1170, 2532, 1, 1,
    DXGI_FORMAT_B8G8R8A8_TYPELESS, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, large, 1, 1, 1,
    DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};

struct Device {
    ComPtr<ID3D12Device3> gpu;
    ComPtr<IDXGIAdapter3> adapter;
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0;
    std::mutex metal;

    Device() {
        check(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&gpu)), "device");
        check(gpu->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "fence");
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
        check(factory->EnumAdapterByLuid(gpu->GetAdapterLuid(), IID_PPV_ARGS(&adapter)), "adapter");
        DXGI_ADAPTER_DESC desc{};
        check(adapter->GetDesc(&desc), "desc");
        std::printf("%ls (dedicated %llu MiB)\n", desc.Description, desc.DedicatedVideoMemory / MiB);
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info() {
        DXGI_QUERY_VIDEO_MEMORY_INFO i{};
        check(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &i), "budget");
        return i;
    }
    void resident(ID3D12Pageable* p) {
        check(gpu->EnqueueMakeResident(D3D12_RESIDENCY_FLAG_NONE, 1, &p, fence.Get(), ++value), "enqueue");
    }
    void drain(UINT64 target) {
        if (fence->GetCompletedValue() < target) check(fence->SetEventOnCompletion(target, nullptr), "wait");
        check(gpu->GetDeviceRemovedReason(), "device removed");
    }
    ComPtr<ID3D12Resource> create(const D3D12_RESOURCE_DESC& desc, bool async, bool staging = false) {
        ComPtr<ID3D12Resource> p;
        check(gpu->CreateCommittedResource(staging ? &upload : &local,
            async ? D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT : D3D12_HEAP_FLAG_NONE, &desc,
            staging ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&p)), "committed");
        return p;
    }
    void section(Times& opened) {
        HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(large), nullptr);
        void* view = h ? MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(large)) : nullptr;
        if (!view) check(HRESULT_FROM_WIN32(GetLastError()), "section");
        {
            ComPtr<ID3D12Heap> heap;
            const auto start = Clock::now();
            check(gpu->OpenExistingHeapFromAddress(view, IID_PPV_ARGS(&heap)), "open");
            opened.add(start);
            auto desc = buffer;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
            ComPtr<ID3D12Resource> p;
            check(gpu->CreatePlacedResource(heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&p)), "mapped");
        }
        UnmapViewOfFile(view);
        CloseHandle(h);
    }
};

enum class Load { idle, committed, async, mapping, staging, locked_staging, queue, locked_queue };
void trial(Device& d, Load mode, const char* name) {
    const auto before = d.info();
    std::printf("\n%s local %llu/%llu MiB      n   p50_us   p99_us    max_us\n", name,
        before.CurrentUsage / MiB, before.Budget / MiB);
    Times background, paging, opened, serialized, front[4], lock, committed, enqueue, placed, refill, release;
    auto idle = d.create(drawable, false);
    std::atomic<bool> ready = false;
    std::jthread worker([&](std::stop_token stop) {
        while (mode != Load::idle && !stop.stop_requested()) {
            const auto start = Clock::now();
            if (mode == Load::mapping) d.section(opened);
            else if (mode == Load::queue || mode == Load::locked_queue) {
                // Keep this short. Some capture drivers leak handles per queue.
                if (background.values.size() == 6) break;
                D3D12_COMMAND_QUEUE_DESC desc{};
                desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
                ComPtr<ID3D12CommandQueue> queue;
                std::unique_lock guard(d.metal, std::defer_lock);
                if (mode == Load::locked_queue) guard.lock();
                const auto begin = Clock::now();
                check(d.gpu->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "queue");
                serialized.add(begin);
            }
            else {
                const bool staged = mode == Load::staging || mode == Load::locked_staging;
                std::unique_lock guard(d.metal, std::defer_lock);
                if (mode == Load::locked_staging) guard.lock();
                const auto begin = Clock::now();
                auto p = d.create(buffer, mode == Load::async, staged);
                if (staged) {
                    void* data;
                    D3D12_RANGE none{};
                    check(p->Map(0, &none, &data), "map upload");
                    p->Unmap(0, &none);
                }
                serialized.add(begin);
                if (guard.owns_lock()) guard.unlock();
                if (mode == Load::async) {
                    guard.lock();
                    const auto request = Clock::now();
                    d.resident(p.Get());
                    paging.add(request);
                    const auto ticket = d.value;
                    guard.unlock();
                    d.drain(ticket);
                }
            }
            background.add(start);
            ready = true;
        }
    });
    while (mode != Load::idle && !ready) std::this_thread::yield();
    ComPtr<ID3D12Heap> slab;
    UINT64 cursor = MiB;
    const auto end = Clock::now() + std::chrono::milliseconds(900);
    for (unsigned i = 0; i < 1200 && Clock::now() < end; ++i) {
        for (unsigned j = 0; j < 4; ++j) {
            const auto path = (i+j) % 4;
            ComPtr<ID3D12Resource> p;
            const auto start = Clock::now();
            std::unique_lock guard(d.metal);
            lock.add(start);
            if (path == 3) p = idle; // lower bound for reusing an idle drawable
            else if (path == 2) {
                const auto layout = d.gpu->GetResourceAllocationInfo(0, 1, &sampled);
                if (layout.SizeInBytes > MiB || layout.Alignment != 65536) std::exit(2);
                if (cursor + layout.SizeInBytes > MiB) {
                    guard.unlock();
                    const auto begin = Clock::now();
                    const D3D12_HEAP_DESC desc{MiB, local, 65536, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES |
                        D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT};
                    check(d.gpu->CreateHeap(&desc, IID_PPV_ARGS(slab.ReleaseAndGetAddressOf())), "slab");
                    guard.lock();
                    d.resident(slab.Get());
                    refill.add(begin);
                    cursor = 0;
                }
                guard.unlock();
                const auto begin = Clock::now();
                check(d.gpu->CreatePlacedResource(slab.Get(), cursor, &sampled, D3D12_RESOURCE_STATE_COMMON,
                    nullptr, IID_PPV_ARGS(&p)), "small placed");
                placed.add(begin);
                cursor += layout.SizeInBytes;
                guard.lock();
            } else {
                guard.unlock();
                const auto begin = Clock::now();
                p = d.create(path ? drawable : sampled, true);
                if (!path) committed.add(begin);
                guard.lock();
                const auto request = Clock::now();
                d.resident(p.Get());
                if (!path) enqueue.add(request);
            }
            const auto ticket = d.value;
            guard.unlock();
            front[path].add(start);
            if (path != 3) d.drain(ticket); // bound in-flight memory, excluded from create time
            const auto drop = Clock::now();
            p.Reset();
            if (!path) release.add(drop);
        }
    }
    worker.request_stop();
    worker.join();
    d.drain(d.value);
    front[0].report("small");
    front[1].report("drawable");
    front[2].report("slab");
    front[3].report("idle-ref");
    lock.report("enter-lock");
    committed.report("small-create");
    enqueue.report("small-enqueue");
    release.report("small-release");
    placed.report("place");
    refill.report("refill");
    background.report("worker-cycle");
    serialized.report("worker-create");
    paging.report("worker-enqueue");
    opened.report("worker-open");
    std::fflush(stdout);
}
}

int main(int argc, char** argv) {
    Device d;
    std::vector<ComPtr<ID3D12Heap>> pressure;
    if (argc == 2) {
        D3D12_FEATURE_DATA_ARCHITECTURE arch{};
        check(d.gpu->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof(arch)), "architecture");
        if (arch.UMA) return 2;
        const auto limit = std::strtoull(argv[1], nullptr, 10);
        const D3D12_HEAP_DESC desc{64 * MiB, local, 65536, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
        while (pressure.size() < limit / 64) {
            const auto i = d.info();
            MEMORYSTATUSEX status{sizeof(status)};
            if (!GlobalMemoryStatusEx(&status) || status.ullAvailPageFile < 4096 * MiB ||
                i.CurrentUsage + desc.SizeInBytes + 512 * MiB > i.Budget) break;
            ComPtr<ID3D12Heap> heap;
            if (FAILED(d.gpu->CreateHeap(&desc, IID_PPV_ARGS(&heap)))) break;
            pressure.push_back(std::move(heap));
        }
        std::printf("held %zu MiB\n", pressure.size() * 64);
    }
    trial(d, Load::idle, "idle");
    trial(d, Load::committed, "committed");
    trial(d, Load::async, "async");
    trial(d, Load::mapping, "mapping");
    trial(d, Load::staging, "upload");
    trial(d, Load::locked_staging, "upload-under-lock");
    trial(d, Load::locked_queue, "queue-under-lock");
    trial(d, Load::queue, "queue");
}
