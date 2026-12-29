// Link against ipa_d3d12 as for d3d12_lock_probe. Run in the build directory.
#define NOMINMAX
#include <d3d12_pipeline_library.h>
#include "guest_memory.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <fstream>
#include <thread>

namespace ipa {
struct MetalPipelineProbe {
    static auto pipeline(MetalGraphics& gpu, uint64_t id) { return gpu.pipelines_.at(id).get(); }
    static auto compute(MetalGraphics& gpu, uint64_t id) { return gpu.functions_.at(id)->compute_state.Get(); }
    static auto library(MetalGraphics& gpu) { return gpu.library_; }
    static void resident(MetalGraphics& gpu) { gpu.when_resident(gpu.read_queue_.Get()); }
    static bool paging(MetalGraphics& gpu) { return bool(gpu.paging_device_); }
    static HRESULT enqueue(MetalGraphics& gpu, Microsoft::WRL::ComPtr<ID3D12Resource>& resource) {
        // The allocation is already complete. Time just the paging request.
        return gpu.create_resident(resource,nullptr,[](auto) { return S_OK; });
    }
    static bool empty(MetalGraphics& gpu) { return gpu.pipeline_cache_.empty(); }
#ifndef IPA_PROBE_BASE
    // Force a dependency instead of relying on driver latency for overlap.
    // A follower must see the builder's failure, then a fresh call can retry.
    static void failures() {
        MetalGraphics::Builds<int> jobs;
        std::mutex mutex;
        static std::atomic<int> waiting{};
        host_wait_changed = [](bool enter) { waiting += enter ? 1 : -1; };
        std::atomic<int> calls{}, errors{};
        std::atomic<bool> finish{};
        auto client = [&] {
            std::unique_lock lock(mutex);
            try {
                MetalGraphics::build_pipeline(jobs, {1}, &lock, [&]() -> int {
                    ++calls;
                    while (!finish) YieldProcessor();
                    throw std::runtime_error("probe");
                });
            } catch (const std::runtime_error&) {
                if (lock.owns_lock()) ++errors;
            }
        };
        std::jthread a(client), b(client);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!waiting && std::chrono::steady_clock::now() < deadline) YieldProcessor();
        if (!waiting) std::terminate();
        {
            std::unique_lock lock(mutex);
            if (MetalGraphics::build_pipeline(jobs, {2}, &lock, [] { return 2; }) != 2) std::terminate();
        }
        finish = true;
        a.join(); b.join();
        host_wait_changed = nullptr;
        std::unique_lock lock(mutex);
        if (waiting || calls != 1 || errors != 2 || !jobs.empty() ||
            MetalGraphics::build_pipeline(jobs, {1}, &lock, [] { return 1; }) != 1) std::terminate();
    }
#endif
};
}

namespace {
using namespace ipa;
using Clock = std::chrono::steady_clock;
using Lock = MetalGraphics::MetalLock;
double us(Clock::time_point start) {
    return std::chrono::duration<double,std::micro>(Clock::now() - start).count();
}
void require(bool ok) {
    if (!ok) throw std::runtime_error("Metal pipeline probe check failed");
}
std::vector<uint8_t> compile(const std::string& source, const char* profile) {
    Microsoft::WRL::ComPtr<ID3DBlob> binary, error;
    if (FAILED(D3DCompile(source.data(),source.size(),nullptr,nullptr,nullptr,"main",profile,0,0,&binary,&error)))
        throw std::runtime_error(error ? static_cast<char*>(error->GetBufferPointer()) : "D3DCompile");
    auto* first = static_cast<uint8_t*>(binary->GetBufferPointer());
    return {first,first+binary->GetBufferSize()};
}
uint64_t graphics(MetalGraphics& gpu, const IPAMetalPipelineInfo& info, Lock& lock) {
#ifdef IPA_PROBE_BASE
    return gpu.new_pipeline(info);
#else
    return gpu.new_pipeline(info, &lock);
#endif
}
void compute(MetalGraphics& gpu, uint64_t fn, Lock& lock) {
#ifdef IPA_PROBE_BASE
    gpu.prepare_compute(fn);
#else
    gpu.prepare_compute(fn, &lock);
#endif
}
uint64_t schedule(MetalGraphics& gpu, uint64_t queue, std::span<const IPAMetalCommand> batch, GuestMemory& mem, Lock& lock) {
#ifdef IPA_PROBE_BASE
    return gpu.schedule(queue,batch,mem) & ~IPAMetalTicketWritesShared;
#else
    return gpu.schedule(queue,batch,mem,&lock) & ~IPAMetalTicketWritesShared;
#endif
}

// Signal under the mutex. Measure time to the first opportunity to enter,
// separately from the full operation, which can include unlocked driver work.
struct Collision {
    MetalGraphics& gpu;
    std::mutex mutex;
    std::atomic<int> step{0};
    double wait = 0;
    std::jthread reader;
    explicit Collision(MetalGraphics& g) : gpu(g), reader([this](std::stop_token stop) {
        step.store(1);
        while (!stop.stop_requested()) {
            if (step.load() != 2) { YieldProcessor(); continue; }
            auto start = Clock::now();
            {
                Lock lock(mutex);
                wait = us(start);
                if (!gpu.max_buffer_length()) std::terminate();
            }
            step.store(1);
        }
    }) {}
    template<class F> void run(const char* name, F work) {
        while (step.load() != 1) YieldProcessor();
        Lock lock(mutex);
        const auto start = Clock::now();
        step.store(2);
        work(lock);
        const double elapsed = us(start);
        lock.unlock();
        while (step.load() != 1) YieldProcessor();
        std::printf("%s wall_us=%.1f wait_us=%.1f\n",name,elapsed,wait);
    }
};

void stress(MetalGraphics& gpu, IPAMetalPipelineInfo info, uint64_t kernel) {
    std::barrier sync(3);
    std::mutex mutex;
    uint64_t ids[3]{};
    auto client = [&](unsigned i) {
        for (unsigned round = 0; round < 32; ++round) {
            auto spec = info;
            spec.layouts[30].rate = round + 1;
            sync.arrive_and_wait();
            {
                Lock lock(mutex);
                ids[i] = graphics(gpu,spec,lock);
                compute(gpu,kernel,lock);
                require(lock.owns_lock() && MetalPipelineProbe::compute(gpu,kernel));
            }
            sync.arrive_and_wait();
            if (!i) {
                Lock lock(mutex);
                for (unsigned j = 1; j < 3; ++j) {
                    require(ids[j] != ids[0] && ids[j] != ids[j-1]);
#ifndef IPA_PROBE_BASE
                    require(MetalPipelineProbe::pipeline(gpu,ids[j]) == MetalPipelineProbe::pipeline(gpu,ids[0]));
#endif
                }
                for (auto id : ids) gpu.release(id);
            }
        }
    };
    std::jthread a(client,0), b(client,1);
    client(2);
}
}

int main() try {
    GuestMemory mem;
    constexpr uint64_t base = 0x10000, addr = base + 0x4000;
    require(mem.map(base, 32 << 20, kProtRead | kProtWrite, "pipeline probe"));
    const auto start = Clock::now();
    MetalGraphics gpu;
    std::printf("device wall_us=%.1f adapter=%s\n",us(start),gpu.adapter_name().c_str());
    Collision test(gpu);
    const auto dir = std::filesystem::current_path() / ("pipeline-probe-" + std::to_string(GetCurrentProcessId()) +
                                                     "-" + std::to_string(Clock::now().time_since_epoch().count()));
    require(std::filesystem::create_directory(dir));
    test.run("open-empty",[&](Lock&) { gpu.open_pipeline_library(dir); });
    auto library = MetalPipelineProbe::library(gpu);
    const auto before = Clock::now();
    auto vs = compile("float4 main(uint i:SV_VertexID):SV_Position {return float4(i==1?3:-1,i==2?3:-1,0,1);}","vs_5_1");
    auto ps = compile("Texture2D<float4> t:register(t0); float4 main():SV_Target {return t.Load(int3(0,0,0));}","ps_5_1");
    auto cs = compile("RWByteAddressBuffer b:register(u0,space1); [numthreads(1,1,1)] void main(){b.Store(0,7);}","cs_5_1");
    std::printf("fixture-compile wall_us=%.1f\n",us(before));
    auto vertex = gpu.new_function("vs","vs_5_1","",std::string(64,'1'),vs,{});
    auto fragment = gpu.new_function("ps","ps_5_1","",std::string(64,'2'),ps,{{MetalShaderBinding::Texture,0}});
    auto kernel = [&] { return gpu.new_function("cs","cs_5_1","",std::string(64,'3'),cs,{{MetalShaderBinding::Buffer,0,0,true}}); };
    IPAMetalPipelineInfo info{};
    info.vertex = vertex; info.fragment = fragment; info.samples = info.rasterization = 1;
    info.clip_distances = 255; info.colors[0] = {70,15};
    uint64_t pipe = 0, other = 0;
    test.run("graphics",[&](Lock& lock) { pipe = graphics(gpu,info,lock); });
    require(pipe != 0);
    test.run("same-key",[&](Lock& lock) { other = graphics(gpu,info,lock); });
    gpu.release(other);
    auto fn = kernel();
    test.run("compute",[&](Lock& lock) { compute(gpu,fn,lock); });
    test.run("compute-hit",[&](Lock& lock) { compute(gpu,fn,lock); });
    if (library) {
        const auto serial = Clock::now();
        std::vector<uint8_t> bytes;
        {
            std::lock_guard guard(library->mutex);
            bytes.resize(library->library->GetSerializedSize());
            require(SUCCEEDED(library->library->Serialize(bytes.data(),bytes.size())));
        }
        std::printf("serialize wall_us=%.1f bytes=%zu\n",us(serial),bytes.size());
        std::ofstream out(library->path,std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
        out.close();
        require(bool(out));
        MetalGraphics reload;
        test.run("open-warm",[&](Lock&) { reload.open_pipeline_library(dir); });
        require(MetalPipelineProbe::library(reload) && !MetalPipelineProbe::library(reload)->loaded.empty());
        auto warm = info;
        warm.vertex = reload.new_function("vs","vs_5_1","",std::string(64,'1'),vs,{});
        warm.fragment = reload.new_function("ps","ps_5_1","",std::string(64,'2'),ps,{{MetalShaderBinding::Texture,0}});
        test.run("library-hit",[&](Lock& lock) { require(graphics(reload,warm,lock) != 0); });
        std::filesystem::remove(library->path);
    }
    std::filesystem::remove(dir);
    const IPAMetalTextureDescriptor tile{2,70,64,64,1,1,1,1,5}, big{2,70,2048,2048,1,1,1,1,5};
    auto src = gpu.create_texture(tile), dst = gpu.create_texture(tile);
    auto target = gpu.create_texture(big);
    test.run("resident-wait",[&](Lock&) { MetalPipelineProbe::resident(gpu); });
    test.run("discard",[&](Lock&) { gpu.discard(target,mem); });
    test.run("upload-16M",[&](Lock&) { gpu.transfer(target,{0,0,0,2048,2048,1,0,0,addr,8192,0},mem,true); });
    test.run("read-16M",[&](Lock&) { gpu.read(target,{0,0,2048,2048,0,8192}); });
    require(mem.store(addr,0xff00ff00u));
    gpu.transfer(src,{0,0,0,64,64,1,0,0,addr,256,0},mem,true);
    IPAMetalDraw draw{};
    draw.pipeline = pipe; draw.color[0] = dst; draw.stages[1].textures[0] = src;
    draw.count = draw.primitive = 3; draw.instances = 1;
    draw.viewport[2] = draw.viewport[3] = draw.scissor[2] = draw.scissor[3] = 64; draw.viewport[5] = 1;
    const auto queue = gpu.new_queue();
    auto submit = [&](const char* label, size_t count) {
        require(mem.store(base,draw));
        IPAMetalCommand packet{}; packet.kind = IPAMetalRasterDraw; packet.draw_address = base;
        std::vector<IPAMetalCommand> packets(count,packet);
        uint64_t ticket;
        test.run(label,[&](Lock& lock) { ticket = schedule(gpu,queue,packets,mem,lock); });
        test.run("complete",[&](Lock& lock) { gpu.complete(ticket,mem,&lock); });
    };
    submit("first-draw",1);
    require(gpu.read(dst,{0,0,1,1,0,4}) == std::vector<uint8_t>({0,255,0,255}));
    draw.winding = 1;
    submit("variant",1);
    submit("warm-draw",1);
    submit("first-256",256);
    submit("warm-256",256);
    {
        constexpr uint64_t size = 4 << 20;
        auto host = gpu.new_buffer(size,addr,0,mem), local = gpu.new_buffer(size,0,0,mem);
        require(host && local);
        IPAMetalCommand batch[2]{};
        batch[0].kind = IPAMetalCopyBuffer;
        batch[0].copy = {host,local,0,0,size,0};
        batch[1].kind = IPAMetalRasterDraw;
        batch[1].draw_address = base;
        for (auto label : {"first-4M","warm-4M"}) {
            uint64_t ticket;
            test.run(label,[&](Lock& lock) { ticket = schedule(gpu,queue,batch,mem,lock); });
            gpu.complete(ticket,mem);
        }
        gpu.release(host);
        gpu.release(local);
    }
    const auto layer = gpu.new_layer();
    double when;
    for (auto label : {"first-present","warm-present"})
        test.run(label,[&](Lock& lock) { gpu.present(layer,target,nullptr,nullptr,when,lock); });
    if (MetalPipelineProbe::paging(gpu)) {
        D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER,0,16 << 20,1,1,1,DXGI_FORMAT_UNKNOWN,
                                 {1,0},D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        Microsoft::WRL::ComPtr<ID3D12Resource> resource;
        require(SUCCEEDED(gpu.device()->CreateCommittedResource(&props,D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT,&desc,
                          D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&resource))));
        test.run("enqueue-16M",[&](Lock&) { require(SUCCEEDED(MetalPipelineProbe::enqueue(gpu,resource))); });
        test.run("after-enqueue",[&](Lock&) { MetalPipelineProbe::resident(gpu); });
        gpu.submit(queue,{},mem);
    }
    {
        constexpr auto kind = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        D3D12_DESCRIPTOR_HEAP_DESC desc{kind,1};
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> from, to;
        require(SUCCEEDED(gpu.device()->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&from))));
        desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        desc.NumDescriptors = 4096;
        require(SUCCEEDED(gpu.device()->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&to))));
        D3D12_SHADER_RESOURCE_VIEW_DESC view{DXGI_FORMAT_R8G8B8A8_UNORM,D3D12_SRV_DIMENSION_TEXTURE2D,
                                             D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        view.Texture2D.MipLevels = 1;
        const auto origin = from->GetCPUDescriptorHandleForHeapStart();
        gpu.device()->CreateShaderResourceView(nullptr,&view,origin);
        auto dest = to->GetCPUDescriptorHandleForHeapStart();
        const auto stride = gpu.device()->GetDescriptorHandleIncrementSize(kind);
        test.run("descriptor-4096",[&](Lock&) {
            for (unsigned i = 0; i < desc.NumDescriptors; ++i, dest.ptr += stride)
                gpu.device()->CopyDescriptorsSimple(1,dest,origin,kind);
        });
    }
    // Distinct function handles with identical code. A fresh handle forces
    // lazy preparation on every trial without perturbing the driver cache.
    auto buffer = gpu.new_buffer(4096,addr,0,mem);
    for (auto label : {"lazy-first","lazy-warm"}) {
        IPAMetalDispatch dispatch{};
        dispatch.function = kernel();
        dispatch.bindings.buffers[0].handle = buffer;
        for (int axis = 0; axis < 3; ++axis) dispatch.groups[axis] = dispatch.grid[axis] = 1;
        require(mem.store(addr,0u) && mem.store(base,dispatch));
        IPAMetalCommand packet{}; packet.kind = IPAMetalDispatchCall; packet.draw_address = base;
        uint64_t ticket;
        test.run(label,[&](Lock& lock) { ticket = schedule(gpu,queue,{&packet,1},mem,lock); });
        gpu.complete(ticket,mem);
        require(mem.load<unsigned>(addr) == 7u);
        gpu.release(dispatch.function);
    }
    gpu.release(buffer);
    require(mem.store(base,draw));
    test.reader.request_stop();
    test.reader.join();
    stress(gpu,info,kernel());
#ifndef IPA_PROBE_BASE
    MetalPipelineProbe::failures();
    {
        Lock lock(test.mutex);
        auto second = graphics(gpu,info,lock);
        require(MetalPipelineProbe::pipeline(gpu,second) == MetalPipelineProbe::pipeline(gpu,pipe));
        IPAMetalCommand packet{}; packet.kind = IPAMetalRasterDraw; packet.draw_address = base;
        auto ticket = gpu.schedule(queue,{&packet,1},mem) & ~IPAMetalTicketWritesShared;
        gpu.release(pipe);
        gpu.release(second);
        require(MetalPipelineProbe::empty(gpu) && gpu.retired_objects());
        gpu.complete(ticket,mem,&lock);
        require(!gpu.retired_objects());
    }
#endif
    std::puts("PASS");
} catch (const std::exception& e) {
    std::fprintf(stderr,"%s\n",e.what());
    return 1;
}
