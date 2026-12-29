// Link against the runner's ipa_d3d12 and guest memory, with the Agility SDK.
#include "d3d12_metal.h"
#include "guest_memory.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <thread>

int main() try {
    ipa::GuestMemory memory;
    constexpr uint64_t address = 0x10000;
    if (!memory.map(address, 65536, ipa::kProtRead | ipa::kProtWrite, "texture probe")) return 1;
    ipa::MetalGraphics metal;
    std::mutex mutex;
    std::unique_lock lock(mutex);
    const IPAMetalTextureDescriptor info{2,70,128,128,1,1,1,1,1};
    auto make = [&](bool pooled = true) {
        const auto id = metal.create_texture(info, 0, metal.kAutomaticPlacement, pooled ? &lock : nullptr);
        if (!id) throw std::runtime_error("texture allocation");
        return id;
    };
    // More than four pages live together; release original handles, retain
    // views, and check both the upload and the untouched part of each image.
    std::array<uint64_t, 80> views{};
    for (unsigned i = 0; i < views.size(); ++i) {
        auto id = make();
        views[i] = metal.new_texture_view(id, {info});
        if (!memory.store<uint32_t>(address, i+1)) return 2;
        metal.transfer(id, {0,0,0,1,1,1,0,0,address,4,0}, memory, true);
        metal.release(id, &lock);
    }
    if (metal.allocated_size() != metal.texture_layout(info).size * views.size()) return 3;
    for (size_t i = views.size(); i--;) {
        auto bytes = metal.read(views[i], {0,0,128,128,0,512});
        if (bytes.size() != 65536 || bytes[0] != i+1 ||
            std::any_of(bytes.begin()+1, bytes.end(), [](auto b) { return b != 0; })) return 4;
        metal.release(views[i], &lock);
    }
    if (metal.allocated_size()) return 5;
    const auto a = make(), b = make();
    metal.attach_surface(a, address, 512, memory);
    metal.attach_surface(b, address, 512, memory);
    if (metal.allocated_size() != metal.texture_layout(info).size) return 6;
    metal.release(a, &lock);
    if (metal.read(b, {0,0,1,1,0,4}).at(0) != views.size()) return 7;
    metal.release(b, &lock);
    auto id = make();
    try { metal.make_aliasable(id); return 8; } catch (const std::invalid_argument&) {}
    metal.discard(id, memory);
    metal.release(id, &lock);

    // Race three first submissions on distinct queues, then exceed the pool.
    std::array<uint64_t, 9> queues{};
    for (auto& q : queues) q = metal.new_queue();
    lock.unlock();
    std::barrier<> start(4);
    std::atomic<unsigned> finished = 0;
    auto submit = [&](int index) {
        start.arrive_and_wait();
        std::unique_lock guard(mutex);
        for (int j = index; j < 9; j += 3) {
            const auto ticket = metal.schedule(queues[j], {}, memory, &guard);
            metal.complete(ticket, memory, &guard);
        }
        ++finished;
    };
    std::jthread x(submit, 0), y(submit, 1), z(submit, 2);
    start.arrive_and_wait();
    unsigned concurrent = 0;
    while (finished != 3 && concurrent < 1024) {
        lock.lock();
        const auto texture = make();
        metal.release(texture, &lock);
        lock.unlock();
        ++concurrent;
    }
    x.join();
    y.join();
    z.join();
    std::printf("%u allocations during first submissions\n", concurrent);
    lock.lock();
    // Release the source before completion; the GPU must still copy its bytes.
    const auto src = make(), dst = make();
    metal.transfer(src, {0,0,0,128,128,1,0,0,address,512,0}, memory, true);
    IPAMetalCommand copy{};
    copy.kind = IPAMetalCopyTexture;
    copy.image_copy = {src,dst,0,0,0,0,{},{},{128,128,1}};
    const auto ticket = metal.schedule(queues[0], {&copy,1}, memory, &lock);
    metal.release(src, &lock);
    metal.complete(ticket, memory, &lock);
    if (metal.read(dst, {0,0,1,1,0,4}).at(0) != views.size()) return 9;
    metal.release(dst, &lock);
    for (auto q : queues) metal.release(q, &lock);
    std::puts("80 views, partial uploads, surface alias, discard, 9 queues and deferred copy passed");

    // Single thread: a null lock forces the nested committed path. Both
    // variants still hold the process mutex on entry and return.
    using Clock = std::chrono::steady_clock;
    std::array<std::vector<double>,2> times;
    for (int block = 0; block < 32; ++block) {
        const bool pooled = (block % 4 == 1 || block % 4 == 2);
        for (int i = 0; i < 64; ++i) {
            const auto begin = Clock::now();
            const auto texture = make(pooled);
            times[pooled].push_back(std::chrono::duration<double, std::micro>(Clock::now()-begin).count());
            metal.release(texture, &lock);
        }
    }
    for (auto& row : times) {
        std::sort(row.begin(), row.end());
        std::printf("%s n=%zu p50=%.2f p99=%.2f max=%.2f us\n", &row == &times[0] ? "committed" : "placed",
            row.size(), row[(row.size()-1)/2], row[row.size()-1-row.size()/100], row.back());
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 10;
}
