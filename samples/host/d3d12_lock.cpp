// Standalone host probe. Link as for d3d12-surface-probe (no guest or window).
#define NOMINMAX
#include "d3d12_metal.h"
#include "guest_memory.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string_view>
#include <thread>

namespace {
using Clock = std::chrono::steady_clock;
using Lock = ipa::MetalGraphics::MetalLock;
constexpr auto automatic = ipa::MetalGraphics::kAutomaticPlacement;
constexpr uint64_t address = 0x10000;
constexpr IPAMetalTextureDescriptor rgba{2,70,512,512,1,1,1,1,5};

// Force one collision per iteration. The reader asks for the lock as the
// producer starts the selected operation. Acknowledge outside the lock so
// reacquisition by the producer cannot starve the reader across iterations.
template<class Prepare, class Operation, class Cleanup>
void measure(const char* name, unsigned count, ipa::MetalGraphics& gpu, bool split,
             Prepare prepare, Operation operation, Cleanup cleanup) {
    std::mutex mutex;
    std::atomic<unsigned> request{}, done{UINT_MAX};
    std::vector<double> waits(count);
    std::jthread reader([&](std::stop_token stop) {
        done.store(0, std::memory_order_release);
        for (unsigned i = 1; i <= count; ++i) {
            while (request.load(std::memory_order_acquire) != i) {
                if (stop.stop_requested()) return;
                YieldProcessor();
            }
            const auto begin = Clock::now();
            {
                Lock lock(mutex);
                const auto acquired = Clock::now();
                if (!gpu.max_buffer_length()) std::terminate();
                waits[i-1] = std::chrono::duration<double,std::micro>(acquired - begin).count();
            }
            done.store(i, std::memory_order_release);
        }
    });
    while (done.load(std::memory_order_acquire) != 0) YieldProcessor();
    double elapsed = 0;
    for (unsigned i = 1; i <= count; ++i) {
        Lock lock(mutex);
        const auto input = prepare();
        request.store(i, std::memory_order_release);
        const auto start = Clock::now();
        const auto result = operation(input, split ? &lock : nullptr);
        elapsed += std::chrono::duration<double,std::micro>(Clock::now() - start).count();
        if (!result || !lock.owns_lock()) throw std::runtime_error("resource or lock lost");
        lock.unlock();
        while (done.load(std::memory_order_acquire) != i) YieldProcessor();
        lock.lock();
        cleanup(result);
    }
    reader.join();
    std::sort(waits.begin(), waits.end());
    std::printf("%-10s %-6s n=%u wait_us p50=%.3f p90=%.3f max=%.3f op_avg_us=%.3f\n",
                name, split ? "split" : "locked", count, waits[(count-1)/2],
                waits[(count*9-1)/10], waits.back(), elapsed/count);
}
}

int main(int argc, char** argv) try {
    const bool verify = argc == 2 && std::string_view(argv[1]) == "--verify";
    ipa::GuestMemory mem;
    ipa::MetalGraphics gpu;
    std::printf("adapter=%s\n", gpu.adapter_name().c_str());
    constexpr auto bytes = rgba.width * rgba.height * 4;
    if (!mem.map(address, bytes, ipa::kProtRead | ipa::kProtWrite, "Metal lock probe")) return 2;
    const auto nothing = [] { return 0; };
    const auto release = [&](uint64_t id) { gpu.release(id); };
    const auto texture = [&] { return gpu.create_texture(rgba); };
    for (int i = 0; i < 64; ++i) release(texture());
    for (bool split : {false,true,true,false}) {
        // Exercise both lock paths in the suite without running the benchmark.
        const unsigned repeats = verify ? 4 : 1000, heaps = verify ? 4 : 200;
        measure("texture", repeats, gpu, split, nothing,
                [&](int, Lock* lock) { return gpu.create_texture(rgba, 0, automatic, lock); }, release);
        measure("private", repeats, gpu, split, nothing,
                [&](int, Lock* lock) { return gpu.new_buffer(bytes, 0, 0, mem, 0, automatic, lock); }, release);
        measure("heap", heaps, gpu, split, nothing,
                [&](int, Lock* lock) { return gpu.new_heap(bytes, false, lock); }, release);
        uint64_t contents;
        if (auto id = gpu.new_mapped_buffer(bytes, contents, mem)) {
            release(id);
            measure("mapped", heaps, gpu, split, nothing,
                    [&](int, Lock* lock) { return gpu.new_mapped_buffer(bytes, contents, mem, lock); }, release);
        }
        measure("release", repeats, gpu, split, texture,
                [&](uint64_t id, Lock* lock) { gpu.release(id, lock); return id; }, [](uint64_t) {});
        measure("no-copy", repeats, gpu, split, nothing,
                [&](int, Lock* lock) { return gpu.new_buffer(bytes, address, 1, mem, 0, automatic, lock); }, release);
        if (gpu.allocated_size() || gpu.retired_objects()) throw std::runtime_error("resources still live");
    }
    // Two concurrent producers must still publish distinct, ordered handles.
    {
        std::mutex publication;
        uint64_t last = 0;
        auto produce = [&] {
            for (int i = 0; i < 256; ++i) {
                Lock held(publication);
                auto id = gpu.create_texture(rgba, 0, automatic, &held);
                if (id <= last) std::terminate();
                last = id;
                gpu.release(id, &held);
            }
        };
        std::jthread other(produce);
        produce();
    }
    // Timed CPU uploads. Drain outside the timed section and reuse the
    // same upload arena, including once before recording any samples.
    for (UINT width : {64u, 256u, 512u, 503u}) {
        auto desc = rgba;
        desc.width = width;
        const auto id = gpu.create_texture(desc);
        std::vector<uint8_t> expected(width * desc.height * 4);
        for (size_t i = 0; i < expected.size(); ++i) expected[i] = uint8_t(i ^ (i >> 11));
        if (!mem.write(address, expected.data(), expected.size())) return 9;
        std::vector<double> elapsed;
        for (int batch = 0; batch <= (verify ? 1 : 32); ++batch) {
            for (int j = 0; j < 16; ++j) {
                const auto start = Clock::now();
                gpu.transfer(id, {0,0,0,width,desc.height,1,0,0,address,width*4,0}, mem, true);
                const auto us = std::chrono::duration<double,std::micro>(Clock::now() - start).count();
                if (batch && j) elapsed.push_back(us);
            }
            gpu.read(id, {0,0,1,1,0,4});
        }
        if (gpu.read(id, {0,0,width,desc.height,0,width*4}) != expected) return 10;
        release(id);
        std::sort(elapsed.begin(), elapsed.end());
        std::printf("upload %ux%u n=%zu us p50=%.3f p90=%.3f\n", width, desc.height, elapsed.size(),
                    elapsed[elapsed.size()/2], elapsed[elapsed.size()*9/10]);
    }
    // Completing a later ticket first must leave both textures retired
    // until the earlier copy and the upload it consumes are finished.
    const auto queue = gpu.new_queue();
    std::mutex mutex;
    Lock lock(mutex);
    for (unsigned i = 1; i <= 64; ++i) {
        const auto src = gpu.create_texture(rgba, 0, automatic, &lock);
        const auto dst = gpu.create_texture(rgba, 0, automatic, &lock);
        if (!src || src >= dst || !mem.store(address, i)) return 3;
        gpu.transfer(src, {0,0,0,rgba.width,rgba.height,1,0,0,address,rgba.width*4,0}, mem, true);
        IPAMetalCommand cmd{};
        cmd.kind = IPAMetalCopyTexture;
        cmd.image_copy = {src,dst,0,0,0,0,{},{},{rgba.width,rgba.height,1}};
        const auto ticket = gpu.schedule(queue, {&cmd,1}, mem) & ~IPAMetalTicketWritesShared;
        gpu.release(src, &lock);
        if (!gpu.retired_objects()) return 4;
        const auto extra = gpu.create_texture(rgba, 0, automatic, &lock);
        cmd.image_copy.source = dst;
        cmd.image_copy.destination = extra;
        const auto newer = gpu.schedule(queue, {&cmd,1}, mem) & ~IPAMetalTicketWritesShared;
        gpu.release(extra, &lock);
        gpu.complete(newer, mem, &lock);
        if (gpu.retired_objects() < 2) return 8;
        gpu.complete(ticket, mem, &lock);
        if (!lock.owns_lock() || gpu.retired_objects()) return 5;
        const auto pixels = gpu.read(dst, {0,0,1,1,0,4});
        if (pixels.size() != 4 || pixels[0] != i) return 6;
        gpu.release(dst, &lock);
        if (gpu.allocated_size()) return 7;
    }
    release(queue);
    const auto parent = gpu.create_texture(rgba, 0, automatic, &lock);
    const auto size = gpu.allocated_size();
    const auto view = gpu.new_texture_view(parent, {rgba});
    if (!size || gpu.allocated_size() != size) return 11;
    gpu.release(parent, &lock);
    if (gpu.allocated_size() != size) return 12;
    gpu.release(view, &lock);
    const auto heap = gpu.new_heap(bytes, true, &lock);
    const auto placed = gpu.new_buffer(bytes, 0, 0, mem, heap, 0);
    if (!placed || gpu.allocated_size() != bytes) return 13;
    gpu.release(placed, &lock);
    gpu.release(heap, &lock);
    if (gpu.allocated_size()) return 14;
    std::puts("upload, release before completion and readback passed");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
