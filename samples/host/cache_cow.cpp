// Shared-region mapping regression using an unmodified, signed device cache.
// Only the disposable GuestMemory views are changed. No guest is executing.
#include "shared_cache.h"
#include "layout.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #test, error.c_str()); return 1; } } while (0)

int wmain(int argc, wchar_t** argv) {
    using namespace ipa;
    std::string error;
    DyldCache cache;
    CHECK(argc == 2 && cache.open(argv[1], error));
    GuestMemory reference, first, second;
    CommPages boot, isolated;
    CHECK(boot.map(first) && isolated.map(reference));
    constexpr auto config = layout::kCommPage + 0x108;
    CHECK(first.load<uint32_t>(config) == 0 && reference.load<uint32_t>(config) == 0);
    boot.set_multiuser_config(0x80000001);
    CHECK(boot.map(second));
    CHECK(first.load<uint32_t>(config) == 0x80000001 && second.load<uint32_t>(config) == 0x80000001);
    boot.set_multiuser_config(42);
    CHECK(first.load<uint32_t>(config) == 42 && second.load<uint32_t>(config) == 42);
    CHECK(reference.load<uint32_t>(config) == 0);
    for (auto page : {layout::kCommPage, layout::kCommPageRO}) {
        CHECK(!first.store<uint64_t>(page, 0));
        CHECK(!first.protect(page, GuestMemory::kPage, kProtRead | kProtWrite));
        CHECK(!first.map(page, GuestMemory::kPage, kProtWrite, "overwrite", true));
        CHECK(!first.unmap(page, GuestMemory::kPage));
        CHECK(first.permits(page, GuestMemory::kPage, kProtRead));
    }
    std::puts("commpage: two tasks, late join, boot isolation and read-only maximum verified");
    SharedCacheStats base, one, two;
    constexpr auto policy = SignaturePolicy::Development;
    CHECK(!_putenv_s("IPA_CACHE_EAGER", "1"));
    CHECK(map_shared_cache(reference, cache, base, error, policy) && !base.cow_bytes);
    CHECK(!_putenv_s("IPA_CACHE_EAGER", ""));
    std::string other_error;
    bool mapped = false;
    bool ok;
    {
        // The cache that supplied the templates is gone before the first fault.
        DyldCache source;
        CHECK(source.open(argv[1], error));
        std::thread parallel([&] { mapped = map_shared_cache(second, source, two, other_error, policy); });
        ok = map_shared_cache(first, source, one, error, policy);
        parallel.join();
    }
    if (!mapped) error = other_error;
    CHECK(ok && mapped && one.cow_bytes && two.cow_bytes == one.cow_bytes);
    CHECK(one.reused + two.reused == one.cow_bytes);
    for (const auto& result : {one, two}) {
        CHECK(base.auth_pointers == result.auth_pointers && base.plain_pointers == result.plain_pointers);
        CHECK(base.bytes == result.bytes && base.mappings == result.mappings);
    }
    constexpr auto page = GuestMemory::kPage;
    constexpr int rw = kProtRead | kProtWrite;
    uint64_t bytes = 0, mutable_page = 0, protected_page = 0;
    for (const auto& m : cache.mappings()) {
        if (!m.slide_info_size || !m.size) continue;
        const auto va = m.address;
        auto region = first.region_at(va);
        CHECK(region && region->cache_template && region->sparse && region->prot == m.init_prot);
        CHECK(first.object_identity(va) != second.object_identity(va));
        CHECK(!first.permits(va, m.size, kProtExec));
        const auto initial = first.residency(va, m.size);
        CHECK(initial && !initial->empty() && initial->front() == 0 && initial->back() == 0);
        // Race two different map locks on the same pristine page. Check all
        // of it, including the last slide chain, immediately after publication.
        const auto matches = [&](GuestMemory& mem) {
            return mem.resolve_fastmem_fault(va, false) && !std::memcmp(mem.ptr(va), reference.ptr(va), page);
        };
        bool peer;
        std::thread reader([&] { peer = matches(second); });
        const bool local = matches(first);
        reader.join();
        CHECK(local && peer);
        CHECK(first.check(va, m.size, kProtRead));
        CHECK(!std::memcmp(first.ptr(va), reference.ptr(va), size_t(m.size)));
        CHECK(second.load<uint8_t>(va + m.size - 1) == reference.load<uint8_t>(va + m.size - 1));
        if (m.size >= 4*page && (m.max_prot & kProtWrite)) {
            if (m.init_prot & kProtWrite) mutable_page = va + page;
            else protected_page = va + page;
        }
        bytes += m.size;
    }
    CHECK(bytes == one.cow_bytes && mutable_page && protected_page);
    {
        // The first HW_USERMEM query can precede the asynchronous scan
        // of the shared region. A locked clean cache page is resident now.
        std::optional<Region> at;
        for (const auto& m : cache.mappings()) {
            auto region = first.region_at(m.address);
            if (region && region->shared_cache_file_id && (region->prot & kProtRead)) {
                at = region;
                break;
            }
        }
        CHECK(at && !at->cache_template);
        CHECK(!first.wire_pages(at->start, page, true) && !second.wire_pages(at->start, page, true));
        GuestMemory::VmPageCounts wired;
        CHECK(first.count_vm_pages(wired, true) && second.count_vm_pages(wired, true));
        CHECK(wired.wired == 1);
        GuestMemory::VmPageCounts full;
        CHECK(first.count_vm_pages(full) && second.count_vm_pages(full));
        GuestMemory::add_cache_pages(full);
        CHECK(full.wired == wired.wired);
        CHECK(!first.wire_pages(at->start, page, false) && !second.wire_pages(at->start, page, false));
    }
    {
        // Isolate just one mapping to check the physical counts without
        // including any of the system's other shared cache pages.
        const auto region = first.region_at(mutable_page);
        CHECK(region && region->cache_template);
        GuestMemory left, right;
        const auto at = region->start;
        GuestMemory::FileView view{at, 4 * page, nullptr, 0, rw, rw, 0, region->cache_template};
        CHECK(!left.map_cache_views({view, view}, "dyld-cache"));
        CHECK(left.map_cache_views({view}, "dyld-cache") && right.map_cache_views({view}, "dyld-cache"));
        CHECK(left.load<uint8_t>(at) == reference.load<uint8_t>(at));
        CHECK(right.load<uint8_t>(at) == reference.load<uint8_t>(at));
        GuestMemory::VmPageCounts counts;
        CHECK(left.count_vm_pages(counts) && right.count_vm_pages(counts));
        CHECK(counts.active == 1 && counts.external == 1 && !counts.wired && !counts.zero_fills);
        CHECK(!right.wire_pages(at, page, true));
        counts = {};
        CHECK(left.count_vm_pages(counts) && right.count_vm_pages(counts));
        CHECK(!counts.active && !counts.external && counts.wired == 1);
        CHECK(!left.wire_pages(at, page, true));
        GuestMemory::VmPageCounts shared_wires;
        CHECK(left.count_vm_pages(shared_wires, true) && right.count_vm_pages(shared_wires, true));
        CHECK(shared_wires.wired == 1);
        CHECK(!left.wire_pages(at, page, false));
        CHECK(!right.wire_pages(at, page, false));
        const auto original = reference.load<uint8_t>(at + page - 1);
        CHECK(original && left.store<uint8_t>(at + page - 1, *original ^ 255));
        CHECK(right.load<uint8_t>(at + page - 1) == original);
        counts = {};
        CHECK(left.count_vm_pages(counts) && right.count_vm_pages(counts));
        CHECK(counts.active == 2 && counts.external == 1 && !counts.wired);
        CHECK(!left.wire_pages(at, page, true) && !right.wire_pages(at, page, true));
        GuestMemory::VmPageCounts private_wires, full;
        CHECK(left.count_vm_pages(private_wires, true) && right.count_vm_pages(private_wires, true));
        CHECK(left.count_vm_pages(full) && right.count_vm_pages(full));
        CHECK(private_wires.wired == 2 && full.wired == 2 && !full.active);
        CHECK(!left.wire_pages(at, page, false) && !right.wire_pages(at, page, false));
        const auto hole = at + 2 * page;
        CHECK(left.unmap(hole, page));
        int current, maximum;
        std::string unsupported;
        CHECK(!left.remap_copy(hole, at, page, false, current, maximum, unsupported) && unsupported.empty());
        const auto copy = left.region_at(hole);
        CHECK(copy && !copy->cache_template && left.load<uint8_t>(hole + page - 1) == (*original ^ 255));
        CHECK(left.store<uint8_t>(hole + page - 1, *original) && left.load<uint8_t>(at + page - 1) != original);
        CHECK(right.map(at, page, rw, "vm_map", true) && right.load<uint64_t>(at) == 0);
        CHECK(left.unmap(at, 4 * page, true) && right.unmap(at, 4 * page, true));
        std::puts("shared page counts, wire, private tail, remap and fixed overwrite verified");
    }
    for (uint64_t at : {mutable_page, protected_page}) {
        const auto value = reference.load<uint64_t>(at);
        CHECK(value && first.load<uint64_t>(at) == value && second.load<uint64_t>(at) == value);
        const uint64_t changed = ~*value;
        if (at == protected_page) CHECK(!first.store(at, changed));
        CHECK(first.protect(at, page, kProtRead) && !first.store(at, changed));
        CHECK(first.write_force(at, &changed, sizeof changed) && first.load<uint64_t>(at) == changed);
        CHECK(!first.store(at, *value) && second.load<uint64_t>(at) == value);
        CHECK(first.protect(at, page, kProtNone) && !first.load<uint64_t>(at));
        CHECK(first.protect(at, page, rw) && first.load<uint64_t>(at) == changed);
        CHECK(first.store(at, changed ^ 1) && second.load<uint64_t>(at) == value);
        CHECK(second.protect(at + page, page, rw) && second.store(at + page, changed));
        CHECK(first.load<uint64_t>(at + page) == reference.load<uint64_t>(at + page));
        CHECK(first.unmap(at, page) && !first.load<uint64_t>(at));
        CHECK(first.map(at, page, rw, "vm_map", true) && first.load<uint64_t>(at) == 0);
        CHECK(first.store(at, changed) && second.load<uint64_t>(at) == value);
        CHECK(first.load<uint64_t>(at - 8) == reference.load<uint64_t>(at - 8));
    }
    std::atomic<unsigned> failures{0};
    std::thread readers[8];
    const auto address = mutable_page + 2 * page;
    for (auto& thread : readers) thread = std::thread([&] {
        if (second.load<uint64_t>(address) != reference.load<uint64_t>(address)) ++failures;
    });
    for (auto& thread : readers) thread.join();
    CHECK(!failures);
    for (const auto& m : cache.mappings()) if (m.size) {
        CHECK(first.unmap(m.address, m.size, true) && !first.region_at(m.address));
        CHECK(second.unmap(m.address, m.size, true) && !second.region_at(m.address));
    }
    std::printf("verified %llu rebased bytes, concurrent reuse, private writes, protections, replacement and detach\n",
                static_cast<unsigned long long>(bytes));
    return 0;
}
