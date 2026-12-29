// Standalone probe. Link like d3d12_pipeline.cpp, never into the runner.
#define NOMINMAX
#include <d3d12_pipeline_library.h>
#include "guest_memory.h"
#include <d3dcompiler.h>
#include <cstdio>
#include <cstdlib>
#include <semaphore>
#include <thread>
#include <utility>

// Fail just the next allocation by this caller, not the driver's workers.
static thread_local bool fail_next;
void* operator new(size_t size) {
    if (std::exchange(fail_next, false)) throw std::bad_alloc();
    if (auto p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

namespace ipa {
struct MetalPipelineProbe {
    static inline std::binary_semaphore paused{0}, resume{0};
    static void gate(bool entering) {
        if (!entering) return;
        paused.release();
        if (!resume.try_acquire_for(std::chrono::seconds(10))) std::terminate();
    }
    static void await_pause() {
        if (!paused.try_acquire_for(std::chrono::seconds(10))) std::terminate();
    }
    static void check(bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
        if (!ok) ++failures;
    }
    static inline int failures = 0;
    static void compute(MetalGraphics& gpu, std::mutex& mutex) {
        constexpr char source[] = "[numthreads(1,1,1)] void main(){}";
        Microsoft::WRL::ComPtr<ID3DBlob> bytes;
        if (FAILED(D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,"main","cs_5_1",0,0,&bytes,nullptr)))
            throw std::runtime_error("compile");
        const auto* data = static_cast<const uint8_t*>(bytes->GetBufferPointer());
        const std::string digest(64,'a');
        auto kernel = [&] { return gpu.new_function("cs","cs_5_1","",digest,{data,data+bytes->GetBufferSize()},{}); };
        auto a = kernel(), b = kernel();
        gpu.prepare_compute(a);
        const auto first = gpu.functions_.at(a);
        const auto second = gpu.functions_.at(b);
        // Model A's completed task immediately before its entry is erased.
        std::vector<uint8_t> key(digest.begin(),digest.end());
        key.resize(key.size()+2*sizeof(uint64_t)); // two empty range tables
        std::promise<MetalGraphics::ComputeState> old;
        gpu.compute_builds_.emplace(key,old.get_future().share());
        host_wait_changed = gate;
        std::jthread waiter([&] {
            std::unique_lock lock(mutex);
            gpu.prepare_compute(b,&lock);
        });
        await_pause();
        old.set_value({first->compute_root,first->compute_state});
        std::unique_lock lock(mutex);
        gpu.compute_builds_.erase(key);
        gpu.prepare_compute(b,&lock);
        auto published = second->compute_state;
        if (published.Get()==first->compute_state.Get()) throw std::runtime_error("driver interned both PSOs");
        lock.unlock();
        resume.release();
        waiter.join();
        host_wait_changed = nullptr;
        check(second->compute_state.Get()==published.Get(),"late compute waiter preserves published PSO");
        gpu.release(a);
        gpu.release(b);
    }
    static void tickets(MetalGraphics& gpu, GuestMemory& mem, std::mutex& mutex) {
        const auto queue = gpu.new_queue();
        const auto ticket = gpu.schedule(queue,{},mem) & ~IPAMetalTicketWritesShared;
        const auto tex = gpu.create_texture({2,70,64,64,1,1,1,1,5});
        bool failed = false;
        fail_next = true;
        try { gpu.release(tex); } catch (const std::bad_alloc&) { failed = true; }
        fail_next = false;
        check(failed && gpu.textures_.contains(tex),"failed retirement preserves live texture");
        if (gpu.textures_.contains(tex)) gpu.release(tex);
        // Interrupt the first wait before touching the list. Even the
        // unfixed probe never dereferences a recycled command list.
        struct Interrupt {};
        host_wait_changed = [](bool enter) { gate(enter); if (enter) throw Interrupt{}; };
        std::jthread waiter([&] {
            std::unique_lock lock(mutex);
            try { gpu.complete(ticket,mem,&lock); } catch (const Interrupt&) {
                if (!lock.owns_lock()) std::terminate();
            }
        });
        await_pause();
        bool rejected = false;
        {
            std::unique_lock lock(mutex);
            try { gpu.complete(ticket,mem); }
            catch (const std::invalid_argument&) { rejected = true; }
        }
        resume.release();
        waiter.join();
        host_wait_changed = nullptr;
        check(rejected,"duplicate completion rejected");
        if (rejected) gpu.complete(ticket,mem);
        check(!gpu.retired_objects(),"retirement drains after interrupted wait");
        constexpr uint64_t src = 0x10000, dst = src + 4096;
        if (!mem.map(src,65536,kProtRead | kProtWrite,"audit") || !mem.store(src,123u))
            throw std::runtime_error("map");
        bool invalid = false;
        try { gpu.new_buffer(4096,0,1,mem); }
        catch (const std::invalid_argument&) { invalid = true; }
        check(invalid && gpu.buffers_.empty(),"unreadable initial data rolls back");
        auto in = gpu.new_buffer(4096,0,src,mem);
        auto out = gpu.new_buffer(4096,dst,0,mem);
        IPAMetalCommand cmd{};
        cmd.kind = IPAMetalCopyBuffer;
        cmd.copy = {in,out,0,0,4096,0};
        gpu.submit(queue,{&cmd,1},mem);
        check(mem.load<unsigned>(dst)==123u,"initial buffer copy reaches guest");
        gpu.release(in);
        gpu.release(out);
        gpu.release(queue);
    }
    static void cache(MetalGraphics& gpu) {
        const auto directory = std::filesystem::current_path() / ("audit-" + std::to_string(GetCurrentProcessId()) +
                                "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        if (!std::filesystem::create_directory(directory)) throw std::runtime_error("cache dir");
        gpu.open_pipeline_library(directory);
        auto cache = gpu.library_;
        if (!cache) throw std::runtime_error("pipeline library unavailable");
        cache->dirty = true;
        bool threw = false;
        fail_next = true;
        try { gpu.save_pipeline_library(); } catch (...) { threw = true; }
        fail_next = false;
        std::unique_lock lock(cache->ready_mutex);
        check(!threw && cache->dirty && !cache->saving,"failed save launch is retryable");
        if (threw) return;
        cache->changed = {};
        lock.unlock();
        gpu.save_pipeline_library();
        lock.lock();
        for (int i = 0; cache->saving && i < 500; ++i) {
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            lock.lock();
        }
        check(!cache->saving && !cache->dirty && std::filesystem::file_size(cache->path)>0,"cache retry writes file");
    }
    static void fence(MetalGraphics& gpu) {
        // A probe-owned fence models the removal sentinel without removing the device.
        if (FAILED(gpu.device()->CreateFence(UINT64_MAX,D3D12_FENCE_FLAG_NONE,
                                             IID_PPV_ARGS(gpu.resident_fence_.ReleaseAndGetAddressOf()))))
            throw std::runtime_error("probe fence");
        bool rejected = false;
        try { gpu.when_resident(gpu.read_queue_.Get()); }
        catch (const std::runtime_error&) { rejected = true; }
        check(rejected,"removed residency fence rejected");
    }
};
}

int main() try {
    using namespace ipa;
    GuestMemory mem;
    MetalGraphics gpu;
    std::printf("adapter=%s\n",gpu.adapter_name().c_str());
    std::mutex mutex;
    MetalPipelineProbe::compute(gpu,mutex);
    MetalPipelineProbe::tickets(gpu,mem,mutex);
    MetalPipelineProbe::cache(gpu);
    MetalPipelineProbe::fence(gpu);
    return MetalPipelineProbe::failures ? 1 : 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"probe error: %s\n",e.what());
    return 2;
}
