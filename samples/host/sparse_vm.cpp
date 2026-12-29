// Windows commit charge is independent of a guest's reserved address space.
#include "guest_memory.h"
#include "layout.h"
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <thread>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static uint64_t committed(const ipa::GuestMemory& memory, uint64_t start, uint64_t size) {
    uint64_t bytes = 0;
    uint8_t* end = memory.ptr(start + size);
    for (auto* p = memory.ptr(start); p < end;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(p, &info, sizeof info)) return UINT64_MAX;
        auto* next = static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize;
        if (next > end) next = end;
        if (info.State == MEM_COMMIT) bytes += next - p;
        p = next;
    }
    return bytes;
}

// Exercise only checked accesses (e.g. kernel copyin and the translator's
// fetch callback), never the JIT's direct guest loads and stores.
static int checked_access(bool benchmark) {
    using namespace ipa;
    constexpr uint64_t page = GuestMemory::kPage, base = layout::kMmapBase;
    constexpr int rw = kProtRead | kProtWrite;
    GuestMemory memory;
    constexpr uint64_t count = 2048;
    for (uint64_t i=0; i<count; ++i) {
        const auto a = base + 2*i*page;
        CHECK(memory.map(a,page,rw,"checked access"));
        CHECK(memory.store<uint32_t>(a,uint32_t(1+i)));
    }
    if (benchmark) {
        constexpr unsigned calls = 262144;
        for (unsigned span : {1u,16u,2048u}) {
            uint64_t sum = 0;
            const auto start = std::chrono::steady_clock::now();
            for (unsigned i=0; i<calls; ++i) {
                const uint64_t a = base + 2*page*((i*149)%span);
                const auto v = memory.read_atomic(a,4);
                CHECK(v);
                sum += *v;
            }
            const auto us = std::chrono::duration<double,std::micro>(std::chrono::steady_clock::now()-start).count();
            CHECK(sum == uint64_t(calls)*(span+1)/2);
            std::printf("checked span=%u calls=%u sum=%llu us=%.3f\n",span,calls,(unsigned long long)sum,us);
        }
        return 0;
    }
    GuestMemory other;
    CHECK(other.map(base,page,rw,"second map") && other.store<uint32_t>(base,999));
    uint32_t word = 0;
    for (unsigned i=0; i<32; ++i) {
        CHECK(memory.read_atomic(base,4) == 1 && other.read_atomic(base,4) == 999);
        CHECK(!memory.fetch_instructions(base,&word,1));
        CHECK(!memory.load<uint32_t>(base+page-2) && !memory.store<uint32_t>(base+page-2,21));
        CHECK(!memory.check(base+page,1,kProtRead));
        CHECK(memory.protect(base,page,kProtExec|kProtRead));
        CHECK(memory.fetch_instructions(base,&word,1) && word == 1);
        CHECK(!memory.store<uint32_t>(base,2) && !memory.lock_access(base,4,kProtWrite));
        CHECK(memory.protect(base,page,kProtNone) && !memory.load<uint32_t>(base));
        CHECK(!memory.fetch_instructions(base,&word,1) && !memory.read_atomic(base,4));
        CHECK(memory.unmap(base,page) && !memory.check(base,1,kProtRead));
        CHECK(memory.map(base,page,rw,"replacement") && memory.load<uint32_t>(base) == 0);
        CHECK(memory.store<uint32_t>(base,1));
    }
    // The reading thread must also see a protection change by another writer.
    std::atomic<unsigned> phase{0};
    bool correct = false;
    std::thread reader([&] {
        correct = memory.read_atomic(base,4) == 1;
        phase.store(1);
        while (phase.load() == 1) std::this_thread::yield();
        correct = correct && !memory.read_atomic(base,4) && !memory.lock_access(base,4,kProtRead);
    });
    while (!phase.load()) std::this_thread::yield();
    const bool changed = memory.protect(base,page,kProtNone);
    phase.store(2);
    reader.join();
    CHECK(changed && correct);
    std::puts("checked VM: 2048 regions, two maps, cross-page, fetch, replacement and remote protection verified");
    return 0;
}

int main(int argc, char** argv) {
    if (argc==2 && !std::strcmp(argv[1],"--benchmark-checked")) return checked_access(true);
    if (argc==2 && !std::strcmp(argv[1],"--verify-checked")) return checked_access(false);
    using namespace ipa;
    GuestMemory memory;
    constexpr uint64_t gib = uint64_t{1} << 30, size = 36 * gib, page = GuestMemory::kPage;
    const auto base = memory.map_anywhere(size, layout::kMmapBase, 2 * gib, layout::kJumboMapEnd,
                                          kProtNone, "vm_map");
    CHECK(base && !(*base % (2 * gib)));
    const uint64_t start = *base, mid = start + size / 2, last = start + size - page;
    CHECK(!committed(memory, start, size));
    CHECK(!memory.store<uint8_t>(start, 1));
    CHECK(memory.protect(start, size, kProtRead | kProtWrite));
    CHECK(memory.permits(start, size, kProtRead | kProtWrite));
    CHECK(!committed(memory, start, size));
    bool a = false, b = false;
    std::thread t([&]{ a = memory.store<uint8_t>(start, 17); });
    b = memory.store<uint8_t>(start + 1, 20);
    t.join();
    CHECK(a && b && memory.store<uint8_t>(mid, 18) && memory.store<uint8_t>(last, 19));
    CHECK(committed(memory, start, size) == 3 * page);
    CHECK(memory.task_usage().virtual_size == size && memory.task_usage().internal == 3 * page);
    CHECK(memory.protect(start, size, kProtNone) && !memory.load<uint8_t>(mid));
    CHECK(memory.protect(start, size, kProtRead));
    CHECK(memory.load<uint8_t>(start) == 17 && memory.load<uint8_t>(last) == 19);
    CHECK(!memory.store<uint8_t>(mid, 0) && memory.load<uint8_t>(mid) == 18);
    CHECK(memory.unmap(mid, page) && !memory.load<uint8_t>(mid));
    CHECK(memory.map(mid, page, kProtRead | kProtWrite, "vm_map", true));
    CHECK(memory.load<uint8_t>(mid) == 0 && memory.load<uint8_t>(start + 1) == 20);
    CHECK(memory.unmap(start, size) && !committed(memory, start, size));
    constexpr uint64_t shared_size = gib / 4;
    const int rw = kProtRead | kProtWrite;
    CHECK(memory.map(start, shared_size, rw, "vm_map"));
    uint64_t shared = start + shared_size, old = start + page, donor = shared + page;
    int current = 0, maximum = 0;
    std::string unsupported;
    CHECK(memory.store<uint8_t>(old, 17));
    CHECK(!memory.remap_shared(shared, old, page, false, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(shared) == 17);
    CHECK(memory.map(donor, page, rw, "vm_map") && memory.store<uint8_t>(donor, 91));
    CHECK(!memory.remap_copy(old, donor, page, true, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(old) == 91 && memory.load<uint8_t>(shared) == 17);
    CHECK(memory.store<uint8_t>(old, 54) && memory.load<uint8_t>(shared) == 17 && memory.load<uint8_t>(donor) == 91);
    // The copy overlaps the shared pages it replaces.
    uint64_t pair = donor + page;
    CHECK(memory.store<uint8_t>(old + page, 61) && memory.store<uint8_t>(old + 2 * page, 62));
    CHECK(!memory.remap_shared(pair, old + page, 2 * page, false, current, maximum, unsupported) && unsupported.empty());
    CHECK(!memory.remap_copy(old + 2 * page, old + page, 2 * page, true, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(old + 2 * page) == 61 && memory.load<uint8_t>(old + 3 * page) == 62);
    CHECK(memory.load<uint8_t>(pair) == 61 && memory.load<uint8_t>(pair + page) == 62);
    CHECK(memory.store<uint8_t>(old + page, 63) && memory.load<uint8_t>(pair) == 63 && memory.load<uint8_t>(old + 2 * page) == 61);
    // Reusable pages keep their place in the object.
    CHECK(memory.advise_reusable(start, start + page, 7) == true);
    CHECK(memory.store<uint8_t>(start, 5) && memory.load<uint8_t>(start) == 5);
    // A read-only object has one section view for every page.
    uint64_t constant = pair + 2 * page, second_view = constant + page;
    const uint8_t seven = 7;
    CHECK(memory.map(constant, page, kProtRead, "vm_map", false, kProtRead) && memory.write_force(constant, &seven, 1));
    CHECK(!memory.remap_shared(second_view, constant, page, false, current, maximum, unsupported) && unsupported.empty());
    GuestMemory::VmPageCounts before, after;
    CHECK(memory.load<uint8_t>(constant) == 7 && memory.load<uint8_t>(second_view) == 7 && memory.count_vm_pages(before));
    CHECK(!memory.remap_copy(constant, donor, page, true, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(constant) == 91 && memory.load<uint8_t>(second_view) == 7);
    CHECK(memory.count_vm_pages(after) && after.active == before.active + 1);
    std::puts("private copies replace shared pages without changing their other mappings");
    CHECK(memory.unmap(start, shared_size) && memory.unmap(shared, second_view + page - shared));
    // Copy an untouched second chunk. Faults must use the original source
    // bounds even when the extracted entry is shorter than the mapping.
    constexpr uint64_t chunk = 16 * page;
    CHECK(memory.map(start, 2 * chunk, rw, "vm_map"));
    CHECK(memory.store<uint8_t>(start, 73));
    CHECK(!memory.remap_copy(shared, start + chunk, chunk, false, current, maximum, unsupported) && unsupported.empty());
    CHECK(memory.load<uint8_t>(shared + chunk - 1) == 0 && memory.load<uint8_t>(start) == 73);
    CHECK(memory.store<uint8_t>(start + chunk, 55) && memory.load<uint8_t>(shared) == 0);
    CHECK(memory.unmap(start, 2 * chunk) && memory.unmap(shared, chunk));
    // Removing permanent pages drops all wire depths but reserves the VA.
    CHECK(memory.map(start, 2 * page, rw, "vm_map", false, rw, 0, false, true));
    CHECK(!memory.wire_pages(start, 2 * page, true) && !memory.wire_pages(start, 2 * page, true));
    CHECK(memory.unmap(start, page));
    GuestMemory::VmPageCounts one_wire, no_wires;
    CHECK(memory.count_vm_pages(one_wire, true) && one_wire.wired == 1);
    int error = 0;
    CHECK(!memory.map(start + page, page, rw, "vm_map", true, rw, 0, false, false, &error) && error == 3);
    CHECK(memory.count_vm_pages(no_wires, true) && !no_wires.wired);
    CHECK(memory.permits(start, 2 * page, kProtNone) && !memory.permits(start + page, page, kProtRead));
    CHECK(memory.unmap(start, 2 * page, true));
    // A permanent entry splits the zap list: both ordinary pages are
    // removed despite KERN_NO_SPACE. Retire code and retain device bytes.
    constexpr int rx = kProtRead | kProtExec;
    CHECK(memory.map(start, page, rx, "vm_map"));
    CHECK(memory.map(start + page, page, rx, "vm_map", false, rx, 0, false, true));
    CHECK(memory.map(start + 2 * page, page, rw, "vm_map"));
    CHECK(memory.store<uint8_t>(start + 2 * page, 37));
    auto held = memory.hold_for_device(start + 2 * page, page);
    unsigned removed = 0;
    memory.executable_removed = [&](uint64_t at, uint64_t length) {
        if (at == start && length == page) removed |= 1;
        if (at == start + page && length == page) removed |= 2;
    };
    CHECK(!memory.map(start, 3 * page, rw, "vm_map", true, rw, 0, false, false, &error) && error == 3);
    memory.executable_removed = {};
    CHECK(removed == 3 && !memory.region_at(start) && !memory.permits(start + page, page, kProtExec));
    CHECK(memory.map(start + 2 * page, page, rw, "vm_map"));
    uint8_t retained = 0;
    CHECK(held && memory.device_read(held.get(), start + 2 * page, &retained, 1) && retained == 37);
    held.reset();
    CHECK(memory.unmap(start, 3 * page, true));
    // The template can be opened for COW, but the next section rejects
    // PAGE_READWRITE. A failed write must not leave fastmem writable.
    {
        GuestMemory cache;
        const auto text = GuestMemory::kCacheBase;
        CHECK(cache.write_force(text + 1, nullptr, 0));
        std::shared_ptr<void> first(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(page), nullptr), CloseHandle);
        std::shared_ptr<void> second(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READONLY, 0, DWORD(page), nullptr), CloseHandle);
        CHECK(first && second);
        CHECK(cache.map_cache_views({{text, page, nullptr, 0, kProtRead, rw, 0, std::make_shared<CacheTemplate>(first)},
                                     {text + page, page, second.get(), 0, kProtRead, kProtRead, 1}}, "dyld-cache"));
        const uint16_t value = 0xabcd;
        CHECK(!cache.write_force(text + page - 1, &value, sizeof value));
        MEMORY_BASIC_INFORMATION info{};
        CHECK(VirtualQuery(cache.ptr(text), &info, sizeof info) && info.Protect == PAGE_READONLY);
        CHECK(cache.load<uint16_t>(text + page - 1) == 0);
    }
    // A wired page in the range keeps its contents; the others become reusable.
    CHECK(memory.map(start, 3 * page, rw, "vm_map") && memory.store<uint8_t>(start + page, 44));
    CHECK(memory.wire_pages(start + page, page, true) == 0);
    const auto reusable = memory.advise_reusable(start, start + 3 * page, 7);
    std::printf("reusable with a wired page: %d, wired byte %u\n", reusable ? int(*reusable) : -1, unsigned(memory.load<uint8_t>(start + page).value_or(0)));
    CHECK(reusable == true && memory.load<uint8_t>(start + page) == 44);
    CHECK(memory.wire_pages(start + page, page, false) == 0 && memory.unmap(start, 3 * page));
    uint64_t jit = 0, second = UINT64_MAX;
    CHECK(memory.map_jit(size, layout::kMainImage, layout::kAppMapEnd, 7, 64, jit) == 12);
    constexpr uint64_t jit_size = gib / 2 + 2 * page, span = jit_size - 3 * page;
    CHECK(!memory.map_jit(jit_size, layout::kMainImage, layout::kJumboMapEnd, 7, 64, jit));
    CHECK(jit >= layout::kMainImage && jit + page <= layout::kJumboMapEnd && !(jit % page));
    CHECK(memory.region_at(jit)->alias == 64 && memory.permits(jit, page, kProtExec));
    CHECK(memory.map_jit(page, layout::kMainImage, layout::kJumboMapEnd, 7, 64, second) == 22);
    uint64_t alias = 0, again = 0;
    CHECK(memory.store<uint8_t>(jit + page, 17));
    CHECK(!memory.remap_shared(alias, jit + page, span, false, current, maximum, unsupported,
                               true, true, page - 1, layout::kJumboMapEnd) && unsupported.empty());
    CHECK(current == 7 && maximum == 7 && committed(memory, alias, span) == 0);
    CHECK(memory.load<uint8_t>(alias) == 17);
    CHECK(memory.store<uint8_t>(alias + span - page, 42) && memory.load<uint8_t>(jit + span) == 42);
    CHECK(committed(memory, alias, span) == 2 * page && committed(memory, jit, jit_size) == 2 * page);
    GuestMemory::VmPageCounts physical;
    CHECK(memory.count_vm_pages(physical) && physical.active == 2 && !physical.wired);
    CHECK(memory.task_usage().internal == 4 * page);
    CHECK(!memory.wire_pages(jit + page, page, true) && !memory.wire_pages(alias, page, true));
    physical = {};
    CHECK(memory.count_vm_pages(physical) && physical.active == 1 && physical.wired == 1);
    CHECK(!memory.wire_pages(alias, page, false) && !memory.wire_pages(jit + page, page, false));
    CHECK(memory.protect(alias, page, kProtRead) && !memory.store<uint8_t>(alias, 22));
    CHECK(!memory.remap_shared(again, alias, page, false, current, maximum, unsupported,
                               true, true, 0, layout::kJumboMapEnd));
    CHECK(current == kProtRead && maximum == 7 && memory.store<uint8_t>(jit + page, 19));
    CHECK(memory.unmap(jit, jit_size) && memory.unmap(alias, span));
    CHECK(memory.load<uint8_t>(again) == 19 && memory.unmap(again, page));
    std::puts("sparse JIT alias and re-alias share first-touch pages and survive source removal");
    CHECK(memory.map_jit(page, layout::kMainImage, layout::kJumboMapEnd, 7, 64, second) == 22 && second == UINT64_MAX);
    std::puts("JIT map succeeded once, second request rejected before and after unmap");
    std::printf("36 GiB virtual, initial commit 0, three touched pages %llu bytes, final commit 0\n",
                static_cast<unsigned long long>(3 * page));
}
