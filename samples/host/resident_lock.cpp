// Run with scripts/dev/resident_lock.py. Isolate the map part of each trap:
// no Mach ports, scheduler or JIT time in these measurements.
#include "guest_memory.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <thread>

using ipa::GuestMemory;
using Clock = std::chrono::steady_clock;
constexpr uint64_t page = GuestMemory::kPage, large = 0x40000000, bytes = 96 << 20;
constexpr uint64_t buffer = 0x20000000, object = GuestMemory::kFileViewBase;

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

struct Samples {
    std::vector<double> values;
#ifdef IPA_TRACE_MAP_LOCKS
    std::vector<double> waits;
#endif
    template<class F> void measure(F f) {
#ifdef IPA_TRACE_MAP_LOCKS
        ipa::map_wait_ns = 0;
#endif
        const auto start = Clock::now();
        f();
        values.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
#ifdef IPA_TRACE_MAP_LOCKS
        waits.push_back(ipa::map_wait_ns / 1000.);
#endif
    }
    static void percentiles(const char* name, std::vector<double>& values) {
        std::sort(values.begin(), values.end());
        const auto n = values.size();
        CHECK(n);
        std::printf("%s n=%zu p50=%.3f p99=%.3f max=%.3f us >=500us=%zu\n", name, n,
                    values[n/2], values[n*99/100], values.back(),
                    size_t(values.end() - std::lower_bound(values.begin(), values.end(), 500.)));
    }
    void report(const char* name) {
        percentiles(name, values);
#ifdef IPA_TRACE_MAP_LOCKS
        percentiles("  wait", waits);
#endif
    }
};

static void compete(bool alias, bool flood) {
    // The old SET_STATE takes both maps in address order. A writer waiting
    // for the second map thus blocks even read access to the first one.
    GuestMemory maps[2];
    auto& app = maps[0];
    auto& peer = maps[1];
    CHECK(app.map(buffer, page, 3, "message"));
    CHECK(app.map(object, page, 3, "vm_map", false, 7, 0, true));
    CHECK(peer.map(large, bytes, 3, "reservation"));
    *peer.ptr(large + page - 1) = 1;
    std::string why;
    uint64_t other = object;
    if (alias) {
        int allowed;
        std::shared_ptr<ipa::MemoryEntryBacking> entry;
        CHECK(!app.export_memory_entry(object, page, 3, false, entry, allowed, why) && entry);
        CHECK(!peer.map_memory_entry(other, page, entry, 0, 3, 3, false, why) && why.empty());
    }
    Samples scans, purge, allocate, message;
    std::atomic<bool> done = false;
    std::thread reader([&] {
        std::array<uint8_t, 128> data{};
        do {
            message.measure([&] {
                CHECK(app.check(buffer, data.size(), 2));
                CHECK(app.write(buffer, data.data(), data.size()));
            });
            std::this_thread::yield();
        } while (!done);
    });
    std::thread sampler([&] {
        for (int i = 0; i < 120; ++i) scans.measure([&] {
            GuestMemory::VmPageCounts counts;
            CHECK(peer.count_vm_pages(counts) && counts.active >= 1);
        });
        done = true;
    });
    int previous = 0;
    do {
        const auto start = Clock::now();
        purge.measure([&] {
            int state = previous ^ 1;
            CHECK(!app.purgable_control(object, 0, state, why) && why.empty() && state == previous);
            previous ^= 1;
        });
        if (alias) {
            int state = -1;
            CHECK(!peer.purgable_control(other, 1, state, why) && state == previous);
        }
        uint64_t addr = 0;
        allocate.measure([&] {
            auto p = peer.map_anywhere(page, buffer, page, large, 3, "vm_map");
            CHECK(p);
            addr = *p;
        });
        CHECK(peer.unmap(addr, page));
        // Bound allocation traffic independently of the cost of sampling.
        // Pass "flood" to also test continuous writers with no idle time.
        if (!flood)
            while (Clock::now() - start < std::chrono::microseconds(50)) std::this_thread::yield();
    } while (!done);
    sampler.join();
    reader.join();
    std::puts(alias ? "exported" : "local");
    scans.report("count_vm_pages");
    purge.report("purgable_control");
    allocate.report("vm_allocate");
    message.report("copy_message.map");
}

static void audit() {
    GuestMemory mem;
    std::vector<uint8_t> data(16 << 20, 1);
    std::string why;
    CHECK(mem.map(large, bytes, 3, "vm_map"));
    CHECK(mem.write(large, data.data(), data.size()));
    CHECK(mem.read(large, data.data(), data.size()));
    auto state_bytes = mem.residency(large, bytes);
    CHECK(state_bytes && state_bytes->size() == bytes / page);
    CHECK((state_bytes->front() & 1) && !(state_bytes->back() & 1));
    CHECK(mem.will_need(large, large + data.size()));
    CHECK(mem.protect(large, data.size(), 1));
    CHECK(mem.protect(large, data.size(), 3));
    if (!mem.wire_pages(large, 2 << 20, true)) CHECK(!mem.wire_pages(large, 2 << 20, false));
    int cur = 0, max = 0;
    CHECK(!mem.remap_copy(buffer, large, data.size(), false, cur, max, why) && why.empty());
    CHECK(mem.unmap(buffer, data.size()));
    CHECK(mem.free_pages(large, large + data.size()).value_or(false));
    CHECK(mem.advise_reusable(large, large + data.size(), 7).value_or(false));
    CHECK(mem.unmap(large, bytes));
    CHECK(mem.map(object, data.size(), 3, "vm_map", false, 7, 0, true));
    CHECK(mem.write(object, data.data(), data.size()));
    GuestMemory::VmPageCounts counts;
    CHECK(mem.count_vm_pages(counts));
    int state = 2;
    CHECK(!mem.purgable_control(object, 0, state, why) && why.empty());
    CHECK(mem.unmap(object, data.size()));
    std::puts("audit OK");
}

// Keep a peer read lock for a known interval, independently of the Windows
// working set and its scheduler. Clipping must not change object identity.
static void peer_reader(int desired) {
    GuestMemory app, peer;
    CHECK(app.map(object, 2 * page, 3, "vm_map", false, 7, 0, true));
    CHECK(app.protect(object, page, 1));
    CHECK(peer.map(buffer, page, 3, "message"));
    auto held = peer.lock_access(buffer, page, 1);
    CHECK(held);
    std::promise<void> started;
    auto waiting = started.get_future();
    Samples set;
    std::thread writer([&] {
        std::string why;
        int state = desired;
        started.set_value();
        set.measure([&] { CHECK(!app.purgable_control(object + page, 0, state, why) && !state && why.empty()); });
        CHECK(!app.purgable_control(object, 1, state, why) && state == desired);
    });
    waiting.wait();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    held.reset();
    writer.join();
    set.report(desired == 1 ? "SET_with_peer_reader" : "EMPTY_with_peer_reader");
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc > 1 && std::string(argv[1]) == "audit") {
        audit();
        return 0;
    }
    compete(false, argc > 1);
    compete(true, argc > 1);
    peer_reader(1);
    peer_reader(2);
    // A late positive working-set result must never charge a new zero page
    // at the same VA. No other page in the final reservation was touched.
    GuestMemory mem;
    CHECK(mem.map(large, bytes, 3, "reservation"));
    Samples alone;
    for (int i = 0; i < 120; ++i) alone.measure([&] {
        uint64_t virt, resident;
        CHECK(mem.resident_size(virt, resident) && virt == bytes && resident == 0);
    });
    alone.report("resident_size_idle");
    std::atomic<bool> done = false;
    std::thread scan([&] {
        do {
            uint64_t virt, resident;
            CHECK(mem.resident_size(virt, resident) && virt == bytes && resident <= bytes);
        } while (!done);
    });
    for (unsigned i = 0; i < 300; ++i) {
        const auto at = large + (i % 12) * (8 << 20);
        *mem.ptr(at + 4096) = 1;
        CHECK(mem.map(at, page, 3, "replacement", true));
    }
    done = true;
    scan.join();
    uint64_t virt, resident;
    CHECK(mem.resident_size(virt, resident) && virt == bytes && resident == 0);
    *mem.ptr(large + 8192) = 1;
    CHECK(mem.resident_size(virt, resident) && resident == page);
    std::puts("remap OK");
}
