#include "guest_memory.h"
#include "file_page.h"
#include "layout.h"
#include <atomic>
#include <chrono>

#include <algorithm>
#include <bit>
#include <mutex>
#include <random>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/mman.h>
#endif

namespace ipa {

namespace {

constexpr uint64_t image_base = 0x100000000; // lower bound of the arm64 app map
// Only destruction and a cross-map purge need this lock. Ordinary faults,
// reads, writes and mapping operations retain their existing per-map locks.
std::mutex memory_lifetime_mutex;
std::set<GuestMemory*> live_memories;
// Independent of map lifetime locking: object creation already owns a map
// lock, while a purge takes map locks after pinning their lifetimes.
std::mutex purgeable_registry_mutex;
std::vector<std::weak_ptr<PurgeableObject>> live_purgeable_objects;
std::map<const void*, std::weak_ptr<SharedAnonymousObject>> live_anonymous_objects;

// Objects leave these lists when somebody counts their pages, or here: a weak
// pointer keeps the memory of a dead object, and Apps make thousands of them.
void remember_purgeable(std::vector<std::weak_ptr<PurgeableObject>>& list, const std::shared_ptr<PurgeableObject>& object) {
    if (list.size() == list.capacity()) {
        std::erase_if(list, [](const auto& weak) { return weak.expired(); });
        list.reserve(std::max<size_t>(64, list.size() * 2));
    }
    list.push_back(object);
}

std::shared_ptr<SharedAnonymousObject> anonymous_object_for(const std::shared_ptr<void>& section) {
    std::lock_guard registry(purgeable_registry_mutex);
    auto& weak = live_anonymous_objects[section.get()];
    if (auto object = weak.lock()) return object;
    auto object = std::make_shared<SharedAnonymousObject>();
    object->section = section;
    weak = object;
    return object;
}

void observe_anonymous_range(const std::shared_ptr<SharedAnonymousObject>& object, uint64_t offset, uint64_t size) {
    if (!object) return;
    std::lock_guard lock(object->mutex);
    for (uint64_t page = offset / GuestMemory::kPage, end = (offset + size) / GuestMemory::kPage; page < end; ++page)
        object->observed[page / 64] |= uint64_t{1} << (page % 64);
}

// The object's mutex is held. Native IOSurface accesses bypass GuestMemory,
// so include their actual working-set pages without touching demand-zero RAM.
bool observe_anonymous_host_pages(SharedAnonymousObject& object) {
#ifdef _WIN32
    if (!object.host_view || !object.host_view_size) return true;
    constexpr size_t host_page = 4096;
    PSAPI_WORKING_SET_EX_INFORMATION pages[1024]{};
    uint64_t offsets[1024]{};
    auto* base = static_cast<uint8_t*>(object.host_view.get());
    size_t count = 0;
    auto flush = [&] {
        if (!count) return true;
        if (!QueryWorkingSetEx(GetCurrentProcess(), pages, DWORD(count * sizeof(pages[0])))) return false;
        for (size_t i = 0; i < count; ++i) {
            if (!pages[i].VirtualAttributes.Valid) continue;
            const uint64_t page = offsets[i] / GuestMemory::kPage;
            object.observed[page / 64] |= uint64_t{1} << (page % 64);
        }
        count = 0;
        return true;
    };
    for (uint64_t offset = 0; offset < object.host_view_size; offset += GuestMemory::kPage) {
        const uint64_t page = offset / GuestMemory::kPage;
        const auto word = object.observed.find(page / 64);
        if (word != object.observed.end() && (word->second & (uint64_t{1} << (page % 64)))) continue;
        for (uint64_t inner = 0; inner < GuestMemory::kPage; inner += host_page) {
            offsets[count] = offset + inner;
            pages[count++].VirtualAddress = base + offset + inner;
            if (count == 1024 && !flush()) return false;
        }
    }
    return flush();
#else
    (void)object;
    return true;
#endif
}

void add_anonymous_object_pages(GuestMemory::VmPageCounts& counts, const std::shared_ptr<SharedAnonymousObject>& object) {
    std::lock_guard lock(object->mutex);
    observe_anonymous_host_pages(*object);
    for (const auto& [word, bits] : object->observed) {
        uint64_t pending = bits;
        while (pending) {
            const uint64_t offset = (word * 64 + std::countr_zero(pending)) * GuestMemory::kPage;
            pending &= pending - 1;
            const bool wired = object->wired_offsets.contains(offset);
            auto [seen, added] = counts.object_pages.emplace(std::make_pair(object->section.get(), offset),
                GuestMemory::VmPageCounts::ObjectPage{wired, false});
            if (added) { if (wired) ++counts.wired; else ++counts.active; }
            else if (wired && !seen->second.wired) { seen->second.wired = true; --counts.active; ++counts.wired; }
        }
    }
}

void add_purgeable_object_pages(GuestMemory::VmPageCounts& counts, const std::shared_ptr<PurgeableObject>& object) {
    std::lock_guard object_lock(object->mutex);
    const bool is_volatile = object->state == 1;
    for (uint64_t i = 0; i < object->size / GuestMemory::kPage; ++i) {
        if (!(object->committed[i / 64] & (uint64_t{1} << (i % 64)))) continue;
        const bool wired = object->wired_offsets.contains(i * GuestMemory::kPage);
        auto [seen, added] = counts.object_pages.emplace(std::make_pair(object.get(), i * GuestMemory::kPage),
            GuestMemory::VmPageCounts::ObjectPage{wired, is_volatile && !wired});
        if (!added) {
            if (wired && !seen->second.wired) {
                seen->second.wired = true;
                --counts.active;
                ++counts.wired;
                if (seen->second.purgeable) { --counts.purgeable; seen->second.purgeable = false; }
            }
            continue;
        }
        if (wired) ++counts.wired;
        else ++counts.active;
        if (is_volatile && !wired) ++counts.purgeable;
    }
}
#ifdef _WIN32
DWORD win_prot(int prot) {
    // Guest execute permission is enforced by the JIT's code fetch, the host
    // only needs read/write.
    if (prot & kProtWrite) return PAGE_READWRITE;
    if (prot & kProtRead) return PAGE_READONLY;
    if (prot & kProtExec) return PAGE_READONLY;  // execute-only: JIT reads code via host
    return PAGE_NOACCESS;
}
bool page_views(uint64_t addr) {
    return (addr >= image_base && addr < GuestMemory::kCacheBase) ||
           (addr >= GuestMemory::kCacheEnd && addr < GuestMemory::kSectionBase);
}
// VirtualAlloc2/MapViewOfFile3 placeholder views can be 16 KiB. Keep the
// surrounding private reservations contiguous for ordinary dynarmic fastmem.
template<class Operation>
bool host_ranges(uint8_t* base, uint64_t addr, uint64_t size, Operation operation) {
    while (size) {
        bool in_view_area = page_views(addr);
        uint64_t part = size;
        // The surrounding reservations end at these addresses.
        for (auto boundary : {image_base, GuestMemory::kCacheBase, GuestMemory::kCacheEnd, GuestMemory::kFileViewEnd,
                              GuestMemory::kSectionBase, GuestMemory::kSectionEnd})
            if (addr < boundary) part = std::min(part, boundary - addr);
        const auto rest_of_allocation = [&] {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(base + addr, &info, sizeof info)) return uint64_t(0);
            return std::min<uint64_t>(part, static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize - (base + addr));
        };
        // Views, committed ranges and holes are separate allocations, and no
        // call of Windows goes across the boundary of two of them.
        if (addr >= GuestMemory::kCacheBase && addr < GuestMemory::kCacheEnd && !(part = rest_of_allocation())) return false;
        if (!operation(addr, part, in_view_area)) {
            // A query walks the pages of the allocation, so it is left until a call fails.
            const uint64_t whole = part;
            if (!in_view_area || !(part = rest_of_allocation()) || part == whole || !operation(addr, part, in_view_area)) return false;
        }
        addr += part;
        size -= part;
    }
    return true;
}
bool isolate_placeholder(uint8_t* address, const MEMORY_BASIC_INFORMATION& info) {
    if (info.State != MEM_RESERVE) return false;
    if (info.AllocationBase == address && info.RegionSize == GuestMemory::kPage) return true;
    return VirtualFree(address, GuestMemory::kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE;
}
bool isolate_placeholder(uint8_t* address) {
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(address, &info, sizeof info) && isolate_placeholder(address, info);
}
// Turns exactly this range of placeholders into one: splits at both ends, then
// joins the pieces earlier mappings left behind.
bool isolate_placeholders(uint8_t* address, uint64_t size) {
    uint8_t* const end = address + size;
    unsigned pieces = 0;
    for (uint8_t* a = address; a < end; ++pieces) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(a, &info, sizeof info) || info.State != MEM_RESERVE) return false;
        const uint64_t part = std::min<uint64_t>(end - a, info.RegionSize);
        if ((info.AllocationBase != a || info.RegionSize != part) &&
            !VirtualFree(a, part, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return false;
        a += part;
    }
    return pieces <= 1 || VirtualFree(address, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
}
// One allocation for the whole range. Windows splits it when a part is released.
bool commit_private(uint8_t* address, uint64_t size, DWORD protection = PAGE_READWRITE) {
    return isolate_placeholders(address, size) &&
        VirtualAlloc2(GetCurrentProcess(), address, size, MEM_REPLACE_PLACEHOLDER | MEM_RESERVE | MEM_COMMIT,
                      protection, nullptr, 0) == address;
}
#else
int posix_prot(int prot) {
    int p = PROT_NONE;
    if (prot & kProtRead) p |= PROT_READ;
    if (prot & kProtWrite) p |= PROT_READ | PROT_WRITE;
    if (prot & kProtExec) p |= PROT_READ;
    return p;
}
#endif

}  // namespace

bool GuestMemory::accepts_file_view(uint64_t addr, uint64_t size) {
    // Where the host maps single 16 KiB views (page_views above).
    const auto inside = [&](uint64_t start, uint64_t end) { return addr >= start && addr < end && size <= end - addr; };
    return size && (inside(layout::kMainImage, kCacheBase) || inside(kCacheEnd, kFileViewEnd));
}

#ifdef _WIN32
constexpr uint64_t kHighestSpace = 0x700000000000; // the libraries of Windows are at 0x7ff...
#endif

// Of the range, what Windows has committed.
static uint64_t committed_bytes(const uint8_t* at, uint64_t size) {
    uint64_t sum = 0;
#ifdef _WIN32
    for (const uint8_t* const end = at + size; at < end;) {
        MEMORY_BASIC_INFORMATION part{};
        if (!VirtualQuery(at, &part, sizeof part) || !part.RegionSize) break;
        const auto* next = std::min(end, static_cast<const uint8_t*>(part.BaseAddress) + part.RegionSize);
        if (part.State == MEM_COMMIT) sum += uint64_t(next - at);
        at = next;
    }
#else
    (void)at; (void)size;
#endif
    return sum;
}

static Region::Counted::Kind usage_kind(const Region& r) {
    if (r.tag.starts_with("dyld-cache") || r.tag.starts_with("commpage")) return Region::Counted::skipped;
    if (r.commit_chunk) return Region::Counted::chunked; // only the pieces that were ever touched
    if (r.sparse && !r.file_source) return Region::Counted::marked;
    const bool file = r.file_eof || r.tag.starts_with("mmap:/") || r.tag.starts_with("exec:") || r.tag.starts_with("dyld-pager:");
    return file ? Region::Counted::external : Region::Counted::internal;
}

void RegionMap::add(uint64_t start, const Region& region) {
    auto& counted = const_cast<Region::Counted&>(region.counted);
    counted.kind = usage_kind(region);
    counted.size = region.size;
    try {
        if ((counted.shared = region.anonymous_object.get())) shared.emplace(counted.shared, start);
        if ((counted.purgeable = region.purgeable_object != nullptr)) purgeable.insert(start);
        if (counted.kind == Region::Counted::marked) marked.insert(start);
    } catch (...) {
        if (counted.shared) shared.erase({counted.shared, start});
        if (counted.purgeable) purgeable.erase(start);
        throw;
    }
    if (counted.kind == Region::Counted::skipped) return;
    ++sums.regions;
    sums.virtual_size += counted.size;
    if (counted.kind == Region::Counted::internal) sums.internal += counted.size;
    else if (counted.kind == Region::Counted::external) sums.external += counted.size;
    else if (counted.kind == Region::Counted::chunked) committed += counted.committed = known_ ? *known_ : committed_bytes(base + start, counted.size);
}

void RegionMap::remove(uint64_t start, const Region& region) {
    auto& counted = const_cast<Region::Counted&>(region.counted);
    if (counted.shared) shared.erase({counted.shared, start});
    if (counted.purgeable) purgeable.erase(start);
    if (counted.kind > Region::Counted::skipped) {
        --sums.regions;
        sums.virtual_size -= counted.size;
    }
    if (counted.kind == Region::Counted::internal) sums.internal -= counted.size;
    else if (counted.kind == Region::Counted::external) sums.external -= counted.size;
    else if (counted.kind == Region::Counted::marked) marked.erase(start);
    else if (counted.kind == Region::Counted::chunked) committed -= counted.committed;
    counted.kind = Region::Counted::none;
    counted.shared = nullptr;
    counted.purgeable = false;
    counted.size = counted.committed = 0;
}

std::pair<RegionMap::Map::iterator, bool> RegionMap::emplace(uint64_t start, Region region) {
    const auto result = map_.emplace(start, std::move(region));
    if (result.second) {
        try { add(start, result.first->second); }
        catch (...) { map_.erase(result.first); throw; }
    }
    return result;
}

RegionMap::Map::iterator RegionMap::erase(Map::iterator it) {
    remove(it->first, it->second);
    return map_.erase(it);
}

void RegionMap::merge(RegionMap& others) {
    // Stage the index nodes with the entries, before detaching old views.
    // All four transfers use existing nodes and cannot run out of memory.
    for (const auto& [start, _] : others)
        if (map_.contains(start)) throw std::logic_error("two map entries at one address");
    map_.merge(others.map_);
    marked.merge(others.marked);
    shared.merge(others.shared);
    purgeable.merge(others.purgeable);
    sums.regions += others.sums.regions;
    sums.virtual_size += others.sums.virtual_size;
    sums.internal += others.sums.internal;
    sums.external += others.sums.external;
    committed += others.committed.exchange(0);
    others.sums = {};
}

void RegionMap::clear() {
    map_.clear();
    marked.clear();
    shared.clear();
    purgeable.clear();
    sums = {};
    committed = 0;
}

void RegionMap::recount(Region& region) {
    auto& counted = region.counted;
    if (counted.kind == usage_kind(region) && counted.shared == region.anonymous_object.get() &&
        counted.purgeable == bool(region.purgeable_object)) {
        // A split changes only the length. Keep existing index nodes.
        if (counted.kind != Region::Counted::skipped) sums.virtual_size += region.size - counted.size;
        if (counted.kind == Region::Counted::internal) sums.internal += region.size - counted.size;
        if (counted.kind == Region::Counted::external) sums.external += region.size - counted.size;
        counted.size = region.size;
        if (counted.kind == Region::Counted::chunked) {
            committed -= counted.committed;
            committed += counted.committed = known_ ? *known_ : committed_bytes(base + region.start, counted.size);
        }
        return;
    }
    remove(region.start, region);
    add(region.start, region);
}

void RegionMap::split(Region& left, uint64_t address) {
    Region right = left;
    right.start = address;
    right.size -= address - left.start;
    // Of a large private allocation the shorter part is counted, and the rest is in the other.
    const uint64_t whole = left.counted.committed, first = address - left.start;
    const bool left_is_shorter = first < right.size;
    uint64_t shorter = 0;
    if (left.counted.kind == Region::Counted::chunked && whole)
        shorter = left_is_shorter ? committed_bytes(base + left.start, first) : committed_bytes(base + address, right.size);
    const uint64_t of_left = left_is_shorter ? shorter : whole - shorter;
    const auto result = map_.emplace(address, std::move(right));
    known_ = whole - of_left;
    try { add(address, result.first->second); }
    catch (...) { known_.reset(); map_.erase(result.first); throw; }
    known_ = of_left;
    left.size = first;
    recount(left);
    known_.reset();
}

// A host operation may change a prefix before failing. Only the surviving
// chunked entries need repair, and their index membership is unchanged.
void RegionMap::refresh_committed(uint64_t start, uint64_t size) {
    auto it = map_.upper_bound(start);
    if (it != map_.begin()) --it;
    for (; it != map_.end() && it->first < start + size; ++it) {
        auto& counted = it->second.counted;
        if (counted.kind != Region::Counted::chunked || it->first + counted.size <= start) continue;
        const auto bytes = committed_bytes(base + it->first, counted.size);
        committed -= counted.committed;
        committed += counted.committed = bytes;
    }
}

void RegionMap::add_committed(const Region& region, uint64_t bytes) const {
    region.counted.committed += bytes;
    committed += bytes;
}

GuestMemory::GuestMemory() {
#ifdef _WIN32
    // Far above the place where Windows looks for room on its own, which begins at the bottom. After each new reservation it
    // looks from the start again, for the next thread's stack: past the reservations of all tasks that took it 30 to 90 ms,
    // and every other thread of this process that needed memory waited meanwhile.
    // The space and a guard on either side (kGuard) are reserved as one, so that nothing else can be next to it.
    // Each guard then becomes a placeholder of its own, which nothing replaces.
    const uint64_t whole = kAddressLimit + 2 * kGuard;
    const auto take = [&](void* at) {
        auto* const all = static_cast<uint8_t*>(VirtualAlloc2(GetCurrentProcess(), at, whole,
            MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
        if (!all) return;
        if (!VirtualFree(all, kGuard, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
            !VirtualFree(all + kGuard + kAddressLimit, kGuard, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            VirtualFree(all, 0, MEM_RELEASE);
            throw std::runtime_error("cannot split the guards from the guest address space");
        }
        base_ = all + kGuard;
    };
    const auto release_guards = [&] {
        VirtualFree(base_ - kGuard, 0, MEM_RELEASE);
        VirtualFree(base_ + kAddressLimit, 0, MEM_RELEASE);
    };
    for (uint64_t at = kHighestSpace; !base_ && at > kHighestSpace - 128 * whole; at -= whole)
        take(reinterpret_cast<void*>(at - kGuard));
    if (!base_) take(nullptr);
    if (base_) {
        if (!VirtualFree(ptr(kFileViewBase), kFileViewEnd - kFileViewBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
            !VirtualFree(ptr(kSectionBase), kSectionEnd - kSectionBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            release_guards();
            VirtualFree(base_, 0, MEM_RELEASE);
            throw std::runtime_error("cannot split guest shared-file view reservation");
        }
        auto reserve = [&](uint64_t start, uint64_t size) {
            return VirtualAlloc2(GetCurrentProcess(), ptr(start), size, MEM_REPLACE_PLACEHOLDER | MEM_RESERVE,
                                 PAGE_NOACCESS, nullptr, 0) == ptr(start);
        };
        if (!VirtualFree(ptr(kCacheBase), kCacheEnd - kCacheBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
            !VirtualFree(ptr(image_base), kCacheBase - image_base, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
            !reserve(0, image_base) ||
            !reserve(kSectionEnd, kAddressLimit - kSectionEnd)) {
            for (auto start : {uint64_t(0), image_base, kCacheBase, kCacheEnd, kFileViewBase, kFileViewEnd, kSectionBase, kSectionEnd})
                VirtualFree(ptr(start), 0, MEM_RELEASE);
            release_guards();
            throw std::runtime_error("cannot reserve guest private memory on either side of shared-file views");
        }
    }
#else
    void* p = mmap(nullptr, kAddressLimit + 2 * kGuard, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    base_ = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p) + kGuard;
#endif
    if (!base_) throw std::runtime_error("cannot reserve guest address space");
    regions_.base = base_;
#ifdef _WIN32
    resident_ = std::make_unique<std::atomic<std::atomic<uint64_t>*>[]>(size_t(kAddressLimit / kPage / 64 / kResidentWords));
#endif
    std::lock_guard lifetime(memory_lifetime_mutex);
    live_memories.insert(this);
}

GuestMemory::~GuestMemory() { release(); }

void GuestMemory::release() {
    closing_ = true;
    if (cache_refresh_task_.valid()) cache_refresh_task_.wait();
    std::lock_guard lifetime(memory_lifetime_mutex);
    std::unique_lock lock(mutex_);
    if (!base_) return;
    live_memories.erase(this);
    for (const auto& [address, entry] : file_view_pages_)
        if (entry->attached.load(std::memory_order_relaxed))
            if (const auto file = file_pages_.find(address); file != file_pages_.end()) file->second->remove_view(this, address);
    for (const auto& [start, region] : regions_) observe_anonymous_pages(start, region.size);
    for (const auto& [page, _] : wire_depth_) account_purgeable_wire(page, false);
#ifdef _WIN32
    code_pages_.close();
    for (uint64_t i = 0; i < kAddressLimit / kPage / 64 / kResidentWords; ++i) delete[] resident_[i].load();
    // Split placeholders, private pages and section views are each released
    // once, even when different protections split a Windows allocation.
    for (auto [begin, end] : {std::pair(kSectionBase, kSectionEnd), std::pair(image_base, kSectionBase)})
        for (uint64_t a = begin; a < end;) {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(ptr(a), &info, sizeof info) || !info.RegionSize) break;
            const uint64_t next = a + info.RegionSize;
            if (info.AllocationBase == ptr(a)) {
                if (info.Type == MEM_MAPPED) UnmapViewOfFile(ptr(a));
                else VirtualFree(ptr(a), 0, MEM_RELEASE);
            }
            a = next;
        }
    VirtualFree(ptr(kSectionEnd), 0, MEM_RELEASE);
    VirtualFree(base_, 0, MEM_RELEASE);
    VirtualFree(base_ - kGuard, 0, MEM_RELEASE);
    VirtualFree(base_ + kAddressLimit, 0, MEM_RELEASE);
    resident_.reset();
    section_pages_.clear();
    shared_pages_.clear();
    cache_file_backings_.clear();
#else
    munmap(base_ - kGuard, kAddressLimit + 2 * kGuard);
#endif
    base_ = nullptr;
    regions_.clear();
    file_pages_.clear();
    file_view_pages_.clear();
    wire_depth_.clear();
    // A finished service's Process survives for the shutdown report.
    // Assigning {} selects initializer_list assignment and keeps capacity,
    // including the 512 KiB free-space index of each defunct address space.
    decltype(owned_purgeable_objects_){}.swap(owned_purgeable_objects_);
    decltype(device_pages_){}.swap(device_pages_);
    decltype(gaps_){}.swap(gaps_);
}

void report_host_memory(uint64_t wanted, unsigned long error) {
#ifdef _WIN32
    // Other programs can use up what Windows may hand out. The application then
    // fails in its own way, far from the cause: name the cause in the log. Studio
    // looks for this line.
    MEMORYSTATUSEX memory{sizeof memory};
    const bool refused = error == ERROR_COMMITMENT_LIMIT || error == ERROR_NOT_ENOUGH_QUOTA || error == ERROR_NOT_ENOUGH_MEMORY;
    if (!GlobalMemoryStatusEx(&memory) || (!refused && memory.ullAvailPageFile > wanted + (uint64_t(512) << 20))) return;
    static std::atomic<bool> reported = false;
    if (reported.exchange(true)) return;
    std::fprintf(stderr, "[memory] Windows has %llu MB of %llu MB left, the application asked for %llu MB\n",
                 memory.ullAvailPageFile >> 20, memory.ullTotalPageFile >> 20, (unsigned long long)(wanted >> 20));
    std::fflush(stderr);
#else
    (void)wanted; (void)error;
#endif
}

bool GuestMemory::host_commit(uint64_t addr, uint64_t size, int prot, bool fresh) {
#ifdef _WIN32
    // Decommit first so a replaced (fixed) range comes back as fresh zero
    // pages; MEM_COMMIT alone keeps the old contents of committed pages.
    // Freshly committed pages are zero, so no memset (which would touch and
    // charge every page of large reservations up front).
    uint64_t committed = 0;
    bool ok = fresh || host_decommit(addr, size);
    while (ok && committed < size) {
        const uint64_t a = addr + committed;
        uint64_t n = size - committed;
        for (auto boundary : {image_base, kCacheBase, kCacheEnd, kFileViewEnd, kSectionBase, kSectionEnd})
            if (a < boundary) n = std::min(n, boundary - a);
        if (page_views(a) || (a >= kCacheBase && a < kCacheEnd)) ok = commit_private(ptr(a), n, win_prot(prot));
        else ok = host_ranges(base_, a, n, [&](uint64_t part, uint64_t bytes, bool) {
            return VirtualAlloc(ptr(part), bytes, MEM_COMMIT, win_prot(prot)) != nullptr;
        });
        if (ok) committed += n;
    }
    if (!ok) report_host_memory(size, GetLastError());
    if (!ok && fresh && committed) host_decommit(addr, committed);
    if (!ok && !fresh) regions_.refresh_committed(addr, size);
#else
    file_pages_.erase(file_pages_.lower_bound(addr), file_pages_.lower_bound(addr + size));
    // MAP_FIXED over our own reservation gives fresh zero pages.
    void* p = mmap(base_ + addr, size, posix_prot(prot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    bool ok = p != MAP_FAILED;
#endif
    if (ok) {
        zero_fills_ += size / kPage;
        wire_depth_.erase(wire_depth_.lower_bound(addr), wire_depth_.lower_bound(addr + size));
    }
    return ok;
}

bool GuestMemory::host_protect(uint64_t addr, uint64_t size, int prot) {
#ifdef _WIN32
    return host_ranges(base_, addr, size, [&](uint64_t a, uint64_t n, bool) {
        DWORD old;
        DWORD protection = win_prot(prot);
        if ((prot & kProtWrite) && a >= kCacheBase && a < kCacheEnd) {
            // write_force also passes here. Never make a template writable.
            const auto after = regions_.upper_bound(a);
            if (after != regions_.begin()) {
                const auto& r = std::prev(after)->second;
                if (r.cache_template && a < r.start + r.size) protection = PAGE_WRITECOPY;
            }
        }
        return VirtualProtect(ptr(a), n, protection, &old) != FALSE;
    });
#else
    return mprotect(base_ + addr, size, posix_prot(prot)) == 0;
#endif
}

bool GuestMemory::host_decommit(uint64_t addr, uint64_t size) {
    // Unmapping releases user wiring along with the mapping (vm_map_delete).
#ifdef _WIN32
    observe_anonymous_pages(addr, size);
    forget_resident(addr, size);
    bool ok = host_ranges(base_, addr, size, [&](uint64_t a, uint64_t n, bool view_area) {
        if (!view_area) {
            if (a >= kCacheBase && a < kCacheEnd) {
                // A cache file view or one private data page leaves its
                // placeholder, available for later MAP_FIXED or detach.
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(ptr(a), &info, sizeof info)) return false;
                if (info.State == MEM_RESERVE) return true;
                if (info.Type == MEM_MAPPED) {
                    return info.AllocationBase == ptr(a) && info.RegionSize == n &&
                           UnmapViewOfFile2(GetCurrentProcess(), ptr(a), MEM_PRESERVE_PLACEHOLDER);
                }
                return VirtualFree(ptr(a), n, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE;
            }
            return VirtualFree(ptr(a), n, MEM_DECOMMIT) != FALSE;
        }
        const auto file = file_pages_.lower_bound(a);
        const auto section = section_pages_.lower_bound(a);
        if ((file != file_pages_.end() && file->first < a + n) || (section != section_pages_.end() && section->first < a + n)) {
            // A named vnode alias can have an entire run of not-yet-attached
            // pages in one placeholder. No host view to detach in that case.
            if (n != kPage) {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(ptr(a), &info, sizeof info) || info.RegionSize < n || info.State != MEM_RESERVE ||
                    info.Type == MEM_MAPPED) return false;
                file_pages_.erase(file, file_pages_.lower_bound(a + n));
                file_view_pages_.erase(file_view_pages_.lower_bound(a), file_view_pages_.lower_bound(a + n));
                return true;
            }
            const auto tracked = file_view_pages_.find(a);
            const bool attached = tracked == file_view_pages_.end() || tracked->second->attached.load(std::memory_order_relaxed);
            if (attached && !UnmapViewOfFile2(GetCurrentProcess(), ptr(a), MEM_PRESERVE_PLACEHOLDER)) return false;
            if (wire_depth_.contains(a) && section_pages_.contains(a)) account_purgeable_wire(a, false);
            if (tracked != file_view_pages_.end()) {
                if (attached && file != file_pages_.end() && file->first == a) file->second->remove_view(this, a);
                file_view_pages_.erase(tracked);
            }
            file_pages_.erase(a);
            if (section != section_pages_.end() && section->first == a) {
                shared_pages_.erase({section->second.anonymous_object.get(), a});
                section_pages_.erase(section);
            }
            return true;
        }
        // Anonymous section views are mapped one guest page at a time.
        // An uncommitted hole is a placeholder and can be left in place.
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(ptr(a), &info, sizeof info) || info.RegionSize < n) return false;
        if (info.Type == MEM_MAPPED) {
            return n == kPage && info.AllocationBase == ptr(a) &&
                   UnmapViewOfFile2(GetCurrentProcess(), ptr(a), MEM_PRESERVE_PLACEHOLDER);
        }
        if (info.State == MEM_RESERVE) return true;
        return VirtualFree(ptr(a), n, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE;
    });
#else
    file_pages_.erase(file_pages_.lower_bound(addr), file_pages_.lower_bound(addr + size));
    void* p = mmap(base_ + addr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    bool ok = p != MAP_FAILED;
#endif
    if (!ok) regions_.refresh_committed(addr, size);
    if (ok) {
        for (auto it = wire_depth_.lower_bound(addr); it != wire_depth_.end() && it->first < addr + size; ++it)
            account_purgeable_wire(it->first, false);
        wire_depth_.erase(wire_depth_.lower_bound(addr), wire_depth_.lower_bound(addr + size));
    }
    return ok;
}

bool GuestMemory::isolate_range(uint64_t addr, uint64_t size) {
#ifdef _WIN32
    return isolate_placeholders(ptr(addr), size);
#else
    (void)addr; (void)size;
    return false;
#endif
}

void GuestMemory::observe_anonymous_pages(uint64_t address, uint64_t size) const {
#ifdef _WIN32
    if (!size) return;
    const uint64_t end = address + size;
    auto it = regions_.upper_bound(address);
    if (it != regions_.begin()) --it;
    constexpr size_t parts = kPage / 4096;
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> hosts;
    std::vector<uint64_t> offsets;
    for (; it != regions_.end() && it->first < end; ++it) {
        const auto& region = it->second;
        const uint64_t low = std::max(address, region.start), high = std::min(end, region.start + region.size);
        if (low >= high) continue;
        const auto observe = [&](SharedAnonymousObject& object, uint64_t from, uint64_t to, uint64_t offset) {
            std::lock_guard lock(object.mutex);
            const auto flush = [&] {
                if (!hosts.empty() && QueryWorkingSetEx(GetCurrentProcess(), hosts.data(), DWORD(hosts.size() * sizeof(hosts[0]))))
                    for (size_t i = 0; i < hosts.size(); ++i)
                        if (hosts[i].VirtualAttributes.Valid)
                            object.observed[offsets[i / parts] / 64] |= uint64_t{1} << (offsets[i / parts] % 64);
                hosts.clear();
                offsets.clear();
            };
            for (uint64_t at = from; at < to; at += kPage) {
                const uint64_t page = (offset + at - from) / kPage;
                const auto word = object.observed.find(page / 64);
                if (word != object.observed.end() && (word->second >> (page % 64) & 1)) continue; // seen for good
                if (is_resident(at)) {
                    object.observed[page / 64] |= uint64_t{1} << (page % 64);
                    continue;
                }
                // Sparse sections install a view only through touch_sparse, which
                // records the page. Eager read-only views can fault in without a
                // callback, so query their actual working set before they go away.
                if (region.sparse) continue;
                offsets.push_back(page);
                for (size_t i = 0; i < parts; ++i) hosts.push_back({ptr(at + i * 4096), {}});
                if (hosts.size() >= 1024) flush();
            }
            flush();
        };
        if (region.anonymous_object) {
            observe(*region.anonymous_object, low, high, low - region.object_origin);
            continue;
        }
        for (auto page = section_pages_.lower_bound(low); page != section_pages_.end() && page->first < high; ++page)
            if (page->second.anonymous_object)
                observe(*page->second.anonymous_object, page->first, page->first + kPage, page->second.offset);
    }
#else
    (void)address; (void)size;
#endif
}

void GuestMemory::bind_anonymous_object(const std::shared_ptr<SharedAnonymousObject>& object) {
#ifdef _WIN32
    for (auto& [start, region] : regions_) {
        if (region.anonymous_section != object->section || region.purgeable_object) continue;
        if (!region.anonymous_object) {
            std::lock_guard object_lock(object->mutex);
            for (auto w = wire_depth_.lower_bound(start); w != wire_depth_.end() && w->first < start + region.size; ++w)
                ++object->wired_offsets[w->first - region.object_origin];
        }
        region.anonymous_object = object;
        region.aliased = true;
        regions_.recount(region);
        observe_anonymous_pages(start, region.size);
    }
    for (auto& [at, page] : section_pages_) {
        if (page.handle != object->section) continue;
        if (!page.anonymous_object && wire_depth_.contains(at)) {
            std::lock_guard object_lock(object->mutex);
            ++object->wired_offsets[page.offset];
        }
        shared_pages_.emplace(object.get(), at);
        if (page.anonymous_object != object) shared_pages_.erase({page.anonymous_object.get(), at});
        page.anonymous_object = object;
        auto region = std::prev(regions_.upper_bound(at));
        region->second.aliased = true;
        observe_anonymous_pages(at, kPage);
    }
#else
    (void)object;
#endif
}

bool GuestMemory::map_cache_views(const std::vector<FileView>& views, const std::string& tag) {
#ifdef _WIN32
    std::unique_lock lock(mutex_);
    const auto existing = regions_.lower_bound(kCacheBase);
    if (existing != regions_.end() && existing->first < kCacheEnd) return false;
    std::map<uint64_t, uint64_t> ranges;
    for (const auto& v : views) {
        if (v.addr < kCacheBase || v.addr >= kCacheEnd || !v.size || v.size > kCacheEnd - v.addr ||
            ((v.addr | v.size) & (kPage - 1)) || (bool(v.cache_template) == bool(v.section))) return false;
        auto next = ranges.lower_bound(v.addr);
        if ((next != ranges.end() && v.addr + v.size > next->first) ||
            (next != ranges.begin() && std::prev(next)->second > v.addr)) return false;
        ranges.emplace_hint(next, v.addr, v.addr + v.size);
    }
    for (const auto& v : views) {
        if (v.cache_template) {
            Region region{v.addr, v.size, v.prot, tag, v.max_prot};
            region.cache_template = v.cache_template;
            region.object_origin = v.addr;
            region.sparse = true;
            region.immutable_submap_entry = !(v.max_prot & (kProtWrite | kProtExec));
            if (!regions_.emplace(v.addr, std::move(region)).second) return false;
            continue;
        }
        HANDLE retained = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), static_cast<HANDLE>(v.section), GetCurrentProcess(),
                             &retained, 0, FALSE, DUPLICATE_SAME_ACCESS)) return false;
        cache_file_backings_.push_back({v.addr, v.size, v.offset, v.file_id, std::shared_ptr<void>(retained, CloseHandle)});
        if (!isolate_range(v.addr, v.size) ||
            MapViewOfFile3(static_cast<HANDLE>(v.section), GetCurrentProcess(), ptr(v.addr), v.offset, v.size,
                           MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, nullptr, 0) != ptr(v.addr)) return false;
        regions_.emplace(v.addr, Region{v.addr, v.size, v.prot, tag, v.max_prot, 0, 0, nullptr, false,
                                        !(v.max_prot & (kProtWrite | kProtExec)), v.file_id});
    }
    return true;
#else
    (void)views; (void)tag;
    return false;
#endif
}

std::shared_ptr<SharedAnonymousObject> GuestMemory::shared_anonymous_object(
    std::shared_ptr<void> section, std::shared_ptr<void> host_view, uint64_t host_view_size) {
    if (!section || (bool(host_view) != bool(host_view_size)) || (host_view_size % kPage)) return {};
    auto object = anonymous_object_for(section);
    if (host_view) {
        std::lock_guard lock(object->mutex);
        if (object->host_view && object->host_view != host_view) return {};
        object->host_view = std::move(host_view);
        object->host_view_size = host_view_size;
    }
    return object;
}

std::shared_ptr<MemoryEntryBacking> GuestMemory::create_named_entry(uint64_t size) {
    // vm_user.c mach_make_memory_entry_named_create: a new zero-filled
    // internal object of the rounded size. Pages commit on first access in
    // each mapping, as for a sparse anonymous allocation.
    if (!size || (size & (kPage - 1))) return {};
#ifdef _WIN32
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                       DWORD(size >> 32), DWORD(size), nullptr);
    if (!handle) { report_host_memory(size, GetLastError()); return {}; }
    std::shared_ptr<void> section(handle, CloseHandle);
    auto backing = std::make_shared<MemoryEntryBacking>();
    backing->size = size;
    backing->single_object = true;
    backing->pieces.push_back({0, size, section, 0, {}, anonymous_object_for(section)});
    return backing;
#else
    return {};
#endif
}

int GuestMemory::snapshot_memory_entry(uint64_t source, uint64_t size, std::shared_ptr<MemoryEntryBacking>& backing) {
    // xnu-10002.81.5 vm_user.c mach_make_memory_entry_internal, MAP_MEM_VM_COPY:
    // vm_map_copyin_internal(src_destroy = false) of the page-rounded range,
    // kept as an is_copy entry list. vm_map.c: a hole in the range is
    // KERN_INVALID_ADDRESS and an entry without VM_PROT_READ in its
    // protection or its maximum is KERN_PROTECTION_FAILURE. The copy is
    // logical: later writes to the source do not show in it, and those who
    // map the entry share the copy's objects. Here the bytes are copied at
    // once into one new object, which gives up only the laziness.
    if (!size || ((source | size) & (kPage - 1)) || source >= kAddressLimit || size > kAddressLimit - source) return 4;
#ifdef _WIN32
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                       DWORD(size >> 32), DWORD(size), nullptr);
    if (!handle) { report_host_memory(size, GetLastError()); return 6; }
    std::shared_ptr<void> section(handle, CloseHandle);
    void* view = MapViewOfFile(handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(size));
    if (!view) { report_host_memory(size, GetLastError()); return 6; }
    std::shared_ptr<void> temporary(view, [](void* p) { UnmapViewOfFile(p); });
    if (VirtualAlloc(view, SIZE_T(size), MEM_COMMIT, PAGE_READWRITE) != view) {
        report_host_memory(size, GetLastError());
        return 6;
    }
    {
        std::shared_lock lock(mutex_);
        if (!covered(source, size, kProtNone)) return 1;
        for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it)
            if (!(it->second.prot & it->second.max_prot & kProtRead)) return 2;
        if (!covered(source, size, kProtRead, true)) return 6;
        std::memcpy(view, base_ + source, SIZE_T(size));
    }
    auto object = anonymous_object_for(section);
    observe_anonymous_range(object, 0, size);
    auto result = std::make_shared<MemoryEntryBacking>();
    result->size = size;
    result->pieces.push_back({0, size, section, 0, {}, object});
    backing = std::move(result);
    return 0;
#else
    (void)backing;
    return 46; // KERN_NOT_SUPPORTED
#endif
}

bool GuestMemory::shared_object_residency(const std::shared_ptr<SharedAnonymousObject>& object,
                                         uint64_t offset, uint64_t size, uint64_t& resident, uint64_t& wired) {
    if (!object || !size || ((offset | size) & (kPage - 1)) || size > UINT64_MAX - offset) return false;
    // Match the export/purge lock order: lifetime -> map -> object. No object
    // mutex is held while acquiring a task's map lock.
    std::lock_guard lifetime(memory_lifetime_mutex);
    for (auto* memory : live_memories) {
        std::shared_lock lock(memory->mutex_);
        const auto& regions = memory->regions_;
        for (auto it = regions.shared.lower_bound({object.get(), 0}); it != regions.shared.end() && it->first == object.get(); ++it)
            memory->observe_anonymous_pages(it->second, regions.at(it->second).size);
#ifdef _WIN32
        const auto& pages = memory->shared_pages_;
        for (auto it = pages.lower_bound({object.get(), 0}); it != pages.end() && it->first == object.get(); ++it)
            memory->observe_anonymous_pages(it->second, kPage);
#endif
    }
    std::lock_guard lock(object->mutex);
    if (!observe_anonymous_host_pages(*object)) return false;
    resident = wired = 0;
    for (uint64_t at = offset; at < offset + size; at += kPage) {
        const uint64_t page = at / kPage;
        const auto word = object->observed.find(page / 64);
        if (word == object->observed.end() || !(word->second & (uint64_t{1} << (page % 64)))) continue;
        resident += kPage;
        if (object->wired_offsets.contains(at)) wired += kPage;
    }
    return true;
}

std::optional<uint64_t> GuestMemory::map_section(void* section, uint64_t size, std::string tag,
                                                std::shared_ptr<SharedAnonymousObject> object) {
#ifdef _WIN32
    if (!section || !size || size % kSectionGranularity || size > kSectionEnd - kSectionBase ||
        (object && object->section.get() != section)) return {};
    std::unique_lock lock(mutex_);
    const auto free = find_free_locked(size, kSectionBase, kSectionGranularity);
    if (!free || *free + size > kSectionEnd) return {};
    const uint64_t addr = *free;
    if (!isolate_range(addr, size)) return {};
    Region region{addr, size, kProtRead | kProtWrite, std::move(tag), kProtRead | kProtWrite};
    if (object) {
        region.anonymous_section = object->section;
        region.anonymous_object = std::move(object);
        region.object_origin = addr;
        region.aliased = true;
    }
    const auto entry = regions_.emplace(addr, std::move(region)).first;
    note_new(addr, size);
    if (MapViewOfFile3(static_cast<HANDLE>(section), GetCurrentProcess(), ptr(addr), 0, size, MEM_REPLACE_PLACEHOLDER,
                       PAGE_READWRITE, nullptr, 0) != ptr(addr)) {
        regions_.erase(entry);
        return {};
    }
    note_gap(addr + size);
    return addr;
#else
    (void)section; (void)size; (void)tag; (void)object;
    return {};
#endif
}

bool GuestMemory::unmap_section(uint64_t addr, uint64_t size) {
#ifdef _WIN32
    std::unique_lock lock(mutex_);
    const auto it = regions_.find(addr);
    if (it == regions_.end() || it->second.size != size || addr < kSectionBase || addr >= kSectionEnd) return false;
    keep_device_pages(addr, size);
    observe_anonymous_pages(addr, size);
    if (!UnmapViewOfFile2(GetCurrentProcess(), ptr(addr), MEM_PRESERVE_PLACEHOLDER)) return false;
    forget_resident(addr, size);
    for (auto w = wire_depth_.lower_bound(addr); w != wire_depth_.end() && w->first < addr + size; ++w)
        account_purgeable_wire(w->first, false);
    wire_depth_.erase(wire_depth_.lower_bound(addr), wire_depth_.lower_bound(addr + size));
    regions_.erase(it);
    note_gap(addr);
    return true;
#else
    (void)addr; (void)size;
    return false;
#endif
}

bool GuestMemory::map_file_pages(uint64_t addr, const std::vector<std::shared_ptr<FilePage>>& pages,
                                 int prot, int max_prot, std::string tag,
                                 std::shared_ptr<const std::atomic<uint64_t>> eof, uint64_t file_offset, bool replace, bool private_vnode) {
    if (private_vnode && (!eof || prot != kProtRead)) return false;
    // vm_shared_region.c vm_commpage_enter -> arm/pmap/pmap.c
    // pmap_insert_commpage. A fixed, shared, read-only page above the
    // application map, still inside the fastmem placeholder area.
    const bool commpage = (addr == layout::kCommPage || addr == layout::kCommPageRO) &&
        pages.size() == 1 && !eof && !file_offset && prot == kProtRead && max_prot == kProtRead && tag == "commpage";
    if (!commpage && (addr % kPage || !accepts_file_view(addr, pages.size() * kPage))) return false;
    std::unique_lock lock(mutex_);
    const uint64_t size = pages.size() * kPage;
    if (replace) { // as map_locked for VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE
        if (check_permanent_overwrite(addr, size)) return false;
        forget_code(addr, size);
        keep_device_pages(addr, size);
        carve(addr, size);
        if (!host_decommit(addr, size)) return false; // the old pages leave placeholders for the views
    }
    auto next = regions_.lower_bound(addr);
    if ((next != regions_.end() && next->first < addr + size) ||
        (next != regions_.begin() && std::prev(next)->first + std::prev(next)->second.size > addr)) return false;
    Region region{addr, size, prot, std::move(tag), max_prot};
    region.immutable_submap_entry = commpage;
    region.file_eof = eof;
    region.private_vnode = private_vnode;
    region.object_origin = addr - file_offset;
    uint64_t at = addr;
    try {
        for (const auto& page : pages) {
#ifdef _WIN32
            if (!isolate_placeholder(ptr(at))) break;
#endif
            const uint64_t offset = file_offset + (at - addr);
            // vnode_pager_data_request: a page wholly past EOF has no data.
            const bool attach = !eof || offset < page_ceil(eof->load(std::memory_order_acquire));
            if (eof) {
                auto entry = std::make_unique<FileViewPage>();
                entry->offset = offset;
                file_view_pages_.emplace(at, std::move(entry));
            }
            file_pages_.emplace(at, page);
            if (attach) {
                if (!page->attach(ptr(at))) {
                    file_pages_.erase(at);
                    file_view_pages_.erase(at);
                    break;
                }
                if (eof) {
                    page->add_view(this, at);
                    file_view_pages_.at(at)->attached = true;
                }
            }
            at += kPage;
        }
    } catch (const std::bad_alloc&) {}
    if (at != addr + size || !protect_region(region, addr, size, prot)) {
        if (at > addr) host_decommit(addr, at - addr);
        return false;
    }
    regions_.emplace(addr, std::move(region));
    note_gap(addr + size);
    note_new(addr, size);
    return true;
}

bool GuestMemory::touch_file_view(const Region& region, uint64_t addr, uint64_t end) const {
#ifdef _WIN32
    const auto pending = [&] {
        for (auto it = file_view_pages_.lower_bound(page_floor(addr)); it != file_view_pages_.end() && it->first < end; ++it)
            if (!it->second->attached.load(std::memory_order_acquire)) return true;
        return false;
    };
    if (!pending()) return true;
    std::lock_guard faults(sparse_mutex_);
    for (auto it = file_view_pages_.lower_bound(page_floor(addr)); it != file_view_pages_.end() && it->first < end; ++it) {
        auto& entry = *it->second;
        if (entry.attached.load(std::memory_order_acquire)) continue;
        const auto file = file_pages_.find(it->first);
        uint8_t* base = ptr(it->first);
        if (file == file_pages_.end()) return false;
        // xnu-10002.81.5 ubc_subr.c ubc_setsize_ex: shrink publishes
        // EOF before invalidating pages. Register before checking EOF:
        // either views() sees us and revoke waits for this map lock, or
        // add_view takes the page mutex after views() and we see the shrink.
        auto* memory = const_cast<GuestMemory*>(this);
        try { file->second->add_view(memory, it->first); }
        catch (const std::bad_alloc&) { return false; }
        if (entry.offset >= page_ceil(region.file_eof->load(std::memory_order_acquire)) ||
            !isolate_placeholder(base) || !file->second->attach(base)) {
            file->second->remove_view(memory, it->first);
            return false;
        }
        DWORD previous;
        if (!VirtualProtect(base, kPage, win_prot(region.prot), &previous)) {
            UnmapViewOfFile2(GetCurrentProcess(), base, MEM_PRESERVE_PLACEHOLDER);
            file->second->remove_view(memory, it->first);
            return false;
        }
        entry.attached.store(true, std::memory_order_release);
    }
    return true;
#else
    (void)region; (void)addr; (void)end;
    return true;
#endif
}

bool GuestMemory::revoke_file_page(GuestMemory* memory, uint64_t addr, const FilePage* page) {
    // Lock order: file system -> lifetime -> map. The map may have gone away,
    // or replaced this view, since the page listed it.
    std::lock_guard lifetime(memory_lifetime_mutex);
    if (!live_memories.contains(memory)) return true;
    std::unique_lock lock(memory->mutex_);
    const auto entry = memory->file_view_pages_.find(addr);
    const auto file = memory->file_pages_.find(addr);
    if (entry == memory->file_view_pages_.end() || file == memory->file_pages_.end() || file->second.get() != page ||
        !entry->second->attached.load(std::memory_order_relaxed)) return true;
    memory->forget_code(addr, kPage);
#ifdef _WIN32
    if (!UnmapViewOfFile2(GetCurrentProcess(), memory->ptr(addr), MEM_PRESERVE_PLACEHOLDER)) return false;
    memory->forget_resident(addr, kPage);
#endif
    entry->second->attached.store(false, std::memory_order_release);
    file->second->remove_view(memory, addr);
    return true;
}

void GuestMemory::forget_code(uint64_t addr, uint64_t size) {
    if (!executable_removed) return;
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && it->first < end; ++it) {
        const uint64_t low = std::max(addr, it->first), high = std::min(end, it->first + it->second.size);
        if (low < high && (it->second.prot & kProtExec)) executable_removed(low, high - low);
    }
}

// xnu-10002.81.5 vm_map.c vm_map_delete step 5 removes all user
// wirings, even when the permanent entry survives at protection 0/0.
void GuestMemory::remove_user_wires(uint64_t start, uint64_t end) {
    for (auto w = wire_depth_.lower_bound(start); w != wire_depth_.end() && w->first < end;) {
        account_purgeable_wire(w->first, false);
#ifdef _WIN32
        VirtualUnlock(ptr(w->first), kPage);
#else
        munlock(ptr(w->first), kPage);
#endif
        w = wire_depth_.erase(w);
    }
}

void GuestMemory::carve(uint64_t addr, uint64_t size) {
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    while (it != regions_.end() && it->second.start < end) {
        Region r = it->second;
        const uint64_t rend = r.start + r.size;
        if (rend <= addr) { ++it; continue; }
        observe_anonymous_pages(std::max(addr, r.start), std::min(end, rend) - std::max(addr, r.start));
        // Replacing a VM entry releases that mapping's user wire, even when
        // the same object remains wired through an alias in another map.
        remove_user_wires(std::max(addr, r.start), std::min(end, rend));
        it = regions_.erase(it);
        if (r.start < addr) {
            Region left = r;
            left.size = addr - r.start;
            regions_.emplace(left.start, left);
        }
        if (rend > end) {
            Region right = r;
            right.start = end;
            right.size = rend - end;
            it = regions_.emplace(right.start, right).first;
            ++it;
        }
        note_gap(std::max(r.start, addr));
    }
}

// Walk committed runs only. VirtualProtect/MEM_RESET reject uncommitted
// Windows pages, although a guest protection change covers the whole VM entry.
#ifdef _WIN32
template<class Operation>
static bool committed_runs(uint8_t* start, uint64_t size, Operation operation) {
    auto* end = start + size;
    while (start < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(start, &info, sizeof info)) return false;
        auto* next = std::min(end, static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize);
        if (info.State == MEM_COMMIT && !operation(start, uint64_t(next - start))) return false;
        start = next;
    }
    return true;
}
#endif

bool GuestMemory::protect_region(const Region& region, uint64_t addr, uint64_t size, int prot) {
#ifdef _WIN32
    // Detached vnode pages stay placeholders; touch_file_view applies the
    // region's protection when it attaches one.
    if (region.sparse || region.file_eof) {
        const auto protection = region.cache_template && (prot & kProtWrite) ? PAGE_WRITECOPY : win_prot(prot);
        return committed_runs(ptr(addr), size, [protection](uint8_t* base, uint64_t length) {
            DWORD previous;
            return VirtualProtect(base, length, protection, &previous) != FALSE;
        });
    }
#endif
    return host_protect(addr, size, prot);
}

#ifdef _WIN32
void GuestMemory::CodePages::close() {
    if (view) UnmapViewOfFile(view);
    if (section) CloseHandle(section);
    *this = {};
}

// xnu-10002.81.5 osfmk/vm/vm_fault.c vm_fault_page: bring in the
// requested page from its pager. Amortize only the Windows section and
// staging view. Each guest view still owns one complete, private page.
bool GuestMemory::CodePages::install(uint8_t* address, const uint8_t* source) {
    // Keep the unused tail small even if the image is unloaded immediately.
    constexpr size_t bytes = 8 * kPage;
    if (!section) {
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(bytes), nullptr);
        if (!section) return false;
        view = static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, bytes));
        if (!view) {
            close();
            return false;
        }
    }
    std::memcpy(view + next, source, kPage);
    // Never reuse an offset. The individual views retain the section
    // independently after closing the staging view and handle.
    const bool ok = MapViewOfFile3(section, GetCurrentProcess(), address, next, kPage,
                                   MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, nullptr, 0) == address;
    next += kPage;
    if (!ok || next == bytes) close();
    return ok;
}
#endif

bool GuestMemory::touch_sparse(const Region& region, uint64_t addr, uint64_t end) const {
#ifdef _WIN32
    // A first fastmem fault falls back to Cpu's checked accessor; native
    // copyin/copyout uses the same path. GuestMemory's region lock prevents
    // unmap/protect until the page is installed with the current permission.
    std::lock_guard faults(sparse_mutex_);
    // Commit a shared physical page only once even if two tasks fault it
    // simultaneously. A purge obtains all map locks before this object lock.
    std::unique_lock<std::mutex> object_lock;
    if (region.purgeable_object && region.purgeable_object->section)
        object_lock = std::unique_lock(region.purgeable_object->mutex);
    // A checked range can span a whole private commit chunk. While both
    // locks are held, the committed run cannot be unmapped or decommitted.
    // Keep marking only pages visited by this call, not the rest of the run.
    uint64_t committed_end = 0;
    for (uint64_t page = page_floor(addr); page < end; page += kPage) {
        const bool resident = is_resident(page);
        if (resident || page < committed_end) {
            if (!resident) set_resident(page / kPage);
            observe_anonymous_range(region.anonymous_object, page - region.object_origin, kPage);
            continue;
        }
        uint8_t* base = ptr(page);
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(base, &info, sizeof info)) return false;
        if (region.commit_chunk && info.State == MEM_COMMIT) committed_end = page + info.RegionSize;
        const auto began = std::chrono::steady_clock::now();
        const auto zero_filled = [&] {
            sparse_zero_fills_.fetch_add(1, std::memory_order_relaxed);
            if (zero_fill_observer)
                zero_fill_observer(page, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now() - began).count()));
        };
        if (info.State != MEM_COMMIT && region.cache_template) {
            // XNU 10002.81.5 vm_shared_region.c maps the shared region
            // copy-on-write. Publish one whole, already rebased page so
            // concurrent fastmem loads cannot see staging bytes or zeros.
            const auto& object = *region.cache_template;
            const auto offset = page - region.object_origin;
            if (object.prepare && !object.prepare(offset)) return false;
            if (!isolate_placeholder(base, info)) return false;
            const auto protection = (region.prot & kProtWrite) ? PAGE_WRITECOPY : PAGE_READONLY;
            if (MapViewOfFile3(object.section.get(), GetCurrentProcess(), base,
                               offset, kPage, MEM_REPLACE_PLACEHOLDER,
                               protection, nullptr, 0) != base) {
                report_host_memory(kPage, GetLastError());
                return false;
            }
            if (win_prot(region.prot) == PAGE_NOACCESS) {
                DWORD old;
                if (!VirtualProtect(base, kPage, PAGE_NOACCESS, &old)) {
                    UnmapViewOfFile2(GetCurrentProcess(), base, MEM_PRESERVE_PLACEHOLDER);
                    return false;
                }
            }
        } else if (info.State != MEM_COMMIT && region.anonymous_section) {
            if (!isolate_placeholder(base, info)) return false;
            // MapViewOfFile3 allows a 16 KiB object offset with a matching
            // placeholder. SEC_RESERVE charges only pages committed here.
            if (MapViewOfFile3(region.anonymous_section.get(), GetCurrentProcess(), base, page - region.object_origin,
                               kPage, MEM_REPLACE_PLACEHOLDER,
                               region.readonly_file_section ? PAGE_READONLY : PAGE_READWRITE, nullptr, 0) != base) return false;
            MEMORY_BASIC_INFORMATION view{};
            bool ok = VirtualQuery(base, &view, sizeof view) != 0;
            const bool fresh = view.State != MEM_COMMIT;
            if (ok && fresh) ok = VirtualAlloc(base, kPage, MEM_COMMIT, PAGE_READWRITE) == base;
            // A fresh SEC_RESERVE view was just committed read/write.
            // For existing pages require the queried protection to cover
            // the entire guest page (vm_map.c::vm_map_protect).
            const DWORD wanted = win_prot(region.prot);
            const bool matches = fresh ? wanted == PAGE_READWRITE
                                       : view.RegionSize >= kPage && view.Protect == wanted;
            DWORD previous;
            if (ok && !matches) ok = VirtualProtect(base, kPage, wanted, &previous) != FALSE;
            if (!ok) {
                const DWORD error = GetLastError();
                UnmapViewOfFile2(GetCurrentProcess(), base, MEM_PRESERVE_PLACEHOLDER);
                report_host_memory(kPage, error);
                return false;
            }
            if (fresh) zero_filled();
            if (region.purgeable_object && region.purgeable_object->section) {
                auto& object = *region.purgeable_object;
                const uint64_t index = (page - region.object_origin) / kPage;
                const uint64_t bit = uint64_t{1} << (index % 64);
                if (!(object.committed[index / 64] & bit)) {
                    object.committed[index / 64] |= bit;
                    ++object.committed_pages;
                }
            }
        } else if (info.State != MEM_COMMIT && region.file_source && page_views(page)) {
            // A page of a deferred file copy. Translated code of other threads
            // reads a committed page without a fault, so a private page that
            // is committed and then filled shows zeros for a moment. Fill a
            // pagefile section first and map one complete page, with the
            // region's protection: the page appears with its bytes. Like a
            // private page it is mapped once, so writes stay in this task; the
            // view areas unmap such a page by itself (host_decommit).
            const uint64_t offset = page - region.file_origin;
            const size_t file_bytes = offset < region.file_size ? size_t(std::min(kPage, region.file_size - offset)) : 0;
            if (!isolate_placeholder(base, info)) {
                report_host_memory(kPage, GetLastError());
                return false;
            }
            // Fall back to a single page if the larger allocation fails.
            if (region.prot == (kProtRead | kProtExec) && file_bytes == kPage &&
                code_pages_.install(base, region.file_source.get() + offset)) {
                set_resident(page / kPage);
                observe_anonymous_range(region.anonymous_object, page - region.object_origin, kPage);
                continue;
            }
            const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(kPage), nullptr);
            bool ok = section != nullptr;
            if (ok && file_bytes) {
                void* staging = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, kPage);
                ok = staging != nullptr;
                if (ok) {
                    std::memcpy(staging, region.file_source.get() + offset, file_bytes);
                    UnmapViewOfFile(staging);
                }
            }
            // A view is not mapped inaccessible: map it read-only, then close it.
            const DWORD protection = win_prot(region.prot);
            ok = ok && MapViewOfFile3(section, GetCurrentProcess(), base, 0, kPage, MEM_REPLACE_PLACEHOLDER,
                                      protection == PAGE_NOACCESS ? PAGE_READONLY : protection, nullptr, 0) == base;
            DWORD previous;
            if (ok && protection == PAGE_NOACCESS) ok = VirtualProtect(base, kPage, PAGE_NOACCESS, &previous) != FALSE;
            const DWORD error = GetLastError();
            if (section) CloseHandle(section);
            if (!ok) { report_host_memory(kPage, error); return false; }
        } else if (info.State != MEM_COMMIT && region.commit_chunk) {
            // The hole around this page, within its piece of the region.
            const uint64_t piece = page & ~(region.commit_chunk - 1);
            uint64_t from = std::max(region.start, piece), to = std::min(region.start + region.size, piece + region.commit_chunk);
            for (uint64_t at = from; at < to;) {
                MEMORY_BASIC_INFORMATION part{};
                if (!VirtualQuery(ptr(at), &part, sizeof part)) return false;
                const uint64_t next = at + part.RegionSize;
                if (part.State == MEM_COMMIT) {
                    if (at > page) { to = at; break; }
                    from = next;
                }
                at = next;
            }
            if (!(page_views(page) ? commit_private(ptr(from), to - from, win_prot(region.prot))
                                   : VirtualAlloc(ptr(from), to - from, MEM_COMMIT, win_prot(region.prot)) == ptr(from))) {
                report_host_memory(to - from, GetLastError());
                return false;
            }
            committed_end = to;
            regions_.add_committed(region, to - from);
            sparse_zero_fills_.fetch_add((to - from) / kPage - 1, std::memory_order_relaxed);
            zero_filled();
        } else if (info.State != MEM_COMMIT) {
            const bool from_file = bool(region.file_source);
            // Outside the view areas a deferred file page is committed, then
            // filled: read the file (which may wait for the disk) first, so
            // that other threads can see zeros for one copy from cache only.
            const uint64_t offset = page - region.file_origin;
            const size_t file_bytes = from_file && offset < region.file_size ? size_t(std::min(kPage, region.file_size - offset)) : 0;
            alignas(64) static thread_local uint8_t staged[kPage];
            if (file_bytes) std::memcpy(staged, region.file_source.get() + offset, file_bytes);
            const DWORD protection = from_file ? PAGE_READWRITE : win_prot(region.prot);
            bool ok = (page_views(page) || (page >= kCacheBase && page < kCacheEnd)) ? commit_private(base, kPage, protection)
                : VirtualAlloc(base, kPage, MEM_COMMIT, protection) == base;
            if (!ok) { report_host_memory(kPage, GetLastError()); return false; }
            if (from_file) {
                if (file_bytes) std::memcpy(base, staged, file_bytes);
                DWORD previous;
                if (protection != win_prot(region.prot) && !VirtualProtect(base, kPage, win_prot(region.prot), &previous))
                    return false;
            } else {
                zero_filled();
            }
        }
        set_resident(page / kPage);
        observe_anonymous_range(region.anonymous_object, page - region.object_origin, kPage);
    }
#endif
    return true;
}

bool GuestMemory::defer_file_copy(uint64_t addr, uint64_t size, std::shared_ptr<const uint8_t> bytes, uint64_t offset,
                                  uint64_t file_size) {
#ifdef _WIN32
    if (!bytes || !size || ((addr | size) & (kPage - 1)) || addr >= kAddressLimit || size > kAddressLimit - addr)
        return false;
    // Only inside one view area, where a page appears whole with its bytes
    // (touch_sparse). Elsewhere a page would be committed before it is
    // filled, and translated code of another thread could read the zeros:
    // such a mapping is copied now.
    if (!page_views(addr) || !page_views(addr + size - 1) || (addr < kCacheBase && addr + size > kCacheBase))
        return false;
    std::unique_lock lock(mutex_);
    // Only an ordinary private region of its own: no shared object, alias,
    // section pages or pages already given out.
    const auto it = regions_.find(addr);
    if (it == regions_.end() || it->second.size != size) return false;
    auto& region = it->second;
    if (region.sparse || region.anonymous_section || region.purgeable_object || region.anonymous_object ||
        region.file_eof || region.aliased || region.is_shared || region.shared_cache_file_id || region.permanent)
        return false;
    if (const auto page = section_pages_.lower_bound(addr); page != section_pages_.end() && page->first < addr + size)
        return false;
    if (const auto page = file_pages_.lower_bound(addr); page != file_pages_.end() && page->first < addr + size)
        return false;
    if (const auto wired = wire_depth_.lower_bound(addr); wired != wire_depth_.end() && wired->first < addr + size)
        return false;
    if (!host_decommit(addr, size)) return false;
    region.sparse = true;
    region.file_source = std::move(bytes);
    region.file_origin = addr - offset;
    region.file_size = file_size;
    regions_.recount(region);
    return true;
#else
    (void)addr; (void)size; (void)bytes; (void)offset; (void)file_size;
    return false;
#endif
}

bool GuestMemory::map_file_copy(uint64_t addr, uint64_t size, int prot, std::string tag, int max_prot,
                                std::shared_ptr<const uint8_t> bytes, uint64_t offset, uint64_t file_size) {
#ifdef _WIN32
    if (!bytes || !size || ((addr | size) & (kPage - 1)) || addr >= kAddressLimit || size > kAddressLimit - addr ||
        !page_views(addr) || !page_views(addr + size - 1) || (addr < kCacheBase && addr + size > kCacheBase))
        return false;
    std::unique_lock lock(mutex_);
    if (!base_) return false;
    const auto next = regions_.lower_bound(addr);
    if ((next != regions_.end() && next->first < addr + size) ||
        (next != regions_.begin() && std::prev(next)->first + std::prev(next)->second.size > addr)) return false;
    Region region{addr, size, prot, std::move(tag), max_prot};
    region.object_origin = addr;
    region.sparse = true;
    region.file_source = std::move(bytes);
    region.file_origin = addr - offset;
    region.file_size = file_size;
    regions_.emplace(addr, std::move(region));
    note_gap(addr + size);
    return true;
#else
    (void)addr; (void)size; (void)prot; (void)tag; (void)max_prot; (void)bytes; (void)offset; (void)file_size;
    return false;
#endif
}

bool GuestMemory::resolve_fastmem_fault(uint64_t addr, bool write) const {
#ifdef _WIN32
    if (addr >= kAddressLimit) return false;
    // Only translated code gets here, which holds no lock, so waiting for a
    // thread that changes the map is safe: the checked accessor would wait for
    // it too. Leaving the fault to the fallback instead counts against the
    // instruction, and after eight of them every later access of it is a
    // checked call (FastmemCallback), also in the stored translation.
    std::shared_lock lock(mutex_);
    const uint64_t page = page_floor(addr);
    if (is_resident(page)) {
        // Another thread may have installed it since. Then the access works now.
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(ptr(addr), &info, sizeof info) || info.State != MEM_COMMIT) return false;
        const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        return (info.Protect & (write ? writable : writable | PAGE_READONLY | PAGE_EXECUTE_READ)) && !(info.Protect & PAGE_GUARD);
    }
    auto it = regions_.upper_bound(page);
    if (it == regions_.begin()) return false;
    const Region& region = std::prev(it)->second;
    const int need = write ? kProtWrite : kProtRead;
    if (!region.sparse || region.file_eof || page >= region.start + region.size || (region.prot & need) != need)
        return false;
    // A deferred file page outside the view areas is committed before its
    // bytes are copied, and other threads can see zeros for a moment. An
    // instruction that keeps reading such pages directly hits that moment
    // more often than one dynarmic sends to the checked accessor, which takes
    // sparse_mutex_ (Unity's il2cpp threw on 5 of 21 cold starts of the
    // arrow.io benchmark when private-committed file pages were resolved here).
    if (region.file_source && !page_views(page)) return false;
    return touch_sparse(region, page, page + kPage) && is_resident(page);
#else
    (void)addr; (void)write;
    return false;
#endif
}

bool GuestMemory::copy_deferred_files(uint64_t addr, uint64_t size) {
    // Caller holds the map lock exclusively. Whole regions, so none is split.
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && it->first < addr + size; ++it) {
        auto& region = it->second;
        if ((!region.file_source && !region.commit_chunk) || region.start + region.size <= addr) continue;
        if (!touch_sparse(region, region.start, region.start + region.size)) return false;
        region.file_source.reset();
        region.file_origin = region.file_size = 0;
        region.commit_chunk = 0;
        regions_.recount(region);
    }
    return true;
}

bool GuestMemory::covered(uint64_t addr, uint64_t size, int need, bool touch) const {
    if (size == 0) return true;
    if (addr >= kAddressLimit || size > kAddressLimit - addr) return false;
    uint64_t cur = addr;
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(cur);
    if (it == regions_.begin()) return false;
    --it;
    while (cur < end) {
        if (it == regions_.end()) return false;
        const Region& r = it->second;
        if (r.start > cur || r.start + r.size <= cur) return false;
        if ((r.prot & need) != need) return false;
        if (touch && r.sparse && !touch_sparse(r, cur, std::min(end, r.start + r.size))) return false;
        if (touch && r.file_eof && !touch_file_view(r, cur, std::min(end, r.start + r.size))) return false;
        cur = r.start + r.size;
        ++it;
    }
    return true;
}

void GuestMemory::split_at(uint64_t address) {
    auto after = regions_.upper_bound(address);
    if (after == regions_.begin()) return;
    auto& left = std::prev(after)->second;
    if (address <= left.start || address >= left.start + left.size) return;
    regions_.split(left, address);
}

int GuestMemory::check_permanent_overwrite(uint64_t addr, uint64_t size) {
    // xnu-10002.81.5 vm_map.c::vm_map_enter/vm_map_delete: a permanent
    // submap rejects removal of immutable children. A user-created permanent
    // entry instead survives at 0/0 and prevents allocating over its address.
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    bool has_permanent = false;
    for (; it != regions_.end() && it->first < end; ++it) {
        if (it->first + it->second.size <= addr) continue;
        if (it->second.immutable_submap_entry) return 2; // KERN_PROTECTION_FAILURE
        has_permanent |= it->second.permanent;
    }
    if (!has_permanent) return 0;
    split_at(addr);
    split_at(end);
    uint64_t first_removed = end, last_removed = 0;
    for (it = regions_.lower_bound(addr); it != regions_.end() && it->first < end; ++it) {
        auto& r = it->second;
        if (!r.permanent) {
            first_removed = std::min(first_removed, r.start);
            last_removed = r.start + r.size;
            continue;
        }
        // vm_map_delete revokes this entry even though vm_map_enter
        // will fail. The caller's normal replacement path will not run.
        forget_code(r.start, r.size);
        keep_device_pages(r.start, r.size);
        remove_user_wires(r.start, r.start + r.size);
        if (!protect_region(r, r.start, r.size, kProtNone)) return 6; // KERN_RESOURCE_SHORTAGE
        r.prot = r.max_prot = kProtNone;
    }
    // Failed fixed map: vm_map_enter restores the zap list only when its
    // entire [first start,last end] still lies in a single hole.
    if (last_removed) {
        bool can_restore = true;
        for (it = regions_.lower_bound(first_removed); it != regions_.end() && it->first <= last_removed; ++it)
            if (it->second.permanent || it->first == end) { can_restore = false; break; }
        if (!can_restore) {
            for (it = regions_.lower_bound(first_removed); it != regions_.end() && it->first < last_removed;) {
                if (it->second.permanent) { ++it; continue; }
                forget_code(it->first, it->second.size);
                keep_device_pages(it->first, it->second.size);
                if (!host_decommit(it->first, it->second.size)) return 6;
                const uint64_t removed = it->first;
                it = regions_.erase(it);
                note_gap(removed);
            }
        }
    }
    return 3; // KERN_NO_SPACE
}

bool GuestMemory::map(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed, int max_prot,
                      uint8_t alias, bool purgeable, bool permanent, int* mach_error) {
    if (mach_error) *mach_error = 3; // KERN_NO_SPACE
    if ((addr | size) & (kPage - 1) || size == 0) return false;
    if (addr >= kAddressLimit || size > kAddressLimit - addr) return false;
    std::unique_lock lock(mutex_);
    return map_locked(addr, size, prot, std::move(tag), fixed, max_prot, alias, purgeable, permanent, mach_error);
}

std::optional<uint64_t> GuestMemory::map_anywhere(uint64_t size, uint64_t hint, uint64_t align, uint64_t limit, int prot,
                                                  std::string tag, int max_prot, uint8_t alias, bool purgeable,
                                                  bool permanent, int* mach_error) {
    if (mach_error) *mach_error = 3; // KERN_NO_SPACE
    if (!size || (size & (kPage - 1)) || size > limit) return {};
    std::unique_lock lock(mutex_);
    // xnu-10002.81.5 vm_map_store.c vm_map_store_find_space_forward:
    // keep first fit. With page alignment a larger request cannot fit
    // in the skipped prefix either. Always recheck the candidate itself.
    const bool resume = align == kPage && hint == first_fit_.hint && size >= first_fit_.size;
    const auto addr = find_free_locked(size, resume ? first_fit_.address : hint, align);
    if (!addr || *addr > limit - size ||
        !map_locked(*addr, size, prot, std::move(tag), false, max_prot, alias, purgeable, permanent, mach_error)) return {};
    if (align == kPage) first_fit_ = {hint, size, *addr};
    return addr;
}

int GuestMemory::map_jit(uint64_t size, uint64_t low, uint64_t limit, int prot, uint8_t alias, uint64_t& address) {
    // xnu-10002.81.5 vm_map.c vm_map_locate_space_anywhere and
    // vm_map_random_address_for_size. VM_MAP_IS_ALIEN is true on iOS.
    std::unique_lock lock(mutex_);
    if (jit_entry_exists_) return 22;
    if (!size || size % kPage || low % kPage || limit <= low || limit > kAddressLimit || size >= limit - low) return 12;
    std::random_device entropy;
    const uint64_t slots = (limit - low - size) / kPage;
    if (!slots) return 12;
    std::uniform_int_distribution<uint64_t> random_page(0, slots - 1);
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        const auto at = low + random_page(entropy) * kPage;
        // vm_shared_region.c maps the complete arm64 shared region as a
        // top-level submap (shared_region.h), including holes between images.
        // vm_map_random_address_for_size cannot allocate inside that entry.
        if (at < kCacheEnd && at + size > kCacheBase) continue;
        const auto next = regions_.lower_bound(at);
        if (next != regions_.end() && next->first < at + size) continue;
        if (next != regions_.begin() && std::prev(next)->first + std::prev(next)->second.size > at) continue;
        if (!map_locked(at, size, prot, "mmap:jit", false, 7, alias, false, false, nullptr)) return 12;
        jit_entry_exists_ = true;
        address = at;
        return 0;
    }
    return 12;
}

bool GuestMemory::map_locked(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed, int max_prot,
                             uint8_t alias, bool purgeable, bool permanent, int* mach_error) {
    if (!base_) return false;
    if (!fixed) {
        auto it = regions_.lower_bound(addr);
        if (it != regions_.end() && it->second.start < addr + size) return false;
        if (it != regions_.begin()) {
            --it;
            if (it->second.start + it->second.size > addr) return false;
        }
    } else {
        if (int kr = check_permanent_overwrite(addr, size)) {
            if (mach_error) *mach_error = kr;
            return false;
        }
        forget_code(addr, size);
        keep_device_pages(addr, size);
        carve(addr, size);
    }
    // vm_map.c::vm_map_enter distinguishes no address space from allocation
    // failure (KERN_RESOURCE_SHORTAGE). BSD mmap retries only the former.
    if (mach_error) *mach_error = 6;
    bool sparse = false;
    std::shared_ptr<void> backing;
#ifdef _WIN32
    // XNU vm_map_enter creates an anonymous entry; vm_fault provides the
    // zero-fill pages on access. Use Windows reservations for large private
    // objects; small allocations retain the cheaper ordinary fastmem path.
    const bool shareable_range = (addr >= image_base && addr + size <= kCacheBase) ||
                                 (addr >= kCacheEnd && addr + size <= kSectionBase);
    sparse = (purgeable && shareable_range) || (!purgeable && (tag == "mmap:jit" || (size >= (uint64_t{256} << 20) &&
             (max_prot & kProtWrite) && (tag == "vm_map" || tag == "mmap:anonymous"))));
    // Below that size and in one kind of host range (host_commit): committed in pieces.
    static const bool eager = std::getenv("IPA_EAGER_COMMIT") != nullptr;
    uint64_t commit_chunk = 0;
    if (!sparse && !purgeable && !eager && size >= (uint64_t{512} << 10) && (max_prot & kProtWrite) && !(prot & kProtExec) &&
        (tag == "vm_map" || tag == "mmap:anonymous") && (shareable_range || addr >= kSectionEnd || addr + size <= image_base)) {
        commit_chunk = std::clamp(std::bit_floor(size / 16), uint64_t{256} << 10, uint64_t{4} << 20);
        if (fixed && !host_decommit(addr, size)) return false;
    } else if (sparse) {
        if ((addr >= image_base && addr + size <= kCacheBase) || (addr >= kCacheEnd && addr + size <= kSectionBase)) {
            HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                                DWORD(size >> 32), DWORD(size), nullptr);
            if (!section) { report_host_memory(size, GetLastError()); return false; }
            backing = std::shared_ptr<void>(section, CloseHandle);
        }
        if (fixed && !host_decommit(addr, size)) return false;
    // Read-only VM objects get a shareable backing when created. The loader
    // can initialize the bytes before applying their final guest protections.
    } else if (!fixed && !purgeable && (max_prot & kProtRead) && !(max_prot & kProtWrite) &&
        ((addr >= image_base && addr + size <= kCacheBase) || (addr >= kCacheEnd && addr + size <= kFileViewEnd))) {
        if (!map_section_pages(addr, size, prot)) return false;
    } else
#endif
    if (!host_commit(addr, size, prot, !fixed)) return false;
    // xnu-10002.81.5 vm_map.c::vm_map_enter creates a distinct zero-fill
    // object in VM_PURGABLE_NONVOLATILE for each VM_FLAGS_PURGABLE allocation.
    auto object = purgeable ? std::make_shared<PurgeableObject>() : nullptr;
    if (object) {
        object->base = addr;
        object->ever_executable = (prot & kProtExec) != 0;
        object->size = size;
        object->section = backing;
        if (backing) object->committed.resize(size_t((size / kPage + 63) / 64));
        remember_purgeable(owned_purgeable_objects_, object);
        if (backing) {
            std::lock_guard registry(purgeable_registry_mutex);
            remember_purgeable(live_purgeable_objects, object);
        }
    }
    // xnu-10002.81.5 vm_shared_region.c::shared_region_make_permanent
    // marks arm64 shared-region entries with neither write nor execute in max_prot.
    const bool immutable_submap = (tag == "dyld-cache" || tag == "dyld-cache-dynamic-data") &&
                                  !(max_prot & (kProtWrite | kProtExec));
    regions_.emplace(addr, Region{addr, size, prot, std::move(tag), max_prot, alias, 0,
                                  std::move(object), permanent, immutable_submap, 0, std::move(backing), addr,
                                  sparse || commit_chunk, commit_chunk});
    note_gap(addr + size); // the rest of the gap
    if (!sparse) note_new(addr, size);
    if (mach_error) *mach_error = 0;
    return true;
}

int GuestMemory::purgable_control(uint64_t address, int control, int& state, std::string& unsupported) {
    // xnu-10002.81.5 mach/vm_purgable.h (control, state and hint masks),
    // vm_user.c::mach_vm_purgable_control and vm_map.c::vm_map_purgable_control.
    constexpr int set = 0, get = 1, purge_all = 2;
    constexpr int volatile_state = 1, empty = 2, deny = 3;
    constexpr int state_mask = 3, all_masks = 0x13773;
    if (control == purge_all) {
        unsupported = "VM_PURGABLE_PURGE_ALL across tasks";
        return 0;
    }
    if (control != get && control != set) return 4; // KERN_INVALID_ARGUMENT
    if (control == set && (state & ~all_masks)) return 4;

    address = page_floor(address);
    const auto lookup = [&]() -> const Region* {
        auto next = regions_.upper_bound(address);
        if (next == regions_.begin()) return nullptr;
        const auto& entry = std::prev(next)->second;
        return address < entry.start + entry.size ? &entry : nullptr;
    };
    // vm_map_purgable_control looks up the object under the target map's
    // read lock. GET requires neither write permission nor a purge of any
    // alias.
    if (control == get) {
        std::shared_lock lock(mutex_);
        const auto* entry = lookup();
        if (!entry) return 1;
        if (!entry->purgeable_object) return 4;
        state = entry->purgeable_object->state.load(std::memory_order_relaxed);
        return 0;
    }
    // xnu-10002.81.5 vm_object.c vm_object_purge acts on every alias.
    // Until export, all aliases (including clips and local remaps) and
    // the owner ledger are protected by this one map.
    std::unique_lock local(mutex_);
    std::unique_lock lifetime(memory_lifetime_mutex, std::defer_lock);
    std::vector<std::unique_lock<MapMutex>> map_locks;
    const auto* entry = lookup();
    if (entry && entry->purgeable_object && entry->purgeable_object->exported) {
        // Never invert lifetime -> maps. Revalidate after the gap, even
        // if a replacement has the same address and protections.
        local.unlock();
        lifetime.lock();
        map_locks.reserve(live_memories.size());
        for (auto* memory : live_memories) map_locks.emplace_back(memory->mutex_);
        entry = lookup();
    }
    if (!entry) return 1; // KERN_INVALID_ADDRESS
    if (!(entry->prot & kProtWrite)) return 2; // KERN_PROTECTION_FAILURE
    const auto& object = entry->purgeable_object;
    if (!object) return 4;
    const int previous = object->state.load(std::memory_order_relaxed);
    if (control == set) {
        // vm_object.c::vm_object_purgable_control returns the previous state.
        // With no pressure-driven eviction, VOLATILE retains its resident pages.
        if ((state & state_mask) == deny) return 4;
        // vm_object_purgable_control: the ordering, behavior and group bits
        // pick the volatile queue the object waits on, and NO_AGING whether
        // it needs a ripe token; both only order pressure-driven purging,
        // which this host does not do. The debug bits (0x3000) purge at once
        // or fault on access.
        if (state & 0x3000) {
            unsupported = "purgeable debug state " + std::to_string(state & 0x3000);
            return 0;
        }
        state &= state_mask;
        // vm_object.c dispatches EMPTY again if an emptied object is made
        // volatile. This also purges pages that faulted in since the last purge.
        const int requested = state == volatile_state && previous == empty ? empty : state;
        if (requested == empty) {
            // vm_object_purge discards the object's unwired pages. Every surviving
            // entry still belongs to that object after protect or partial unmap.
            if (object->ever_executable) {
                unsupported = "purging an object previously mapped executable";
                return 0;
            }
            std::vector<GuestMemory*> maps;
            if (local.owns_lock()) maps.push_back(this);
            else maps.assign(live_memories.begin(), live_memories.end());
            for (auto* memory : maps) {
                for (const auto& [base, region] : memory->regions_) {
                    if (region.purgeable_object != object) continue;
                    auto wired = memory->wire_depth_.lower_bound(base);
                    if (wired != memory->wire_depth_.end() && wired->first < base + region.size) {
                        unsupported = "purging a partially wired object";
                        return 0;
                    }
                }
            }
#ifdef _WIN32
            if (object->section) {
                HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                                    DWORD(object->size >> 32), DWORD(object->size), nullptr);
                if (!handle) { report_host_memory(object->size, GetLastError()); return 6; }
                std::shared_ptr<void> replacement(handle, CloseHandle);
                std::lock_guard object_lock(object->mutex);
                // Keep the old section until every view has been detached. If
                // a detach fails, removed views can still fault the old bytes
                // back in: neither object identity nor stored data was changed.
                for (auto* memory : maps) {
                    for (const auto& [base, region] : memory->regions_) {
                        if (region.purgeable_object == object && !memory->host_decommit(base, region.size)) {
                            unsupported = "host could not detach shared purgeable pages";
                            return 0;
                        }
                    }
                }
                for (auto* memory : maps)
                    for (auto& [_, region] : memory->regions_)
                        if (region.purgeable_object == object) region.anonymous_section = replacement;
                object->section = std::move(replacement);
                purges_ += object->committed_pages;
                object->committed_pages = 0;
                std::fill(object->committed.begin(), object->committed.end(), uint64_t{0});
            } else
#endif
            {
                // Non-view host address ranges retain the existing private
                // implementation and cannot be exported as named objects.
                for (const auto& [base, region] : regions_) {
                    if (region.purgeable_object != object) continue;
                    if (!host_commit(base, region.size, region.prot)) {
                        unsupported = "host could not replace purged pages";
                        return 0;
                    }
                    purges_ += region.size / kPage;
                }
            }
        }
        object->state = requested;
    }
    state = previous;
    return 0;
}

bool GuestMemory::will_need(uint64_t start, uint64_t end) {
    // xnu-10002.81.5 vm/vm_map.c vm_map_willneed: require full coverage
    // before issuing one-shot paging advice, skip unreadable entries and
    // ignore a pager declining the request. Entry access behavior is preserved.
    std::shared_lock lock(mutex_);
    if (end <= start || !covered(start, end-start, kProtNone)) return false;
    auto it = std::prev(regions_.upper_bound(start));
    for (; it != regions_.end() && it->first < end; ++it) {
        const auto& region = it->second;
        if (!(region.prot & kProtRead)) continue;
        const auto lo = std::max(start, it->first), hi = std::min(end, it->first + region.size);
#ifdef _WIN32
        WIN32_MEMORY_RANGE_ENTRY range{ptr(lo), size_t(hi-lo)};
        PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0);
#else
        madvise(ptr(lo), hi-lo, MADV_WILLNEED);
#endif
    }
    return true;
}

std::optional<bool> GuestMemory::free_pages(uint64_t start, uint64_t end) {
    // xnu-10002.81.5 vm_map.c vm_map_msync(VM_SYNC_KILLPAGES |
    // VM_SYNC_CONTIGUOUS): stop at the first hole. Pages encountered
    // before it may already have been advised. Keep the logical mappings.
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(start);
    if (it != regions_.begin()) --it;
    while (start < end) {
        if (it == regions_.end() || it->first > start || it->first + it->second.size <= start) return false;
        const auto& r = it->second;
        const auto next = std::min(end, r.start + r.size);
        // vm_object.c deactivate_pages_in_object drops the pages of internal
        // objects alone; those of a file keep their contents, and so does an
        // object with a shadow or a copy (vm_map_msync: kill_pages is -1). To
        // keep them is always right: the advice allows it and does not ask for it.
        const bool drops = !(r.prot & kProtExec) && (r.tag == "vm_map" || r.tag == "mmap:anonymous");
        if (drops && !outside_device_pages(start, next, [&](uint64_t from, uint64_t to) {
#ifdef _WIN32
            // MADV_FREE holds the map shared: it can invalidate a sample
            // without changing MapMutex::version.
            std::lock_guard reset(reset_mutex_);
            ++reset_version_;
            if (r.commit_chunk) forget_resident(from, to - from);
            if (r.sparse) return committed_runs(ptr(from), to - from, [](uint8_t* p, uint64_t n) {
                return VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE) != nullptr;
            });
            return host_ranges(base_, from, to - from, [&](uint64_t a, uint64_t n, bool) {
                forget_resident(a, n); // Windows can take these pages away
                return VirtualAlloc(ptr(a), n, MEM_RESET, PAGE_READWRITE) != nullptr;
            });
#else
            return madvise(ptr(from), to - from, MADV_FREE) == 0;
#endif
        })) return std::nullopt;
        start = next;
        ++it;
    }
    return true;
}

// Runs operation(from, to) for the parts of the range that no buffer of the
// device holds. XNU-10002.81.5 IOMemoryDescriptor.cpp: prepare wires
// the pages until complete. vm_object.c deactivate_pages_in_object
// leaves the contents of wired pages alone.
template<class Operation>
bool GuestMemory::outside_device_pages(uint64_t from, uint64_t to, Operation operation) const {
    std::vector<std::pair<uint64_t, uint64_t>> held;
    for (const auto& item : device_pages_) {
        if (item.start >= to || from >= item.end) continue;
        if (const auto pages = item.pages.lock()) held.emplace_back(item.start, item.end);
    }
    std::sort(held.begin(), held.end());
    for (const auto& [start, end] : held) {
        if (from < start && !operation(from, start)) return false;
        from = std::max(from, end);
    }
    return from >= to || operation(from, to);
}

bool GuestMemory::mark_reusable(uint64_t addr, uint64_t size) {
    // xnu-10002.81.5 vm/vm_map.c vm_map_reusable_pages: require a
    // mapped range without holes; the private pages may be reclaimed.
    if (!size || ((addr | size) & (kPage - 1)) || addr >= kAddressLimit || size > kAddressLimit - addr)
        return false;
    std::unique_lock lock(mutex_);
    if (!covered(addr, size, kProtNone)) return false;
#ifdef _WIN32
    for (auto it = std::prev(regions_.upper_bound(addr)); it != regions_.end() && it->first < addr + size; ++it) {
        const auto lo = std::max(it->first, addr), hi = std::min(it->first + it->second.size, addr + size);
        if (!outside_device_pages(lo, hi, [&](uint64_t from, uint64_t to) {
            if (!committed_runs(ptr(from), to - from, [](uint8_t* p, uint64_t n) {
                return VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE) != nullptr;
            })) return false;
            if (!it->second.sparse || it->second.commit_chunk) forget_resident(from, to - from);
            return true;
        })) return false;
    }
    return true;
#else
    return madvise(base_ + addr, size, MADV_FREE) == 0;
#endif
}

std::shared_ptr<DevicePages> GuestMemory::hold_for_device(uint64_t addr, uint64_t size) {
    if (!size || addr >= kAddressLimit || size > kAddressLimit - addr) return {};
    const uint64_t start = page_floor(addr), length = page_ceil(addr + size) - start;
    std::unique_lock lock(mutex_);
    std::erase_if(device_pages_, [](const auto& held) { return held.pages.expired(); });
    // Another object over the same pages, as when an image is drawn again.
    for (const auto& held : device_pages_) {
        if (held.start != start || held.end != start + length) continue;
        if (auto pages = held.pages.lock(); pages && pages->kept.empty()) return pages;
    }
    auto pages = std::make_shared<DevicePages>();
    pages->start = start;
    pages->size = length;
    device_pages_.push_back({start, start + length, pages});
    return pages;
}

std::shared_ptr<DevicePages> GuestMemory::held_for_device(uint64_t addr) const {
    std::shared_lock lock(mutex_);
    for (auto it = device_pages_.rbegin(); it != device_pages_.rend(); ++it) {
        if (addr < it->start || addr >= it->end) continue;
        if (auto pages = it->pages.lock(); pages && pages->kept.empty()) return pages;
    }
    return {};
}

void GuestMemory::keep_device_pages(uint64_t addr, uint64_t size) {
    for (const auto& held : device_pages_) {
        if (held.start >= addr + size || addr >= held.end) continue;
        const auto pages = held.pages.lock();
        if (!pages) continue;
        const uint64_t end = std::min(addr + size, pages->start + pages->size);
        for (uint64_t page = std::max(addr, pages->start); page < end; page += kPage) {
            // A page the task cannot read has no bytes to take here: a later
            // use of it stops with its address.
            if (pages->kept.contains(page) || !covered(page, kPage, kProtRead, true)) continue;
            auto bytes = std::make_unique_for_overwrite<uint8_t[]>(kPage);
            std::memcpy(bytes.get(), ptr(page), kPage);
            pages->kept.emplace(page, std::move(bytes));
        }
    }
}

// Runs operation(host bytes or null, address, offset, length) for each part of
// the range, null when the task's own mapping has the part.
template<class Operation>
bool GuestMemory::each_device_piece(const DevicePages* pages, uint64_t addr, uint64_t n, Operation operation) const {
    if (!pages || pages->kept.empty()) return operation(static_cast<uint8_t*>(nullptr), addr, uint64_t{0}, n);
    for (uint64_t at = 0; at < n;) {
        const uint64_t page = page_floor(addr + at), part = std::min(n - at, page + kPage - (addr + at));
        const auto kept = pages->kept.find(page);
        if (!operation(kept == pages->kept.end() ? nullptr : kept->second.get() + (addr + at - page), addr + at, at, part)) return false;
        at += part;
    }
    return true;
}

bool GuestMemory::device_check(const DevicePages* pages, uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    return each_device_piece(pages, addr, size, [&](uint8_t* kept, uint64_t at, uint64_t, uint64_t part) {
        return kept || checked_access(at, part, need);
    });
}

bool GuestMemory::device_read(const DevicePages* pages, uint64_t addr, void* out, size_t n) const {
    std::shared_lock lock(mutex_);
    return each_device_piece(pages, addr, n, [&](uint8_t* kept, uint64_t at, uint64_t offset, uint64_t part) {
        if (!kept && !checked_access(at, part, kProtRead)) return false;
        std::memcpy(static_cast<uint8_t*>(out) + offset, kept ? kept : base_ + at, size_t(part));
        return true;
    });
}

std::optional<GuestMemory::LockedAccess> GuestMemory::device_access(const DevicePages* pages, uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    if ((pages && !pages->kept.empty()) || !checked_access(addr, size, need)) return std::nullopt;
    return LockedAccess{std::move(lock), ptr(addr)};
}

bool GuestMemory::device_write(const DevicePages* pages, uint64_t addr, const void* in, size_t n) {
    std::shared_lock lock(mutex_);
    return each_device_piece(pages, addr, n, [&](uint8_t* kept, uint64_t at, uint64_t offset, uint64_t part) {
        if (!kept && !checked_access(at, part, kProtWrite)) return false;
        std::memcpy(kept ? kept : base_ + at, static_cast<const uint8_t*>(in) + offset, size_t(part));
        return true;
    });
}

bool GuestMemory::device_pages_unmapped(const DevicePages& pages) const {
    std::shared_lock lock(mutex_);
    return !pages.kept.empty();
}

bool GuestMemory::unmap(uint64_t addr, uint64_t size, bool remove_shared_region, int* mach_error) {
    if (mach_error) *mach_error = 1; // KERN_INVALID_ADDRESS
    if ((addr | size) & (kPage - 1) || addr >= kAddressLimit || size > kAddressLimit - addr) return false;
    std::unique_lock lock(mutex_);
    return unmap_locked(addr, size, remove_shared_region, mach_error);
}

bool GuestMemory::unmap_locked(uint64_t addr, uint64_t size, bool remove_shared_region, int* mach_error) {
    const uint64_t end = addr + size;
    keep_device_pages(addr, size);
    forget_code(addr, size);
    split_at(addr);
    split_at(end);
    for (auto it = regions_.lower_bound(addr); it != regions_.end() && it->first < end;) {
        auto& r = it->second;
        if (r.immutable_submap_entry && !remove_shared_region) {
            if (mach_error) *mach_error = 2;
            return false;
        }
        if (r.permanent && !remove_shared_region) {
            remove_user_wires(r.start, r.start + r.size);
            if (!protect_region(r, r.start, r.size, kProtNone)) return false;
            r.prot = r.max_prot = kProtNone;
            ++it;
        } else {
            if (!host_decommit(r.start, r.size)) {
                std::fprintf(stderr, "[memory] the host cannot release %#llx + %#llx of %s (error %lu)\n", r.start + 0ull, r.size + 0ull, r.tag.c_str(), GetLastError());
                return false;
            }
            const uint64_t removed = r.start;
            it = regions_.erase(it);
            note_gap(removed);
        }
    }
    return true;
}

std::optional<bool> GuestMemory::advise_reusable(uint64_t start, uint64_t end, int advice, std::string* why) {
    const auto unsupported = [&](std::string reason) -> std::optional<bool> {
        if (why) *why = std::move(reason);
        return std::nullopt;
    };
    // xnu-10002.81.5 vm/vm_map.c vm_map_range_check, vm_map_entry_is_reusable,
    // vm_map_{reusable,reuse}_pages and vm_map_can_reuse. Alias values are
    // VM_MEMORY_MALLOC* and VM_MEMORY_REALLOC in mach/vm_statistics.h.
    std::unique_lock lock(mutex_);
    auto it = regions_.upper_bound(start);
    if (it == regions_.begin()) return false;
    --it;
    if (it->second.start + it->second.size <= start || !covered(start, end - start, kProtNone)) return false;
    for (; it != regions_.end() && it->first < end; ++it) {
        auto& region = it->second;
        const auto alias = region.alias;
        const bool malloc_region = (alias >= 1 && alias <= 3) || (alias >= 6 && alias <= 9);
        if (malloc_region && (region.prot != (kProtRead | kProtWrite) || region.max_prot != 7)) return false;
        if (advice == 7) {
            if (!(region.prot & kProtWrite)) return false;
            // Only the pages of internal objects are dropped (see free_pages), and
            // to keep them all is as right: the range counts as reusable alone.
            if ((region.tag != "vm_map" && region.tag != "mmap:anonymous") || (region.prot & kProtExec)) {
                if (alias == 3 || alias == 9) region.alias = 8;
                continue;
            }
            const auto lo = std::max(start, region.start), hi = std::min(end, region.start + region.size);
            // vm_object.c deactivate_pages_in_object leaves wired pages (and
            // their contents) alone; the pages between them are discarded.
            std::optional<std::string> failed;
            const auto discard = [&](uint64_t from, uint64_t to) {
                if (from >= to) return true;
                // Just this part is counted: an allocator advises page after page of a large region, and other
                // threads, also with the IPC domain locked, wait for the map meanwhile.
                const uint64_t held = region.commit_chunk ? committed_bytes(ptr(from), to - from) : 0;
                // Private, unshared anonymous pages may be discarded immediately.
                // Recommit zero pages with their old protection and logical mapping.
                if (region.anonymous_section) {
#ifdef _WIN32
                    // Reusable pages may retain bytes, including through aliases.
                    if (!committed_runs(ptr(from), to - from, [](uint8_t* p, uint64_t n) {
                        return VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE) != nullptr;
                    })) failed = "MEM_RESET of shared anonymous pages failed (" + std::to_string(GetLastError()) + ")";
#endif
                } else if (region.sparse ? !host_decommit(from, to - from) : !host_commit(from, to - from, region.prot)) {
#ifdef _WIN32
                    const auto error = GetLastError();
#else
                    const auto error = errno;
#endif
                    failed = std::string(region.sparse ? "decommit" : "recommit") + " failed (" + std::to_string(error) + ")";
                }
                if (held && !failed) regions_.add_committed(region, committed_bytes(ptr(from), to - from) - held);
                return !failed;
            };
            const auto failure = [&] {
                if (region.commit_chunk) regions_.refresh_committed(lo, hi - lo);
                return unsupported(*failed);
            };
            uint64_t from = lo;
            for (auto wired = wire_depth_.lower_bound(lo); wired != wire_depth_.end() && wired->first < hi; ++wired) {
                if (!outside_device_pages(from, wired->first, discard)) return failure();
                from = wired->first + kPage;
            }
            if (from < hi && !outside_device_pages(from, hi, discard)) return failure();
            if (alias == 3 || alias == 9) region.alias = 8;
        } else if (advice == 8 && alias == 8) region.alias = 9;
    }
    return true;
}

#ifdef _WIN32
bool GuestMemory::attach_page(uint64_t address, const SectionPage& page, int prot) {
    if (!isolate_placeholder(ptr(address))) return false;
    // Hold ownership before publishing the view so an allocation failure
    // cannot leave a Windows view without a backing record.
    auto [entry, inserted] = section_pages_.emplace(address, page);
    if (!inserted) return false;
    try {
        if (page.anonymous_object) shared_pages_.emplace(page.anonymous_object.get(), address);
    } catch (...) {
        section_pages_.erase(entry);
        throw;
    }
    if (MapViewOfFile3(page.handle.get(), GetCurrentProcess(), ptr(address), page.offset, kPage,
                       MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) == ptr(address)) {
        DWORD previous;
        if (VirtualProtect(ptr(address), kPage, win_prot(prot), &previous)) return true;
        UnmapViewOfFile2(GetCurrentProcess(), ptr(address), MEM_PRESERVE_PLACEHOLDER);
    }
    shared_pages_.erase({page.anonymous_object.get(), address});
    section_pages_.erase(entry);
    return false;
}

bool GuestMemory::map_section_pages(uint64_t addr, uint64_t size, int prot) {
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        DWORD(size >> 32), DWORD(size), nullptr);
    if (!section) return false;
    std::shared_ptr<void> owner(section, CloseHandle);
    uint64_t installed = 0;
    try {
        while (installed < size && attach_page(addr + installed, {owner, installed}, prot)) installed += kPage;
    } catch (const std::bad_alloc&) {
        // The prefix is released below with all its section references.
    }
    if (installed != size) {
        if (installed) host_decommit(addr, installed);
        return false;
    }
    zero_fills_ += size / kPage;
    return true;
}
#endif

int GuestMemory::export_memory_entry(uint64_t source, uint64_t size, int requested_prot, bool protection_is_mask,
                                      std::shared_ptr<MemoryEntryBacking>& backing, int& allowed_prot,
                                      std::string& unsupported, bool single_object) {
    // xnu-10002.81.5 vm_user.c::mach_make_memory_entry_internal and
    // vm_map.c::vm_map_copy_extract(copy=false): retain the actual objects.
    if (!size || ((source | size) & (kPage - 1)) || source >= kAddressLimit || size > kAddressLimit - source ||
        (requested_prot & ~7)) return 4;
    // A section may already have aliases in another task when it is first
    // named. Attach its accounting metadata to every existing alias while
    // their lifetimes and map tables are stable. This is an export-only cost.
    std::lock_guard lifetime(memory_lifetime_mutex);
    std::vector<std::unique_lock<MapMutex>> map_locks;
    map_locks.reserve(live_memories.size());
    for (auto* memory : live_memories) map_locks.emplace_back(memory->mutex_);
    return extract_locked(source, size, requested_prot, protection_is_mask, backing, allowed_prot,
                          unsupported, single_object, false);
}

int GuestMemory::extract_locked(uint64_t source, uint64_t size, int requested_prot, bool protection_is_mask,
                                std::shared_ptr<MemoryEntryBacking>& backing, int& allowed_prot,
                                std::string& unsupported, bool single_object, bool local_remap) {
    if (single_object) {
        // vm_map.c vm_map_copy_extract(vmkf_copy_single_object) stops after
        // the first map entry, even when the next entry uses the same object.
        // Clamp before checking coverage/protection of the requested tail.
        const auto after = regions_.upper_bound(source);
        if (after == regions_.begin()) return 1;
        const auto& first = std::prev(after)->second;
        if (source >= first.start + first.size) return 1;
        size = std::min(size, first.start + first.size - source);
    }
    if (!covered(source, size, kProtNone)) return 1;
    if (!copy_deferred_files(source, size)) return 6;
    int permitted = 7, maximum = 7;
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        permitted &= it->second.prot;
        maximum &= it->second.max_prot;
    }
    const int result_prot = protection_is_mask ? requested_prot & permitted : requested_prot;
    if (protection_is_mask ? !result_prot : (requested_prot & ~(permitted & maximum))) return 2;
#ifdef _WIN32
    if (source >= kCacheBase && source + size <= kCacheEnd) {
        // Cache text is already a read-only file section. Retain that exact
        // object and offset; never replace the immutable source mapping or
        // label a snapshot as shared storage.
        auto result = std::make_shared<MemoryEntryBacking>();
        result->size = size;
        result->single_object = single_object;
        for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
            const auto& region = it->second;
            const auto start = std::max(source, region.start);
            const auto length = std::min(source + size, region.start + region.size) - start;
            const auto found = std::find_if(cache_file_backings_.begin(), cache_file_backings_.end(),
                [&](const auto& view) { return start >= view.start && start - view.start < view.size &&
                    length <= view.size - (start - view.start) && view.file_id == region.shared_cache_file_id; });
            if (found == cache_file_backings_.end() || !region.shared_cache_file_id ||
                ((region.prot | region.max_prot) & kProtWrite)) {
                unsupported = "exporting a private shared-cache memory object";
                return 0;
            }
            result->pieces.push_back({start - source, length, found->section, found->offset + start - found->start, {}, {}, true});
        }
        backing = std::move(result);
        allowed_prot = result_prot;
        return 0;
    }
    if (!((source >= image_base && source + size <= kCacheBase) ||
          (source >= kCacheEnd && source + size <= kSectionBase))) {
        unsupported = "named memory source outside host section-view ranges";
        return 0;
    }
    // Validation precedes any host-layout change, including wired pages which
    // cannot be migrated from a private allocation without changing wiring.
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        const auto& region = it->second;
        if (region.private_vnode) {
            unsupported = "sharing an unshadowed private vnode view";
            return 0;
        }
        if (region.purgeable_object && !region.purgeable_object->section) {
            unsupported = "exporting a private host purgeable object";
            return 0;
        }
        if (!region.file_eof && !region.anonymous_section && !section_pages_.contains(std::max(source, region.start))) {
            if (file_pages_.contains(std::max(source, region.start))) {
                unsupported = "sharing a vnode page without a pager size";
                return 0;
            }
            auto wired = wire_depth_.lower_bound(std::max(source, region.start));
            if (wired != wire_depth_.end() && wired->first < std::min(source + size, region.start + region.size)) {
                unsupported = "exporting wired private memory";
                return 0;
            }
        }
    }
    try {
        auto result = std::make_shared<MemoryEntryBacking>();
        result->size = size;
        result->single_object = single_object;
        // vm_map_remap_extract clips the *new* entries. Do not shorten
        // a later single-object export by splitting an existing file view.
        for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
            if (it->second.file_eof || it->second.anonymous_section || section_pages_.contains(it->first)) continue;
            if (it->first < source) {
                split_at(source);
                ++it;
            }
            if (it->first + it->second.size > source + size) split_at(source + size);
            auto& region = it->second;
            // A private Windows allocation has no transferable object handle.
            // Move its bytes into a section and replace the source mapping too;
            // a snapshot kept only by the named entry would not implement SHARE.
            HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                                DWORD(region.size >> 32), DWORD(region.size), nullptr);
            if (!handle) { report_host_memory(region.size, GetLastError()); return 6; }
            std::shared_ptr<void> section(handle, CloseHandle);
            void* view = MapViewOfFile(handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(region.size));
            if (!view) { report_host_memory(region.size, GetLastError()); return 6; }
            std::shared_ptr<void> temporary(view, [](void* p) { UnmapViewOfFile(p); });
            if (VirtualAlloc(view, SIZE_T(region.size), MEM_COMMIT, PAGE_READWRITE) != view) {
                report_host_memory(region.size, GetLastError());
                return 6;
            }
            auto object = anonymous_object_for(section);
            // Allocate bookkeeping before freezing the source. It becomes
            // visible only after the actual copy below succeeds.
            {
                std::lock_guard object_lock(object->mutex);
                for (uint64_t word = 0; word < (region.size / kPage + 63) / 64; ++word)
                    object->observed.emplace(word, 0);
            }
            // Freeze writes before copying and keep the source read-only until
            // its old storage has gone. A fastmem write fault enters Cpu's
            // checked callback, which waits for our map lock and then writes
            // to the published shared section instead of the old allocation.
            if (!host_protect(region.start, region.size, kProtRead)) {
                if (!host_protect(region.start, region.size, region.prot))
                    unsupported = "restoring source protection after a failed shared export";
                return 6;
            }
            std::memcpy(view, ptr(region.start), SIZE_T(region.size));
            observe_anonymous_range(object, 0, region.size);
            forget_code(region.start, region.size);
            if (!host_decommit(region.start, region.size)) {
                // host_decommit can detach a prefix before a later host error.
                // Adopt the copied backing only for pages actually detached;
                // untouched private pages retain their original object/bytes.
                const Region original = region;
                for (uint64_t at = original.start; at < original.start + original.size; at += kPage) {
                    MEMORY_BASIC_INFORMATION info{};
                    if (!VirtualQuery(ptr(at), &info, sizeof info)) {
                        unsupported = "querying a source page after a failed shared export";
                        continue;
                    }
                    if (info.State == MEM_RESERVE) {
                        split_at(at);
                        split_at(at + kPage);
                        auto& detached = regions_.at(at);
                        detached.anonymous_section = section;
                        detached.object_origin = original.start;
                        detached.sparse = true;
                        detached.anonymous_object = object;
                        regions_.recount(detached);
                    } else if (!host_protect(at, kPage, original.prot)) {
                        unsupported = "restoring source protection after a failed shared export";
                    }
                }
                return 6;
            }
            region.anonymous_section = std::move(section);
            region.object_origin = region.start;
            region.sparse = true;
            region.anonymous_object = std::move(object);
            regions_.recount(region);
        }
        for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
            auto& region = it->second;
            region.is_shared = region.aliased = true;
            const auto start = std::max(region.start, source);
            const auto end = std::min(region.start + region.size, source + size);
            if (region.file_eof) {
                // vm_map_remap_extract(copy=false): VME_OBJECT and VME_OFFSET.
                // Only MAP_SHARED has vnode pages here. MAP_PRIVATE already
                // has a private shadow (materialized by kernel_files.cpp).
                const auto& view = *file_view_pages_.at(start);
                auto& piece = result->pieces.emplace_back();
                piece.start = start - source;
                piece.size = end - start;
                piece.offset = view.offset;
                piece.file_tag = region.tag;
                piece.eof = region.file_eof;
                piece.file_pages.reserve(piece.size / kPage);
                for (auto at = start; at < end; at += kPage)
                    piece.file_pages.push_back(file_pages_.at(at));
            } else if (region.anonymous_section) {
                if (!local_remap && region.purgeable_object) region.purgeable_object->exported = true;
                if (!local_remap && !region.purgeable_object && !region.readonly_file_section) {
                    const auto object = region.anonymous_object ? region.anonymous_object : anonymous_object_for(region.anonymous_section);
                    for (auto* memory : live_memories) memory->bind_anonymous_object(object);
                }
                // Purgeable entries retain the mutable object, not an obsolete
                // section handle which would keep purged physical pages alive.
                result->pieces.push_back({start - source, end - start,
                    region.purgeable_object ? std::shared_ptr<void>{} : region.anonymous_section,
                    start - region.object_origin, region.purgeable_object, region.anonymous_object,
                    region.readonly_file_section});
            } else {
                for (uint64_t at = start; at < end; at += kPage) {
                    const auto page = section_pages_.find(at);
                    if (page == section_pages_.end()) {
                        unsupported = "exporting a source page without shared storage";
                        return 0;
                    }
                    if (!local_remap && !page->second.anonymous_object) {
                        const auto object = anonymous_object_for(page->second.handle);
                        for (auto* memory : live_memories) memory->bind_anonymous_object(object);
                    }
                    if (!result->pieces.empty()) {
                        auto& last = result->pieces.back();
                        if (at != start && last.section == page->second.handle &&
                            last.offset + last.size == page->second.offset) {
                            last.size += kPage;
                            continue;
                        }
                    }
                    result->pieces.push_back({at - source, kPage, page->second.handle, page->second.offset, {},
                                               page->second.anonymous_object});
                }
            }
        }
        backing = std::move(result);
        allowed_prot = result_prot;
    } catch (const std::bad_alloc&) {
        return 6;
    }
#else
    unsupported = "host named memory section views";
#endif
    return 0;
}

int GuestMemory::map_memory_entry(uint64_t& target, uint64_t size, const std::shared_ptr<MemoryEntryBacking>& backing,
                                   uint64_t object_offset, int current, int maximum, bool overwrite,
                                   std::string& unsupported, bool anywhere, bool random, uint64_t mask, uint64_t limit,
                                   bool private_copy, uint8_t inheritance) {
    // vm_map_enter_mem_object_helper maps the complete VM_SHARE entry list.
    // MIG checks the caller's initial_size, data offset and port protection.
    if (!backing || !size || ((current | maximum) & ~7)) return 4;
    if ((current & (kProtWrite | kProtExec)) == (kProtWrite | kProtExec)) return 2;
    if (current & kProtExec) {
        unsupported = "mapping an executable named memory entry";
        return 0;
    }
    if (!backing->single_object && (object_offset || size != backing->size)) {
        unsupported = "mapping a partial named memory entry list";
        return 0;
    }
    if (object_offset > backing->size || size > backing->size - object_offset ||
        (object_offset & (kPage - 1))) return 4;
    if ((size & (kPage - 1)) || limit > kAddressLimit || size > limit ||
        (mask & (mask + 1))) return 4;
    std::unique_lock lock(mutex_);
    if (overwrite && !(private_copy && backing->single_object)) {
        unsupported = "overwriting a named memory entry mapping";
        return 0;
    }
    uint64_t address = target;
    if (anywhere) {
        if (mask >= limit || limit <= image_base || size >= limit - image_base) return 3;
        const uint64_t alignment = std::max(mask + 1, kPage);
        if (random) {
            std::random_device entropy;
            const uint64_t slots = (limit - image_base - size) / kPage;
            if (!slots) return 3;
            std::uniform_int_distribution<uint64_t> pick(0, slots - 1);
            bool found = false;
            for (unsigned i = 0; i < 1000; ++i) {
                const uint64_t at = (image_base + pick(entropy) * kPage + alignment - 1) & ~(alignment - 1);
                if (at >= limit || size > limit - at || (at < kCacheEnd && at + size > kCacheBase)) continue;
                const auto after = regions_.lower_bound(at);
                if (after != regions_.end() && after->first < at + size) continue;
                if (after != regions_.begin() && std::prev(after)->first + std::prev(after)->second.size > at) continue;
                address = at;
                found = true;
                break;
            }
            if (!found) return 3;
        } else {
            auto free = find_free_locked(size, std::max(target, image_base), alignment);
            if (free && *free < kCacheEnd && *free + size > kCacheBase)
                free = find_free_locked(size, kCacheEnd, alignment);
            if (!free || *free > limit - size) return 3;
            address = *free;
        }
    }
    if ((address & (kPage - 1)) || address >= limit || size > limit - address) return 3;
    auto after = regions_.lower_bound(address);
    if (!overwrite && ((after != regions_.end() && after->first < address + size) ||
        (after != regions_.begin() && std::prev(after)->first + std::prev(after)->second.size > address))) return 3;
    if (overwrite) {
        if (const auto kr = check_permanent_overwrite(address, size)) return kr;
    }
#ifdef _WIN32
    if (!((address >= image_base && address + size <= kCacheBase) ||
          (address >= kCacheEnd && address + size <= kSectionBase))) {
        unsupported = "named memory destination outside host section-view ranges";
        return 0;
    }
    if (private_copy) {
        // vm_map.c vm_map_enter_mem_object_helper -> vm_object_copy_strategically:
        // subsequent writes to either mapping are independent. Materialize an
        // eager snapshot here, as remap_copy does, rather than leave a live alias.
        // An entry list is copied whole (object_offset 0, its full size), piece by piece.
        try {
            std::vector<uint8_t> bytes(size, 0);
            uint64_t copied = 0;
            for (const auto& piece : backing->pieces) {
                const auto begin = std::max(piece.start, object_offset);
                const auto end = std::min(piece.start + piece.size, object_offset + size);
                if (begin >= end) continue;
                if (piece.eof) {
                    for (uint64_t at = begin; at < end; at += kPage) {
                        const auto relative = at - piece.start;
                        if (piece.offset + relative >= page_ceil(piece.eof->load(std::memory_order_acquire))) {
                            unsupported = "copying vnode pages beyond EOF";
                            return 0;
                        }
                        std::memcpy(bytes.data() + (at - object_offset), piece.file_pages.at(relative / kPage)->data(), kPage);
                        copied += kPage;
                    }
                    continue;
                }
                std::unique_lock<std::mutex> object_lock;
                if (piece.purgeable) object_lock = std::unique_lock(piece.purgeable->mutex);
                const auto section = piece.purgeable ? piece.purgeable->section : piece.section;
                if (!section) return 4;
                const auto offset = piece.offset + begin - piece.start;
                const auto aligned = offset & ~uint64_t(0xffff); // Windows allocation granularity
                const auto length = end - begin, span = offset - aligned + length;
                void* view = MapViewOfFile(section.get(), FILE_MAP_READ, DWORD(aligned >> 32), DWORD(aligned), SIZE_T(span));
                if (!view) { report_host_memory(span, GetLastError()); return 6; }
                std::shared_ptr<void> owner(view, [](void* p) { UnmapViewOfFile(p); });
                // Untouched SEC_RESERVE pages are zero. Do not dereference or
                // commit those pages merely to copy their logical zero contents.
                auto* cursor = static_cast<uint8_t*>(view) + offset - aligned;
                auto* finish = cursor + length;
                while (cursor < finish) {
                    MEMORY_BASIC_INFORMATION info{};
                    if (!VirtualQuery(cursor, &info, sizeof info)) return 6;
                    auto* stop = std::min(finish, static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize);
                    const auto count = size_t(stop - cursor);
                    if (!count) return 6;
                    if (info.State == MEM_COMMIT)
                        std::memcpy(bytes.data() + begin - object_offset + (cursor - (static_cast<uint8_t*>(view) + offset - aligned)), cursor, count);
                    cursor = stop;
                }
                copied += length;
            }
            if (copied != size) return 4;
            // Prepare metadata before committing; every failure leaves the
            // destination absent and preserves the source/entry references.
            RegionMap prepared;
            prepared.base = base_;
            prepared.emplace(address, Region{address, size, current, "vm_map:memory-copy", maximum});
            prepared.at(address).inheritance = inheritance;
            if (overwrite) {
                forget_code(address, size);
                keep_device_pages(address, size);
            }
            if (!host_commit(address, size, kProtRead | kProtWrite, !overwrite)) return 6;
            std::memcpy(ptr(address), bytes.data(), size);
            if (!host_protect(address, size, current)) {
                host_decommit(address, size);
                if (overwrite) regions_.refresh_committed(address, size);
                return 6;
            }
            if (overwrite) carve(address, size);
            regions_.merge(prepared);
            note_gap(address + size);
            target = address;
            return 0;
        } catch (const std::bad_alloc&) { return 6; }
    }
    const int kr = install_shared_locked(address, size, *backing, object_offset, current, maximum,
                                         inheritance, 0, false, unsupported);
    if (!kr) target = address;
    return kr;
#else
    unsupported = "host named memory section views";
    return 0;
#endif
}

int GuestMemory::install_shared_locked(uint64_t address, uint64_t size, const MemoryEntryBacking& backing,
                                       uint64_t object_offset, int current, int maximum, uint8_t inheritance,
                                       uint64_t remap_source, bool overwrite, std::string& unsupported) {
    // Stage all references (including overlapping source pages) before
    // vm_map_remap_range_allocate. Only a checked fault attaches a new view.
    try {
        RegionMap prepared;
        prepared.base = base_;
        decltype(file_pages_) files;
        decltype(file_view_pages_) views;
        uint64_t consumed = 0;
        for (const auto& piece : backing.pieces) {
            const auto begin = std::max(piece.start, object_offset);
            const auto end = std::min(piece.start + piece.size, object_offset + size);
            if (begin >= end) continue;
            const auto offset = piece.offset + begin - piece.start;
            const auto length = end - begin;
            if (begin - object_offset != consumed || ((offset | length) & (kPage - 1))) return 4;
            const uint64_t at = address + consumed;
            Region region{at, length, current, "vm_map:memory-entry", maximum};
            if (remap_source) {
                const auto& src = std::prev(regions_.upper_bound(remap_source + consumed))->second;
                region.tag = "vm_remap:shared";
                region.is_shared = true;
                region.prot = src.prot;
                region.max_prot = src.max_prot;
                region.alias = src.alias;
                region.behavior = src.behavior;
            }
            region.inheritance = inheritance;
            region.object_origin = at - offset;
            region.aliased = true;
            if (piece.eof) {
                region.tag = piece.file_tag;
                region.file_eof = piece.eof;
                for (uint64_t i = 0; i < length; i += kPage) {
                    auto view = std::make_unique<FileViewPage>();
                    view->offset = offset + i;
                    views.emplace(at + i, std::move(view));
                    files.emplace(at + i, piece.file_pages.at((begin - piece.start + i) / kPage));
                }
            } else {
                auto section = piece.purgeable ? piece.purgeable->section : piece.section;
                if (!section || (piece.purgeable && (offset > piece.purgeable->size ||
                    length > piece.purgeable->size - offset))) return 4;
                region.purgeable_object = piece.purgeable;
                region.anonymous_object = piece.anonymous_object;
                region.anonymous_section = std::move(section);
                region.readonly_file_section = piece.readonly_file;
                region.sparse = true;
                if (piece.purgeable && (region.prot & kProtExec)) piece.purgeable->ever_executable = true;
            }
            prepared.emplace(at, std::move(region));
            consumed += length;
        }
        if (consumed != size) return 4;
        if (overwrite) {
            // vm_map_delete(NO_YIELD): keep the map locked across eviction,
            // detach and publication. Unlike vm_map_enter, vm_map_remap
            // disposes its zap list even when a permanent entry survives.
            int error = 0;
            if (!unmap_locked(address, size, false, &error)) {
                if (!error) unsupported = "host could not detach overwritten VM views";
                return error;
            }
            const auto next = regions_.lower_bound(address);
            if (next != regions_.end() && next->first < address + size) return 3;
        }
        file_pages_.merge(files);
        file_view_pages_.merge(views);
        regions_.merge(prepared);
        note_gap(address + size);
    } catch (const std::bad_alloc&) {
        return 6;
    }
    return 0;
}

int GuestMemory::remap_shared(uint64_t& target, uint64_t source, uint64_t size, bool overwrite,
                              int& current, int& maximum, std::string& unsupported, bool anywhere, bool random,
                              uint64_t mask, uint64_t limit, uint8_t inheritance) {
    // xnu-10002.81.5 vm_map.c::vm_map_remap_extract: copy=false maps the
    // same objects/offsets and preserves per-entry protections. Removing or
    // reusing a source address cannot change the identity of the destination.
    std::unique_lock lock(mutex_);
    if (!covered(source, size, kProtNone)) return 1;
    if (!copy_deferred_files(source, size)) return 6;
    if (anywhere) {
        overwrite = false; // vm_map_locate_space never removes entries
        if (mask == UINT64_MAX) return 3;
        const uint64_t alignment = mask + 1;
        if (limit <= image_base || limit > kAddressLimit || size >= limit - image_base) return 3;
        if (random) {
            // vm_map_random_address_for_size followed by mask alignment.
            std::random_device entropy;
            std::uniform_int_distribution<uint64_t> pick(0, (limit - image_base - size) / kPage - 1);
            bool found = false;
            for (unsigned i = 0; i < 1000; ++i) {
                const auto hint = image_base + pick(entropy) * kPage;
                const auto at = page_ceil((hint + mask) & ~mask);
                if (at < hint || at >= limit || size > limit - at ||
                    (at < kCacheEnd && at + size > kCacheBase)) continue;
                const auto after = regions_.lower_bound(at);
                if (after != regions_.end() && after->first < at + size) continue;
                if (after != regions_.begin() && std::prev(after)->first + std::prev(after)->second.size > at) continue;
                target = at;
                found = true;
                break;
            }
            if (!found) return 3;
        } else {
            if (target >= limit) return 3;
            auto free = find_free_locked(size, std::max(target, image_base), alignment);
            if (free && *free < kCacheEnd && *free + size > kCacheBase)
                free = find_free_locked(size, kCacheEnd, alignment);
            if (!free || *free > limit - size) return 3;
            target = *free;
        }
    }
    if (!anywhere && (target & mask)) return 3;
    if (target < image_base || target >= limit || size > limit - target) return 1;
    auto next = regions_.lower_bound(target);
    if (!overwrite && ((next != regions_.end() && next->first < target + size) ||
        (next != regions_.begin() && std::prev(next)->second.start + std::prev(next)->second.size > target))) return 3;
    if (!((target >= image_base && target + size <= kCacheBase) ||
          (target >= kCacheEnd && target + size <= kSectionBase))) {
        if (overwrite) {
            // vm_map_delete_submap_recurse rejects permanent children.
            if (next != regions_.begin()) --next;
            for (; next != regions_.end() && next->first < target + size; ++next)
                if (next->first + next->second.size > target && next->second.immutable_submap_entry) return 2;
        }
        unsupported = "shared destination outside placeholder ranges";
        return 0;
    }
    std::shared_ptr<MemoryEntryBacking> backing;
    int unused = 0;
    if (const auto kr = extract_locked(source, size, 0, false, backing, unused, unsupported, false, true)) return kr;
    if (!unsupported.empty()) return 0;
    current = maximum = 7;
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        current &= it->second.prot;
        maximum &= it->second.max_prot;
    }
    return install_shared_locked(target, size, *backing, 0, current, maximum, inheritance, source, overwrite, unsupported);
}

int GuestMemory::remap_copy(uint64_t target, uint64_t source, uint64_t size, bool overwrite,
                            int& current, int& maximum, std::string& unsupported, uint8_t inheritance, bool asked) {
    // xnu-10002.81.5 osfmk/vm/vm_map.c vm_map_remap_extract collects the
    // intersection for the legacy OUT arguments and preserves each entry's
    // own protections. An eager private copy has independent subsequent writes.
    std::unique_lock lock(mutex_);
    if (!covered(source, size, kProtNone)) return 1; // KERN_INVALID_ADDRESS
    if (!covered(source, size, kProtRead)) {
        unsupported = "extracting non-readable source pages";
        return 0;
    }
    std::vector<Region> pieces;
    if (!asked) current = maximum = 7;
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        auto piece = it->second;
        if (asked && !(piece.max_prot & kProtRead)) return 2; // KERN_PROTECTION_FAILURE: required_max_prot
        if (piece.purgeable_object) {
            unsupported = "copying a purgeable VM object";
            return 0;
        }
        const auto start = std::max(source, piece.start);
        piece.size = std::min(source + size, piece.start + piece.size) - start;
        // vm_map_remap_extract clips the new entry only. A chunk fault
        // needs the original source end, even for a copy of its last page.
        if (piece.sparse && !touch_sparse(it->second, start, start + piece.size)) return 6;
        if (piece.file_eof && !touch_file_view(piece, start, start + piece.size)) {
            // vm_map_copyin would copy-on-write the vnode object and fault later.
            unsupported = "copying vnode pages beyond EOF";
            return 0;
        }
        piece.start = target + (start - source);
        piece.file_eof.reset();
        piece.private_vnode = false;
        piece.is_shared = false;
        piece.inheritance = inheritance;
        piece.anonymous_section.reset();
        piece.anonymous_object.reset();
        piece.cache_template.reset();
        piece.sparse = piece.aliased = false; // the private memmove below materializes this snapshot
        piece.file_source.reset();
        piece.file_origin = piece.file_size = 0;
        piece.commit_chunk = 0;
        piece.readonly_file_section = false;
        piece.tag = "vm_remap:copy";
        piece.shared_cache_file_id = 0;
        // vm_map.c::vm_map_entry_copy clears vme_permanent; only the
        // VM_PROT_COPY remap variant restores it in vm_map_remap_extract.
        piece.permanent = piece.immutable_submap_entry = false;
        if (asked) {
            piece.prot = current;
            piece.max_prot = maximum;
        }
        current &= piece.prot;
        maximum &= piece.max_prot;
        pieces.push_back(std::move(piece));
    }
    // vm_map_remap_range_allocate: validate the entire destination before
    // replacing entries. Replacing existing executable pages needs JIT eviction.
    if (overwrite) {
        if (int kr = check_permanent_overwrite(target, size)) return kr;
    }
    auto it = regions_.upper_bound(target);
    if (it != regions_.begin()) --it;
    std::vector<std::pair<uint64_t, uint64_t>> views;
    for (; it != regions_.end() && it->first < target + size; ++it) {
        const auto& old = it->second;
        if (old.start + old.size <= target) continue;
        if (!overwrite) return 3; // KERN_NO_SPACE
#ifdef _WIN32
        const uint64_t low = std::max(target, old.start), high = std::min(target + size, old.start + old.size);
        const auto page = section_pages_.lower_bound(low);
        // A deferred private Mach-O segment is backed by one-page views or
        // placeholders. Detach just the replaced range, leaving both sides
        // with their original file offsets for subsequent first faults.
        if (old.anonymous_section || old.file_source || (page != section_pages_.end() && page->first < high))
            views.emplace_back(low, high - low);
#endif
        // xnu-10002.81.5 vm_map.c:19167 vm_map_remap_range_allocate
        // uses vm_map_delete for VM_FLAGS_OVERWRITE. The data segments
        // installed by exec.cpp map_image are private entries. Replacing a
        // non-executable one does not write the image or change its other
        // mappings. Retain the protections of the extracted source above.
        const bool image_data = old.tag.starts_with("exec:") && !(old.max_prot & kProtExec) &&
                                !old.file_eof && !old.is_shared && !old.aliased;
        if ((old.prot & kProtExec) || (!image_data && old.tag != "vm_map" &&
            old.tag != "mmap:anonymous" && old.tag != "vm_remap:copy")) {
            unsupported = "overwriting unsupported destination " + old.tag + " protection " +
                std::to_string(old.prot) + "/" + std::to_string(old.max_prot) +
                " length " + std::to_string(size);
            return 0;
        }
    }
    // Commit holes without discarding existing bytes. memmove handles overlap,
    // including a copy onto itself. MAX protection is recorded per new entry.
    const uint8_t* bytes = ptr(source);
#ifdef _WIN32
    // vm_map_remap deletes the old entries, and the objects live on in their other
    // mappings. Writing through a section view would change those as well, so the
    // views go first, after the bytes that the copy still takes from them.
    std::unique_ptr<uint8_t[]> snapshot;
    if (!views.empty() && source < target + size && target < source + size) {
        snapshot.reset(new (std::nothrow) uint8_t[size]);
        if (!snapshot) return 6;
        std::memcpy(snapshot.get(), bytes, size);
        bytes = snapshot.get();
    }
    keep_device_pages(target, size);
    for (const auto& [low, length] : views)
        if (!host_decommit(low, length)) {
            unsupported = "host could not detach the overwritten shared pages";
            return 0;
        }
    if (!host_ranges(base_, target, size, [&](uint64_t a, uint64_t n, bool view_area) {
        // A placeholder is a hole here; anything else in this area is committed.
        MEMORY_BASIC_INFORMATION info{};
        if ((view_area || (a >= kCacheBase && a < kCacheEnd)) &&
            VirtualQuery(ptr(a), &info, sizeof info) && info.State == MEM_RESERVE) return commit_private(ptr(a), n);
        return VirtualAlloc(ptr(a), n, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    })) {
        if (overwrite) regions_.refresh_committed(target, size);
        if (views.empty()) return 6; // KERN_RESOURCE_SHORTAGE
        unsupported = "host has no memory to replace the overwritten shared pages";
        return 0;
    }
#endif
    if (!host_protect(target, size, kProtRead | kProtWrite)) {
        if (overwrite) regions_.refresh_committed(target, size);
        unsupported = "host could not prepare destination pages";
        return 0;
    }
    std::memmove(ptr(target), bytes, size);
    carve(target, size);
    for (auto& piece : pieces) {
        if (!host_protect(piece.start, piece.size, piece.prot)) {
            unsupported = "host could not install remapped page protections";
            return 0;
        }
        regions_.emplace(piece.start, std::move(piece));
    }
    return 0;
}

bool GuestMemory::set_access_behavior(uint64_t start, uint64_t end, uint8_t behavior) {
    // xnu-10002.81.5 osfmk/vm/vm_map.c vm_map_behavior_set checks the whole
    // range, clips its boundary entries, then stores behavior on each entry.
    std::unique_lock lock(mutex_);
    if (start == end) return true;
    if (end < start || !covered(start, end - start, kProtNone)) return false;
    split_at(start);
    split_at(end);
    for (auto it = regions_.lower_bound(start); it != regions_.end() && it->first < end; ++it)
        it->second.behavior = behavior;
    return true;
}

int GuestMemory::mach_protect(uint64_t addr, uint64_t size, int prot, bool set_max, bool copy,
                              std::string& unsupported) {
    // xnu-10002.81.5 vm/vm_map.c::vm_map_protect. Hold the map exclusively
    // from checking all entries through committing the new protection.
    // Otherwise concurrent fixed replacement could evade the max_prot check.
    if ((addr | size) & (kPage - 1)) return 4;
    if (!size) return 0;
    if (addr >= kAddressLimit || size > kAddressLimit - addr) return 1;
    std::unique_lock lock(mutex_);
    bool shared = false;
    auto it = regions_.upper_bound(addr);
    if (it == regions_.begin()) return 1;
    --it;
    for (auto at = addr; at < addr + size; ++it) {
        if (it == regions_.end() || it->first > at) return 1; // KERN_INVALID_ADDRESS
        const auto& r = it->second;
        at = r.start + r.size;
        if (at <= addr) return 1;
        // xnu-10002.81.5 vm_fault.c vm_fault_page: writes to a private
        // mapping belong to its shadow. Materialize that shadow before
        // allowing writable fastmem access, as for VM_PROT_COPY.
        if (r.private_vnode && !set_max && (prot & kProtWrite)) shared = true;
        if (copy) {
            // VM_PROT_COPY remaps over the original range. The private
            // writable data case used by dyld already has private bytes.
            if (r.permanent || r.immutable_submap_entry) return check_permanent_overwrite(addr, size);
            if (r.purgeable_object) {
                unsupported = "VM_PROT_COPY on a purgeable object";
                return 0;
            }
            if (((r.prot | prot) & kProtExec) || !(r.max_prot & kProtWrite) || !(r.prot & kProtRead)) {
                unsupported = "VM_PROT_COPY on executable, unreadable or immutable mapping";
                return 0;
            }
            shared |= r.aliased || bool(r.file_eof);
        }
        if (prot & ~r.max_prot) return 2; // KERN_PROTECTION_FAILURE
    }
    if (shared) {
#ifdef _WIN32
        // vm_map.c vm_map_protect -> vm_map_remap(copy=TRUE). Snapshot
        // shared objects before dropping any view. Each new section is
        // private and fully populated before fastmem can fault it in.
        std::vector<Region> copies;
        for (auto src = std::prev(regions_.upper_bound(addr)); src != it; ++src) {
            const auto& r = src->second;
            if (!copy && !r.private_vnode) continue;
            if (!r.aliased && !r.file_eof) continue;
            const auto start = std::max(addr, r.start);
            const auto length = std::min(addr + size, r.start + r.size) - start;
            if (!page_views(start)) {
                unsupported = "VM_PROT_COPY outside host section-view ranges";
                return 0;
            }
            if (!covered(start, length, kProtRead, true)) {
                if (!r.file_eof) return 6;
                unsupported = "VM_PROT_COPY of unavailable vnode pages";
                return 0;
            }
            HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                                DWORD(length >> 32), DWORD(length), nullptr);
            if (!handle) { report_host_memory(length, GetLastError()); return 6; }
            std::shared_ptr<void> section(handle, CloseHandle);
            void* view = MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, SIZE_T(length));
            if (!view) return 6;
            std::memcpy(view, ptr(start), length);
            UnmapViewOfFile(view);
            Region replacement{start, length, r.prot, "vm_remap:copy", r.max_prot, r.alias, r.behavior};
            replacement.inheritance = r.inheritance;
            replacement.anonymous_section = std::move(section);
            replacement.object_origin = start;
            replacement.sparse = true;
            copies.push_back(std::move(replacement));
        }
        split_at(addr);
        split_at(addr + size);
        for (auto& replacement : copies) {
            keep_device_pages(replacement.start, replacement.size);
            if (!host_decommit(replacement.start, replacement.size)) {
                unsupported = "host could not detach VM_PROT_COPY views";
                return 0;
            }
            auto& entry = regions_.at(replacement.start);
            entry = std::move(replacement);
            regions_.recount(entry);
        }
#else
        unsupported = "VM_PROT_COPY of shared objects on this host";
        return 0;
#endif
    }
    return protect_locked(addr, size, prot, set_max) ? 0 : 1;
}

bool GuestMemory::protect(uint64_t addr, uint64_t size, int prot, bool set_max) {
    if ((addr | size) & (kPage - 1)) return false;
    std::unique_lock lock(mutex_);
    return protect_locked(addr, size, prot, set_max);
}

bool GuestMemory::protect_locked(uint64_t addr, uint64_t size, int prot, bool set_max) {
    if (!covered(addr, size, kProtNone)) return false;
    const auto end = addr + size;
    split_at(addr);
    split_at(end);
    auto first = regions_.lower_bound(addr), last = regions_.lower_bound(end);
    for (auto it = first; it != last; ++it)
        if (((set_max || it->second.immutable_submap_entry) && (prot & ~it->second.max_prot)) ||
            (!set_max && it->second.private_vnode && (prot & kProtWrite))) return false;
    if (!(prot & kProtExec) || (prot & kProtWrite)) forget_code(addr, size);
    for (auto it = first; it != last; ++it) {
        auto& r = it->second;
        // vm_map.c::vm_map_protect intersects current permission with a lowered maximum.
        const int current = set_max ? r.prot & prot : prot;
        if (current != r.prot && !protect_region(r, r.start, r.size, current)) {
            // One VM entry can span several host allocations. A later
            // VirtualProtect failure also leaves a prefix of this entry.
            for (auto undo = first; undo != std::next(it); ++undo)
                protect_region(undo->second, undo->first, undo->second.size, undo->second.prot);
            return false;
        }
    }
    for (auto it = first; it != last; ++it) {
        auto& r = it->second;
        r.prot = set_max ? r.prot & prot : prot;
        if (r.purgeable_object && (r.prot & kProtExec)) r.purgeable_object->ever_executable = true;
        if (set_max) r.max_prot = prot;
    }
    return true;
}

std::optional<uint64_t> GuestMemory::find_free(uint64_t size, uint64_t hint, uint64_t align) const {
    std::unique_lock lock(mutex_); // the search updates gaps_
    return find_free_locked(size, hint, align);
}

std::optional<uint64_t> GuestMemory::find_free_locked(uint64_t size, uint64_t hint, uint64_t align) const {
    size = page_ceil(size);
    if (!base_ || !size || size > kAddressLimit) return std::nullopt;
    const auto end_of = [](const auto& entry) { return entry->second.start + entry->second.size; };
    uint64_t gap = std::max<uint64_t>(hint, kPage); // where free memory starts, up to `it`
    auto it = regions_.upper_bound(gap);
    if (it != regions_.begin()) gap = std::max(gap, end_of(std::prev(it)));
    size_t walked = SIZE_MAX; // the chunk whose gaps are all seen from the first one
    uint32_t longest = 0;
    for (;;) {
        // vm_map_store.c vm_map_store_find_space_forward applies the mask
        // before rounding to a map page, including non-contiguous masks.
        const auto at = page_ceil((gap + align - 1) & ~(align - 1));
        if (at < gap) return std::nullopt;
        const auto limit = it == regions_.end() ? kAddressLimit : it->second.start;
        if (at <= limit && size <= limit - at) return at;
        if (it == regions_.end()) return std::nullopt;
        longest = std::max(longest, uint32_t((limit - gap) / kPage));
        gap = end_of(it++);
        while (gap / kGapChunk != walked) {
            if (walked != SIZE_MAX) gaps_[walked] = longest;
            walked = size_t(gap / kGapChunk);
            longest = 0;
            size_t next = walked;
            while (next < gaps_.size() && gaps_[next] < size / kPage) ++next;
            if (next >= gaps_.size()) return std::nullopt;
            if (next == walked) break;
            // The first gap that starts in the chunk. One that starts before it is too small.
            walked = next;
            it = regions_.upper_bound(next * kGapChunk);
            if (it != regions_.begin() && end_of(std::prev(it)) >= next * kGapChunk) gap = end_of(std::prev(it));
            else if (it == regions_.end()) return std::nullopt;
            else gap = end_of(it++);
        }
    }
}

void GuestMemory::note_gap(uint64_t address) {
    const auto next = regions_.upper_bound(address);
    const uint64_t start = next == regions_.begin() ? 0 : std::prev(next)->second.start + std::prev(next)->second.size;
    if (start > address || start >= kAddressLimit) return;
    // As in vm_map_store_entry_unlink, back up for a newly opened
    // hole. A removal may extend an earlier gap across the previous fit.
    if (start < first_fit_.address) first_fit_ = {};
    auto& longest = gaps_[size_t(start / kGapChunk)];
    longest = std::max(longest, uint32_t(((next == regions_.end() ? kAddressLimit : next->second.start) - start) / kPage));
}

bool GuestMemory::permits(uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    return covered(addr, size, need);
}

bool GuestMemory::checked_access(uint64_t addr, uint64_t size, int need) const {
    // XNU vm_map_lookup and vm_fault: the entry still determines
    // permissions, and a first access must materialize the backing.
    // Reuse only a page already checked and touched by this thread. A
    // dynamic file EOF or shared object accounting needs the normal path.
    if (!size || size > kPage - (addr & (kPage - 1)) || addr >= kAddressLimit)
        return covered(addr,size,need,true);
    struct Hit { uint64_t id, version, page; int prot; };
    static thread_local Hit recent[64]{};
    const uint64_t page = page_floor(addr);
    auto& hit = recent[((page >> 14) ^ (page >> 20)) & 63];
    if (hit.page == page && hit.id == mutex_.id && hit.version == mutex_.version)
        return (hit.prot & need) == need;
    auto next = regions_.upper_bound(addr);
    if (next == regions_.begin()) return false;
    const Region& r = std::prev(next)->second;
    if (r.start > page || r.start + r.size < page + kPage || r.file_eof ||
        r.anonymous_object || r.purgeable_object)
        return covered(addr,size,need,true);
    if ((r.prot & need) != need) return false;
    if (r.sparse && !touch_sparse(r,addr,addr+size)) return false;
    hit = {mutex_.id,mutex_.version,page,r.prot};
    return true;
}

bool GuestMemory::check(uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    return need == kProtNone ? covered(addr,size,need) : checked_access(addr,size,need);
}

std::optional<GuestMemory::LockedAccess> GuestMemory::lock_access(uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    if (!checked_access(addr, size, need)) return std::nullopt;
    return LockedAccess{std::move(lock), ptr(addr)};
}

bool GuestMemory::fetch_instructions(uint64_t addr, uint32_t* words, size_t count) const {
    if (!count) return true;
    if (count > kAddressLimit / sizeof(*words)) return false;
    const size_t bytes = count * sizeof(*words);
    std::shared_lock lock(mutex_);
    if (!checked_access(addr, bytes, kProtExec)) return false;
    std::memcpy(words, ptr(addr), bytes);
    return true;
}

// Old translation hints may now point into an unrelated mapping. Only
// fault in executable pages of the initial images and the shared cache,
// or a specifically tracked bundle mapping, under the same map lock.
bool GuestMemory::fetch_image_instructions(uint64_t addr, uint32_t* words, size_t count, std::string_view mapping) const {
    std::shared_lock lock(mutex_);
    const auto next = regions_.upper_bound(addr);
    if (next == regions_.begin()) return false;
    const auto& r = std::prev(next)->second;
    if (addr - r.start >= r.size || count > (r.size - (addr - r.start)) / sizeof(*words) ||
        (r.prot & (kProtExec | kProtWrite)) != kProtExec ||
        (mapping.empty() ? !(r.tag == "dyld-cache" || r.tag.starts_with("exec:")) : r.tag != mapping)) return false;
    const size_t bytes = count * sizeof(*words);
    if (!checked_access(addr, bytes, kProtExec)) return false;
    std::memcpy(words, ptr(addr), bytes);
    return true;
}

std::optional<uint64_t> GuestMemory::read_atomic(uint64_t addr, size_t width) const {
    std::shared_lock lock(mutex_);
    if ((width != 4 && width != 8) || (addr & (width - 1)) || !checked_access(addr, width, kProtRead)) return {};
    if (width == 4) return std::atomic_ref(*reinterpret_cast<uint32_t*>(ptr(addr))).load();
    return std::atomic_ref(*reinterpret_cast<uint64_t*>(ptr(addr))).load();
}

std::optional<Region> GuestMemory::region_at(uint64_t addr) const {
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(addr);
    if (it == regions_.begin()) return std::nullopt;
    --it;
    if (it->second.start + it->second.size <= addr) return std::nullopt;
    return it->second;
}

std::optional<GuestMemory::ObjectAt> GuestMemory::object_at(uint64_t addr) const {
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(addr);
    if (it == regions_.begin()) return std::nullopt;
    const auto& region = std::prev(it)->second;
    if (region.start + region.size <= addr) return std::nullopt;
    return ObjectAt{region.anonymous_object, region.object_origin};
}

std::optional<std::pair<const void*, uint64_t>> GuestMemory::object_identity(uint64_t addr) const {
    // xnu-10002.81.5 vm_map_page_range_info_internal, VM_PAGE_INFO_BASIC:
    // the page's VM object and the address's offset in it. Shared views of
    // one object (vnode pages, aliases, named entries, purgeable objects)
    // agree; private memory is its own object at its address in this map.
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(addr);
    if (it == regions_.begin()) return std::nullopt;
    --it;
    const auto& region = it->second;
    if (region.start + region.size <= addr) return std::nullopt;
    const uint64_t page = addr & ~(kPage - 1);
    if (region.purgeable_object && region.purgeable_object->section)
        return std::pair<const void*, uint64_t>{region.purgeable_object.get(), addr - region.object_origin};
    if (auto file = file_pages_.find(page); file != file_pages_.end())
        return std::pair<const void*, uint64_t>{file->second.get(), addr - page};
    if (region.anonymous_object && region.anonymous_object->section)
        return std::pair<const void*, uint64_t>{region.anonymous_object->section.get(), addr - region.object_origin};
    if (region.anonymous_section)
        return std::pair<const void*, uint64_t>{region.anonymous_section.get(), addr - region.object_origin};
#ifdef _WIN32
    if (auto part = section_pages_.find(page); part != section_pages_.end())
        return std::pair<const void*, uint64_t>{part->second.handle.get(), part->second.offset + (addr - page)};
#endif
    return std::pair<const void*, uint64_t>{this, addr};
}

std::optional<Region> GuestMemory::next_region(uint64_t addr) const {
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin() && std::prev(it)->second.start + std::prev(it)->second.size > addr) return std::prev(it)->second;
    if (it == regions_.end()) return std::nullopt;
    return it->second;
}

std::vector<Region> GuestMemory::regions(uint64_t start, uint64_t end) const {
    std::shared_lock lock(mutex_);
    std::vector<Region> out;
    auto it = regions_.upper_bound(start);
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && it->first < end; ++it)
        if (it->first + it->second.size > start) out.push_back(it->second);
    return out;
}

uint64_t GuestMemory::mapped_bytes() const {
    std::shared_lock lock(mutex_);
    uint64_t n = 0;
    for (auto& [_, r] : regions_) n += r.size;
    return n;
}

GuestMemory::TaskUsage GuestMemory::task_usage() const {
    static const bool check = std::getenv("IPA_CHECK_USAGE") != nullptr;
    std::shared_lock lock(mutex_);
    std::unique_lock faults(sparse_mutex_, std::defer_lock);
    if (check) faults.lock();
    TaskUsage usage{regions_.sums.internal + regions_.committed, regions_.sums.external, regions_.sums.regions,
                    regions_.sums.virtual_size};
    for (const auto start : regions_.marked) usage.internal += count_resident(start, regions_.at(start).size) * kPage;
    if (check) {
        const auto walked = walk_usage();
        if (usage.internal != walked.internal || usage.external != walked.external || usage.regions != walked.regions ||
            usage.virtual_size != walked.virtual_size) {
            std::fprintf(stderr, "[memory] the sums are wrong: internal %#llx for %#llx, external %#llx for %#llx, "
                         "%llu for %llu regions of %#llx for %#llx\n", usage.internal + 0ull, walked.internal + 0ull,
                         usage.external + 0ull, walked.external + 0ull, usage.regions + 0ull, walked.regions + 0ull,
                         usage.virtual_size + 0ull, walked.virtual_size + 0ull);
            std::abort();
        }
    }
    return usage;
}

GuestMemory::TaskUsage GuestMemory::walk_usage() const {
    TaskUsage usage;
    for (const auto& [start, r] : regions_) {
        const auto kind = usage_kind(r);
        if (kind == Region::Counted::skipped) continue;
        ++usage.regions;
        usage.virtual_size += r.size;
        if (kind == Region::Counted::external) usage.external += r.size;
        else if (kind == Region::Counted::internal) usage.internal += r.size;
        else if (kind == Region::Counted::chunked) usage.internal += committed_bytes(base_ + start, r.size);
        else usage.internal += count_resident(start, r.size) * kPage;
    }
    return usage;
}

void GuestMemory::account_purgeable_wire(uint64_t address, bool added) {
    auto after = regions_.upper_bound(address);
    if (after == regions_.begin()) return;
    const auto& region = std::prev(after)->second;
    if (address >= region.start + region.size) return;
    auto anonymous = region.anonymous_object;
    uint64_t offset = address - region.object_origin;
#ifdef _WIN32
    if (!anonymous) {
        if (auto page = section_pages_.find(address); page != section_pages_.end()) {
            anonymous = page->second.anonymous_object;
            offset = page->second.offset;
        }
    }
#endif
    if (anonymous) {
        std::lock_guard lock(anonymous->mutex);
        if (added) ++anonymous->wired_offsets[offset];
        else if (auto it = anonymous->wired_offsets.find(offset); it != anonymous->wired_offsets.end()) {
            if (!--it->second) anonymous->wired_offsets.erase(it);
        }
    }
    if (!region.purgeable_object || !region.purgeable_object->section) return;
    auto& object = *region.purgeable_object;
    std::lock_guard lock(object.mutex);
    offset = address - region.object_origin;
    if (added) ++object.wired_offsets[offset];
    else if (auto it = object.wired_offsets.find(offset); it != object.wired_offsets.end()) {
        if (!--it->second) object.wired_offsets.erase(it);
    }
}

#ifdef _WIN32
// Windows locks pages against the minimum working set, which starts at 50 host pages. xnu wires against the task and
// global wire limits instead, so make room for the rest of the request and try again.
static bool lock_host_pages(void* at, uint64_t size, uint64_t rest) {
    if (VirtualLock(at, size)) return true;
    if (GetLastError() != ERROR_WORKING_SET_QUOTA) return false;
    static std::mutex quota_mutex;
    std::lock_guard changing(quota_mutex);
    SIZE_T minimum = 0, maximum = 0;
    DWORD quota = 0;
    if (!GetProcessWorkingSetSizeEx(GetCurrentProcess(), &minimum, &maximum, &quota)) return false;
    const SIZE_T more = SIZE_T(rest) + (SIZE_T(1) << 20);
    minimum += more;
    // Windows removes every page above the maximum at once, even when it is not enforced later. For an App of 3 GB that
    // takes a quarter of a second, and all its threads then fault their pages in again. Leave room for all of it.
    MEMORYSTATUSEX memory{sizeof memory};
    if (GlobalMemoryStatusEx(&memory)) maximum = std::max(maximum, SIZE_T(memory.ullTotalPhys));
    if (maximum < minimum + more) maximum = minimum + more;
    return SetProcessWorkingSetSizeEx(GetCurrentProcess(), minimum, maximum,
                                      QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE) && VirtualLock(at, size);
}
#endif

int GuestMemory::wire_pages(uint64_t address, uint64_t size, bool wiring) {
    // xnu-10002.81.5 kern_mman.c::mlock/munlock, vm_map.c::vm_map_{wire,unwire}.
    const uint64_t start = page_floor(address), end = page_ceil(address + size);
    if (size && (size > UINT64_MAX - address || end <= start)) return 22;
    if (wiring && !size) return 0;
    if (start == end) return 0;
    // vm_map_wire_nested waits for an entry that another thread is wiring (in_transition).
    std::unique_lock one_at_a_time(wiring_mutex_, std::defer_lock);
    if (wiring) one_at_a_time.lock();
    std::unique_lock lock(mutex_);
    if (!covered(start, wiring ? end - start : kPage, kProtNone)) return 12;
    auto release = [&](uint64_t page) {
        auto it = wire_depth_.find(page);
        if (it == wire_depth_.end()) return;
        if (--it->second) return;
#ifdef _WIN32
        VirtualUnlock(ptr(page), kPage);
#else
        munlock(ptr(page), kPage);
#endif
        account_purgeable_wire(page, false);
        wire_depth_.erase(it);
    };
    if (!wiring) {
        // vm_map_unwire skips unwired entries. A user unwire also skips an
        // entry followed immediately by a hole inside the requested range.
        auto it = std::prev(regions_.upper_bound(start));
        for (; it != regions_.end() && it->first < end; ++it) {
            const uint64_t stop = it->first + it->second.size;
            auto next = std::next(it);
            if (stop < end && (next == regions_.end() || next->first != stop)) continue;
            for (auto w = wire_depth_.lower_bound(std::max(start, it->first));
                 w != wire_depth_.end() && w->first < std::min(end, stop);) release((w++)->first);
        }
        return 0;
    }
    // vm_map_wire_nested counts the wire first and marks the entries in_transition. Then it unlocks the map for
    // vm_fault_wire. To bring in and lock a large range can take half a second, and every thread that maps memory
    // would wait for it, with the kernel lock in its hand. A range that is removed meanwhile loses its wires.
    std::vector<uint64_t> added; // the pages without a wire before
    for (uint64_t page = start; page < end; page += kPage) {
        const auto [it, inserted] = wire_depth_.try_emplace(page, 0u);
        if (it->second == UINT16_MAX) {
            for (uint64_t undo = start; undo < page; undo += kPage) release(undo);
            return covered(page, kPage, kProtRead) ? 35 : 13;
        }
        ++it->second;
        if (!inserted) continue;
        account_purgeable_wire(page, true);
        added.push_back(page);
    }
    lock.unlock();
    constexpr size_t batch = 64; // pages, 1 MiB
    std::optional<uint64_t> failed;
    for (size_t i = 0; i < added.size() && !failed;) {
        size_t n = 1;
        while (n < batch && i + n < added.size() && added[i + n] == added[i] + n * kPage) ++n;
        const uint64_t from = added[i], to = from + n * kPage;
        i += n;
        mutex_.let_writers_in();
        std::shared_lock reading(mutex_);
        const auto fetch = [&](uint64_t page) {
            const auto after = regions_.upper_bound(page);
            if (after == regions_.begin()) return false;
            const auto& r = std::prev(after)->second;
#ifdef _WIN32
            return page < r.start + r.size && (!r.sparse || (r.prot && touch_sparse(r, page, page + kPage)));
#else
            return page < r.start + r.size;
#endif
        };
        const auto wired = [&](uint64_t page) { return wire_depth_.contains(page); }; // not removed since
        bool whole = true;
        for (uint64_t page = from; page < to && whole; page += kPage) whole = wired(page) && fetch(page);
#ifdef _WIN32
        whole = whole && lock_host_pages(ptr(from), to - from, end - from);
        for (uint64_t page = from; page < to && !whole; page += kPage) {
            if (!wired(page)) continue;
            if (!fetch(page) || !lock_host_pages(ptr(page), kPage, end - page)) { failed = page; break; }
        }
        // xnu-10002.81.5 osfmk/vm/vm_fault.c vm_fault_wire: a successfully wired page is resident immediately. In
        // particular a clean shared-cache mapping cannot wait for the next background working-set scan to reflect
        // its wire.
        for (uint64_t page = from; page < to && !failed; page += kPage)
            if (wired(page)) set_resident(page / kPage);
#else
        for (uint64_t page = from; page < to; page += kPage)
            if (wired(page) && (!fetch(page) || mlock(ptr(page), kPage))) { failed = page; break; }
#endif
    }
    if (!failed) return 0;
    lock.lock();
    const int error = covered(*failed, kPage, kProtRead) ? 35 : 13;
    for (uint64_t undo = start; undo < end; undo += kPage) release(undo);
    return error;
}

void GuestMemory::add_vm_events(uint64_t& zero_fills, uint64_t& purges) const {
    std::shared_lock lock(mutex_);
    zero_fills += zero_fills_ + sparse_zero_fills_.load(std::memory_order_relaxed);
    purges += purges_;
}

std::optional<std::vector<uint8_t>> GuestMemory::residency(uint64_t addr, uint64_t size, uint64_t* wired_bytes) const {
    // xnu-10002.81.5 kern_mman.c mincore: INCORE 1, REFERENCED 2, MODIFIED 4,
    // ANONYMOUS 0x80 for every page without a pager, holes included.
    std::vector<uint8_t> out(size / kPage, 0x80);
    std::shared_lock lock(mutex_);
    if (wired_bytes) *wired_bytes = 0;
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const size_t stride = kPage / info.dwPageSize;
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> host;
    bool snapshot = out.size() > 1024;
#endif
    for (size_t i = 0; i < out.size();) {
        const uint64_t at = addr + i * kPage;
        auto it = regions_.upper_bound(at);
        if (it == regions_.begin() || std::prev(it)->second.start + std::prev(it)->second.size <= at) {
            const auto next = it == regions_.end() ? addr + size : std::min(it->first, addr + size);
            i += (next - at) / kPage;
            continue;
        }
        const auto& r = std::prev(it)->second;
        size_t pages = size_t(std::min(addr + size, r.start + r.size) - at) / kPage;
        const bool file = r.file_eof || r.tag.starts_with("mmap:/") || r.tag.starts_with("dyld-cache");
#ifdef _WIN32
        const bool marked = r.sparse && !r.commit_chunk;
        if (!marked) {
            pages = std::min(pages, size_t(1024));
            host.resize(pages * stride);
            for (size_t p = 0; p < host.size(); ++p) host[p].VirtualAddress = ptr(at + p * info.dwPageSize);
            // kern_mman.c mincore queries long ranges in parts. For a
            // multi-batch result let writers through during the host walk.
            // Keep the file flags, holes and wires from one map version:
            // after a conflict restart once under the ordinary read lock.
            const auto version = mutex_.version;
            if (snapshot) lock.unlock();
            if (!QueryWorkingSetEx(GetCurrentProcess(), host.data(), DWORD(host.size() * sizeof host[0]))) return {};
            if (snapshot) {
                lock.lock();
                if (version != mutex_.version) {
                    snapshot = false;
                    std::fill_n(out.begin(), i, uint8_t{0x80});
                    if (wired_bytes) *wired_bytes = 0;
                    i = 0;
                    continue;
                }
            }
        }
#endif
        for (size_t j = 0; j < pages; ++j) {
            const uint64_t address = at + j * kPage;
            bool present = true;
#ifdef _WIN32
            present = marked ? is_resident(address) : std::any_of(&host[j * stride],
                &host[j * stride] + stride, [](const auto& v) { return v.VirtualAttributes.Valid; });
#endif
            out[i + j] = uint8_t((file ? 0 : 0x80) | (present ? file ? 3 : 7 : 0));
            if (wired_bytes && present && wire_depth_.contains(address)) *wired_bytes += kPage;
        }
        i += pages;
    }
    return out;
}

void GuestMemory::forget_resident(uint64_t start, uint64_t size) {
#ifdef _WIN32
    bool any = false;
    for (uint64_t page = start / kPage, end = (start + size + kPage - 1) / kPage; page < end;) {
        const uint64_t n = std::min(end - page, 64 - page % 64);
        const uint64_t mask = (n == 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1) << (page % 64);
        if (auto* group = resident_[page / 64 / kResidentWords].load(std::memory_order_acquire)) {
            auto& word = group[page / 64 % kResidentWords];
            if (word.load(std::memory_order_relaxed) & mask) {
                word.fetch_and(~mask, std::memory_order_relaxed);
                any = true;
            }
        }
        page += n;
    }
    if (any) note_new(start, size); // it may stay mapped (madvise) and be used again
#else
    (void)start; (void)size;
#endif
}

void GuestMemory::set_resident(uint64_t page) const {
    auto& slot = resident_[page / 64 / kResidentWords];
    auto* group = slot.load(std::memory_order_acquire);
    if (!group) {
        auto* fresh = new std::atomic<uint64_t>[kResidentWords]{};
        if (slot.compare_exchange_strong(group, fresh, std::memory_order_acq_rel)) group = fresh;
        else delete[] fresh;
    }
    group[page / 64 % kResidentWords].fetch_or(uint64_t{1} << (page % 64), std::memory_order_relaxed);
}

uint64_t GuestMemory::count_resident(uint64_t start, uint64_t size) const {
    uint64_t count = 0;
    for (uint64_t page = start / kPage, end = (start + size) / kPage; page < end;) {
        const uint64_t n = std::min(end - page, 64 - page % 64);
        const uint64_t mask = (n == 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1) << (page % 64);
        count += uint64_t(std::popcount(resident_word(page / 64) & mask));
        page += n;
    }
    return count;
}

bool GuestMemory::refresh_resident(uint64_t start, uint64_t size, bool background) const {
#ifdef _WIN32
    constexpr uint64_t host_page = 4096, parts = kPage / host_page, chunk = 64 * 8; // guest pages
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> host;
    // Snapshot up to 128 MiB of marks at once (1 KiB). Reacquiring a
    // reader lock for every empty batch can starve behind busy writers.
    constexpr uint64_t words = 128;
    uint64_t marks[words], first = 0, limit = 0, version = 0, reset_version = 0;
    uintptr_t base = 0;
    for (uint64_t page = start / kPage, end = (start + size) / kPage; page < end;) {
        const uint64_t last = std::min(end, (page / chunk + 1) * chunk);
        if (background) {
            // The lock prefers the thread that runs: without a pause, a thread that
            // maps memory waits until the whole cache has been looked at.
            if (closing_) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        host.clear();
        // Every task looks through its system libraries at the same time, and
        // Windows answers under the one lock of the process's working set. With
        // 20 tasks they fought for it: 0.5 s of CPU time each instead of 0.04 s,
        // for 1.4 s of every 10, and page faults waited too. One at a time.
        static std::mutex quiet;
        std::unique_lock turn(quiet, std::defer_lock);
        if (background) turn.lock();
        if (page >= limit) {
            first = page / 64;
            limit = std::min(end, (page / (words * 64) + 1) * words * 64);
            std::shared_lock lock(mutex_);
            if (!base_) return false;
            base = reinterpret_cast<uintptr_t>(base_);
            version = mutex_.version;
            std::lock_guard reset(reset_mutex_);
            reset_version = reset_version_;
            for (uint64_t w = first; w < (limit + 63) / 64; ++w) marks[w - first] = resident_word(w);
        }
        for (; page < last; ++page) {
            const uint64_t word = marks[page / 64 - first];
            if (word == ~uint64_t{0}) { page |= 63; continue; }
            if (word >> (page % 64) & 1) continue;
            for (uint64_t i = 0; i < parts; ++i)
                host.push_back({reinterpret_cast<void*>(base + page * kPage + i * host_page), {}});
        }
        page = last;
        if (host.empty()) continue;
        // QueryWorkingSetEx takes VA values, never reads through them. While
        // Windows walks its working set, keep no map iterator or guest view.
        // xnu-10002.81.5 vm_map.c vm_map_delete: the old mapping's resident
        // pages must not be credited to a replacement at the same address.
        const auto query = [&] {
            return QueryWorkingSetEx(GetCurrentProcess(), host.data(), DWORD(host.size() * sizeof host[0]));
        };
        if (!query()) return false;
        std::erase_if(host, [](const auto& entry) { return !entry.VirtualAttributes.Valid; });
        if (host.empty()) continue;
        std::shared_lock lock(mutex_);
        if (!base_) return false;
        std::lock_guard reset(reset_mutex_);
        // Negative results never clear a mark. Revalidate only positives on
        // a conflict, once under lock so even a busy map makes progress.
        if ((version != mutex_.version || reset_version != reset_version_) && !query()) return false;
        for (const auto& entry : host)
            if (entry.VirtualAttributes.Valid) {
                const uint64_t at = uint64_t(static_cast<uint8_t*>(entry.VirtualAddress) - base_) / kPage;
                set_resident(at);
            }
    }
    return true;
#else
    (void)start; (void)size;
    return false;
#endif
}

void GuestMemory::note_new(uint64_t start, uint64_t size) const {
    std::lock_guard lock(new_ranges_mutex_);
    if (!new_ranges_.empty() && new_ranges_.back().second == start) new_ranges_.back().second += size;
    else if (new_ranges_.size() < kNewRanges) new_ranges_.emplace_back(start, start + size);
}

bool GuestMemory::refresh_resident(bool shared_region, bool caller) const {
    std::vector<std::pair<uint64_t, uint64_t>> own, shared, fresh;
    // Of another task, what it touched is looked for once a second: a caller of
    // host_statistics that XNU limits gets numbers as old as that (host.c
    // HOST_STATISTICS_TIME_WINDOW), and Apps call it several times in a row on
    // the main thread. A WebKit process has 200 MB that it reserved and never
    // used, 48000 host pages to look at each time.
    // For the task itself XNU reads a ledger (task_info, getrusage), and Apps ask
    // for every frame or every download. A small task is looked at each time. The
    // search takes several milliseconds in a large App, where it may use one part
    // in fifty of the time: between two searches only memory that is new is looked
    // at, and pages first touched in the rest are counted a little later.
    constexpr uint64_t small_task = 128ull << 20;
    uint64_t own_size = 0;
    bool look = true;
    const auto began = std::chrono::steady_clock::now();
    if (caller) {
        std::lock_guard refreshing(refresh_mutex_);
        look = own_refresh_ == std::chrono::steady_clock::time_point{} || began - own_refresh_ >= 50 * own_refresh_cost_;
    } else {
        std::lock_guard refreshing(refresh_mutex_);
        const auto now = began;
        look = peer_refresh_ == std::chrono::steady_clock::time_point{} || now - peer_refresh_ >= std::chrono::seconds(1);
        if (look) peer_refresh_ = now;
    }
    {
        std::shared_lock lock(mutex_);
        if (caller) {
            std::lock_guard ranges(new_ranges_mutex_);
            if (new_ranges_.size() == kNewRanges) look = true; // some were not noted
            fresh = new_ranges_;
        }
        for (const auto& [start, region] : regions_) {
            if (region.sparse && !region.commit_chunk) continue; // touch_sparse already accounted for every committed page
            // The writable part of the system libraries is 84000 host pages in each
            // task. Looked at in the call it was most of the 60 to 370 ms that
            // host_statistics took with 20 tasks: it waits with the rest of the
            // shared region. task_info does not count it (resident_size).
            const bool later = region.shared_cache_file_id || region.tag.starts_with("dyld-cache");
            if (later ? !shared_region : !look && !caller) continue;
            auto& list = later ? shared : own;
            if (!later) own_size += region.size;
            if (!list.empty() && list.back().first + list.back().second == start) list.back().second += region.size;
            else list.emplace_back(start, region.size);
        }
        if (caller && own_size <= small_task) look = true;
        if (caller && look) { // with mutex_ held nothing is mapped meanwhile
            std::lock_guard ranges(new_ranges_mutex_);
            new_ranges_.clear();
        }
    }
    if (caller && !look) {
        // The parts of `own` (in order, apart) that are new.
        std::vector<std::pair<uint64_t, uint64_t>> parts;
        std::sort(fresh.begin(), fresh.end());
        uint64_t done = 0;
        for (auto [from, to] : fresh) {
            from = std::max(from, done);
            if (from >= to) continue;
            done = to;
            auto it = std::upper_bound(own.begin(), own.end(), from, [](uint64_t at, const auto& part) { return at < part.first; });
            if (it != own.begin()) --it;
            for (; it != own.end() && it->first < to; ++it) {
                const uint64_t a = std::max(from, it->first), b = std::min(to, it->first + it->second);
                if (a < b) parts.emplace_back(a, b - a);
            }
        }
        own = std::move(parts);
    }
    for (const auto& [start, size] : own)
        if (!refresh_resident(start, size)) return false;
    if (caller && look) {
        std::lock_guard refreshing(refresh_mutex_);
        own_refresh_ = std::chrono::steady_clock::now();
        own_refresh_cost_ = std::min<std::chrono::steady_clock::duration>(own_refresh_ - began, std::chrono::milliseconds(20));
    }
    if (!shared_region) return true;
    // Most of the 4 GiB of system code is never used, and what is used hardly
    // changes: another thread looks for it, at most every 10 seconds. The
    // first count too: done in the caller it took 0.6 s of an App's launch
    // with the IPC domain locked (host_statistics64, sysctl hw.usermem). Until
    // it finishes, the shared region counts the pages marked so far, as a
    // later count does until its own refresh.
    auto count = [this, shared = std::move(shared)] {
        // Many regions are a few pages: they share a pause.
        uint64_t since = 0;
        for (const auto& [start, size] : shared) {
            if (closing_) return;
            const bool pause = (since += size) >= 512 * kPage;
            if (pause) since = 0;
            if (!refresh_resident(start, size, pause)) return;
        }
    };
    std::lock_guard refreshing(refresh_mutex_);
    // To replace the task of a refresh that still runs would wait for it.
    if (cache_refresh_task_.valid() && cache_refresh_task_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return true;
    const auto now = std::chrono::steady_clock::now();
    if (cache_refresh_ == std::chrono::steady_clock::time_point{} || now - cache_refresh_ > std::chrono::seconds(10)) {
        cache_refresh_ = now;
        cache_refresh_task_ = std::async(std::launch::async, [count = std::move(count)] {
            const BelowNormalPriority quiet; // every task has one of these
            count();
        });
    }
    return true;
}

BelowNormalPriority::BelowNormalPriority() {
#ifdef _WIN32
    before_ = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

BelowNormalPriority::~BelowNormalPriority() {
#ifdef _WIN32
    if (before_ != THREAD_PRIORITY_ERROR_RETURN) SetThreadPriority(GetCurrentThread(), before_);
#endif
}

bool GuestMemory::resident_size(uint64_t& virtual_size, uint64_t& resident) const {
#ifdef _WIN32
    // task.c::task_info has no host_statistics sampling window. Pages touched
    // since the last call are found now.
    if (!refresh_resident(false)) return false;
    std::shared_lock lock(mutex_);
    virtual_size = resident = 0;
    for (const auto& [start, region] : regions_) {
        // vm_map_adjusted_size excludes the nested shared region.
        if (region.tag.starts_with("dyld-cache") || region.tag.starts_with("commpage")) continue;
        virtual_size += region.size;
        resident += count_resident(start, region.size) * kPage;
    }
    return true;
#else
    (void)virtual_size; (void)resident;
    return false;
#endif
}

bool GuestMemory::count_vm_pages(VmPageCounts& counts, bool wired_only, bool caller) const {
#ifdef _WIN32
    if (!wired_only && !refresh_resident(true, caller)) return false;
    // The host is asked about the COW pages after the lock: other threads wait to map memory meanwhile.
    std::shared_lock lock(mutex_);
    // The guest page is 16 KiB, while Windows splits a COW view into
    // 4 KiB host pages. Charge one private guest page when any resident
    // part has become private. A clean shared page counts once across
    // tasks, including when it is wired through just one mapping.
    struct CowPage { const void* section; uint64_t offset, at; bool wired; };
    std::vector<CowPage> cow;
    const auto version = mutex_.version;
    constexpr size_t parts = kPage / 4096, batch = 512;
    const auto account = [&] {
        const auto base = reinterpret_cast<uintptr_t>(base_);
        lock.unlock();
        std::vector<PSAPI_WORKING_SET_EX_INFORMATION> hosts;
        for (size_t i = 0; i < cow.size(); ++i) {
            const auto& page = cow[i];
            if (i % batch == 0) {
                hosts.clear();
                for (size_t k = i; k < std::min(i + batch, cow.size()); ++k)
                    for (size_t j = 0; j < parts; ++j)
                        hosts.push_back({reinterpret_cast<void*>(base + cow[k].at + j * 4096), {}});
                if (!QueryWorkingSetEx(GetCurrentProcess(), hosts.data(), DWORD(hosts.size() * sizeof(hosts[0])))) return false;
                // A different mapping at the same VA says nothing about
                // whether the old template page was copied. Discard its sample.
                std::shared_lock check(mutex_);
                if (version != mutex_.version) {
                    for (size_t k = i; k < std::min(i + batch, cow.size()); ++k) {
                        auto& old = cow[k];
                        auto after = regions_.upper_bound(old.at);
                        if (after == regions_.begin()) { old.section = nullptr; continue; }
                        const auto& now = std::prev(after)->second;
                        if (old.at >= now.start + now.size || now.cache_template.get() != old.section ||
                            old.at - now.object_origin != old.offset || wire_depth_.contains(old.at) != old.wired ||
                            (!wired_only && !is_resident(old.at))) old.section = nullptr;
                    }
                }
            }
            if (!page.section) continue;
            bool copied = false;
            for (size_t j = 0; j < parts; ++j) {
                const auto& attributes = hosts[i % batch * parts + j].VirtualAttributes;
                copied |= attributes.Valid && !attributes.Shared;
            }
            if (!copied) {
                auto [seen, added] = counts.object_pages.emplace(std::make_pair(page.section, page.offset),
                    VmPageCounts::ObjectPage{page.wired, false});
                if (!added) {
                    if (page.wired && !seen->second.wired) {
                        seen->second.wired = true;
                        --counts.active; --counts.external; ++counts.wired;
                    }
                    continue;
                }
                if (!page.wired) ++counts.external;
            }
            if (page.wired) ++counts.wired;
            else ++counts.active;
        }
        return true;
    };
    const auto queue_cow = [&](const Region& region, uint64_t at, bool wired) {
        if (cow.empty() || cow.back().section != region.cache_template.get()) counts.templates.insert(region.cache_template);
        cow.push_back({region.cache_template.get(), at - region.object_origin, at, wired});
    };
    const auto object_key = [&](const Region& region, uint64_t at, const FilePage* file) {
        std::pair<const void*, uint64_t> object{};
        if (region.purgeable_object && region.purgeable_object->section)
            object = {region.purgeable_object.get(), at - region.object_origin};
        else if (file) object.first = file;
        else if (region.aliased && region.anonymous_section)
            object = {region.anonymous_section.get(), at - region.object_origin};
        else if (region.aliased) {
            if (const auto part = section_pages_.find(at); part != section_pages_.end())
                object = {part->second.handle.get(), part->second.offset};
        }
        return object;
    };
    if (wired_only) {
        // XNU 10002.81.5 kern_mib.c HW_USERMEM reads vm_page_wire_count.
        // vm_map_wire / vm_map_unwire: depth belongs to a mapping, but
        // the charge belongs to a physical page. A successful VirtualLock
        // already established residency. No need to walk unrelated pages.
        for (const auto& [at, depth] : wire_depth_) {
            auto after = regions_.upper_bound(at);
            if (after == regions_.begin()) return false;
            const auto& region = std::prev(after)->second;
            if (!depth || at >= region.start + region.size) return false;
            if (region.cache_template) {
                queue_cow(region, at, true);
            } else if (region.shared_cache_file_id) {
                auto& bits = counts.cache_pages[region.shared_cache_file_id].wired;
                if (bits.empty()) bits.resize((kCacheEnd - kCacheBase) / kPage / 64);
                const auto index = (at - kCacheBase) / kPage;
                const auto mask = uint64_t{1} << (index % 64);
                if (!(bits[index / 64] & mask)) ++counts.wired;
                bits[index / 64] |= mask;
            } else {
                const auto file = file_pages_.find(at);
                const auto key = object_key(region, at, file == file_pages_.end() ? nullptr : file->second.get());
                if (!key.first || counts.object_pages.try_emplace(key, VmPageCounts::ObjectPage{true, false}).second)
                    ++counts.wired;
            }
        }
        return account();
    }
    counts.zero_fills += zero_fills_ + sparse_zero_fills_.load(std::memory_order_relaxed);
    counts.purges += purges_;
    for (const auto& [start, region] : regions_) {
        const uint64_t end = start + region.size;
        const auto wired = wire_depth_.lower_bound(start), wired_end = wire_depth_.lower_bound(end);
        if (region.cache_template) {
            for (uint64_t at = start; at < end; at += kPage) {
                if (!is_resident(at)) continue;
                queue_cow(region, at, wired != wired_end && wire_depth_.contains(at));
            }
            continue;
        }
        if (region.shared_cache_file_id) {
            auto& pages = counts.cache_pages[region.shared_cache_file_id];
            pages.present.resize((kCacheEnd - kCacheBase) / kPage / 64);
            pages.wired.resize(pages.present.size());
            for (uint64_t at = start; at < end; at += kPage) {
                const uint64_t index = (at - kCacheBase) / kPage;
                // Whole words where the file covers them.
                if (index % 64 == 0 && end - at >= 64 * kPage && at / kPage % 64 == 0) {
                    pages.present[index / 64] |= resident_word(at / kPage / 64);
                    at += 63 * kPage;
                } else if (is_resident(at)) {
                    pages.present[index / 64] |= uint64_t{1} << (index % 64);
                }
            }
            for (auto w = wired; w != wired_end; ++w) {
                const uint64_t index = (w->first - kCacheBase) / kPage;
                pages.wired[index / 64] |= uint64_t{1} << (index % 64);
            }
            continue;
        }
        const bool volatile_object = region.purgeable_object && region.purgeable_object->state == 1;
        const auto file = file_pages_.lower_bound(start);
        if (!region.purgeable_object && !region.aliased && wired == wired_end && (file == file_pages_.end() || file->first >= end)) {
            const uint64_t pages = count_resident(start, region.size);
            counts.active += pages;
            if (volatile_object) counts.purgeable += pages;
            continue;
        }
        for (uint64_t at = start; at < end; at += kPage) {
            if (!is_resident(at)) continue;
            const bool is_wired = wire_depth_.contains(at);
            const auto page = file_pages_.find(at);
            const bool external = page != file_pages_.end();
            const auto object = object_key(region, at, external ? page->second.get() : nullptr);
            if (object.first) {
                // A shared page wired through any alias leaves the active queue.
                auto [seen, added] = counts.object_pages.emplace(object,
                    VmPageCounts::ObjectPage{is_wired, volatile_object && !is_wired});
                if (!added) {
                    if (is_wired && !seen->second.wired) {
                        seen->second.wired = true;
                        --counts.active;
                        if (external) --counts.external;
                        ++counts.wired;
                        if (seen->second.purgeable) { --counts.purgeable; seen->second.purgeable = false; }
                    }
                    continue;
                }
                if (external && !is_wired) ++counts.external;
            }
            if (is_wired) ++counts.wired;
            else ++counts.active;
            if (volatile_object && !is_wired) ++counts.purgeable;
        }
    }
    // Resident pages belong to the object even if a named entry is its only
    // reference, or this task maps only a slice. Canonical object keys avoid
    // charging physical pages again when another task counts an alias.
    std::set<std::shared_ptr<PurgeableObject>> objects;
    for (const auto start : regions_.purgeable)
        if (const auto& object = regions_.at(start).purgeable_object; object->section) objects.insert(object);
    for (const auto& weak : owned_purgeable_objects_)
        if (auto object = weak.lock(); object && object->section) objects.insert(std::move(object));
    for (const auto& object : objects) add_purgeable_object_pages(counts, object);
    std::set<std::shared_ptr<SharedAnonymousObject>> anonymous_objects;
    for (const auto& [_, start] : regions_.shared) {
        const auto& region = regions_.at(start);
        observe_anonymous_pages(start, region.size);
        anonymous_objects.insert(region.anonymous_object);
    }
    for (const auto& [_, at] : shared_pages_) {
        observe_anonymous_pages(at, kPage);
        anonymous_objects.insert(section_pages_.at(at).anonymous_object);
    }
    for (const auto& object : anonymous_objects) add_anonymous_object_pages(counts, object);
    return account();
#else
    (void)wired_only;
    (void)counts;
    return false;
#endif
}

void GuestMemory::add_cache_pages(VmPageCounts& counts) {
    std::vector<std::shared_ptr<PurgeableObject>> objects;
    std::vector<std::shared_ptr<SharedAnonymousObject>> anonymous_objects;
    {
        std::lock_guard registry(purgeable_registry_mutex);
        for (auto it = live_purgeable_objects.begin(); it != live_purgeable_objects.end();) {
            if (auto object = it->lock()) { objects.push_back(std::move(object)); ++it; }
            else it = live_purgeable_objects.erase(it);
        }
        for (auto it = live_anonymous_objects.begin(); it != live_anonymous_objects.end();) {
            if (auto object = it->second.lock()) { anonymous_objects.push_back(std::move(object)); ++it; }
            else it = live_anonymous_objects.erase(it);
        }
    }
    // A live memory-entry port can retain physical pages after its allocating
    // task has exited and before any other task maps the object.
    for (const auto& object : objects) add_purgeable_object_pages(counts, object);
    for (const auto& object : anonymous_objects) add_anonymous_object_pages(counts, object);
    for (const auto& [_, pages] : counts.cache_pages)
        for (size_t i = 0; i < pages.present.size(); ++i) {
            const uint64_t wired = pages.present[i] & pages.wired[i];
            counts.wired += uint64_t(std::popcount(wired));
            const auto active = uint64_t(std::popcount(pages.present[i] & ~wired));
            counts.active += active;
            counts.external += active;
        }
}

bool GuestMemory::count_purgeable_pages(VmPageCounts& counts) const {
#ifdef _WIN32
    struct Part { uint64_t start, size; };
    std::vector<Part> parts;
    {
        std::shared_lock lock(mutex_);
        for (const auto start : regions_.purgeable)
            if (const auto& region = regions_.at(start); !region.sparse) parts.push_back({start, region.size});
    }
    for (const auto& part : parts)
        if (!refresh_resident(part.start, part.size)) return false;
    std::shared_lock lock(mutex_);
    for (const auto start : regions_.purgeable) {
        const auto& region = regions_.at(start);
        const auto& object = region.purgeable_object;
        const bool volatile_object = object->state == 1 || object->state == 2; // VOLATILE or EMPTY
        const uint64_t pages = count_resident(start, region.size) * kPage;
        // vm_map.c::vm_map_query_volatile visits writable offset-zero
        // entries. Its resident result covers the entire object, including
        // pages outside this entry; virtual/pmap describe just this entry.
        if (volatile_object && (region.prot & kProtWrite) && start - region.object_origin == 0) {
            counts.volatile_virtual += region.size;
            counts.volatile_pmap += pages;
            if (object->section) {
                std::lock_guard object_lock(object->mutex);
                counts.volatile_resident += object->committed_pages * kPage;
            } else {
                for (const auto other_start : regions_.purgeable)
                    if (const auto& other = regions_.at(other_start); other.purgeable_object == object)
                        counts.volatile_resident += count_resident(other_start, other.size) * kPage;
            }
        }
        if (object->section) continue; // the owner ledger is accounted below
        uint64_t wired = 0;
        for (auto w = wire_depth_.lower_bound(start); w != wire_depth_.end() && w->first < start + region.size; ++w)
            if (is_resident(w->first)) wired += kPage;
        // vm_object.c::vm_object_ownership_change: wired pages stay in the
        // nonvolatile ledger in every state.
        counts.ledger_volatile += volatile_object ? pages - wired : 0;
        counts.ledger_nonvolatile += volatile_object ? wired : pages;
    }
    // task.c reads the owner's purgeable ledger. Mapping the same object in
    // another task neither transfers that ownership nor charges it twice.
    for (const auto& weak : owned_purgeable_objects_) {
        const auto object = weak.lock();
        if (!object || !object->section) continue;
        std::lock_guard object_lock(object->mutex);
        const uint64_t pages = object->committed_pages * kPage;
        const uint64_t wired = uint64_t(object->wired_offsets.size()) * kPage;
        const bool is_volatile = object->state == 1 || object->state == 2;
        const uint64_t volatile_bytes = is_volatile ? pages - wired : 0, nonvolatile_bytes = is_volatile ? wired : pages;
        if (const int tag = object->ledger_tag; tag > 0 && tag < 6) {
            // "network" (2) has no footprint ledger: these fields then hold
            // network_volatile and network_nonvolatile, whatever the flag says.
            const bool hidden = object->no_footprint && tag != 2;
            counts.tagged_nofootprint[tag] += volatile_bytes + (hidden ? nonvolatile_bytes : 0);
            counts.tagged_footprint[tag] += hidden ? 0 : nonvolatile_bytes;
        } else {
            counts.ledger_volatile += volatile_bytes;
            counts.ledger_nonvolatile += nonvolatile_bytes;
        }
    }
    return true;
#else
    (void)counts;
    return false;
#endif
}

// vm_object.c vm_object_ownership_change: the object leaves its current
// owner's ledgers (a live task, or none once its owner exited) and joins
// this task's.
bool GuestMemory::take_purgeable_ownership(const std::shared_ptr<PurgeableObject>& object) {
    if (!object) return false;
    std::lock_guard lifetime(memory_lifetime_mutex);
    for (auto* memory : live_memories) {
        if (memory == this) continue;
        std::unique_lock lock(memory->mutex_);
        auto& owned = memory->owned_purgeable_objects_;
        owned.erase(std::remove_if(owned.begin(), owned.end(),
                                   [&](const auto& weak) { return weak.lock() == object; }), owned.end());
    }
    std::unique_lock lock(mutex_);
    for (const auto& weak : owned_purgeable_objects_)
        if (weak.lock() == object) return true;
    try { remember_purgeable(owned_purgeable_objects_, object); }
    catch (const std::bad_alloc&) { return false; }
    return true;
}

bool GuestMemory::read(uint64_t addr, void* out, size_t n) const {
    std::shared_lock lock(mutex_);
    if (!checked_access(addr, n, kProtRead)) return false;
    std::memcpy(out, base_ + addr, n);
    return true;
}

std::optional<bool> GuestMemory::refresh(uint64_t addr, uint8_t* snapshot, size_t n) const {
    std::shared_lock lock(mutex_);
    if (!covered(addr, n, kProtRead, true)) return std::nullopt;
    // Keep the identical prefix, then stream the rest as in read(). This
    // avoids a second full scan for changes near the bottom of a bitmap.
    constexpr size_t chunk = 64 * 1024;
    for (size_t at = 0; at < n; at += chunk) {
        if (std::memcmp(snapshot + at, base_ + addr + at, std::min(chunk, n - at)) == 0) continue;
        std::memcpy(snapshot + at, base_ + addr + at, n - at);
        return true;
    }
    return false;
}

bool GuestMemory::write(uint64_t addr, const void* in, size_t n) {
    std::shared_lock lock(mutex_);
    if (!checked_access(addr, n, kProtWrite)) return false;
    std::memcpy(base_ + addr, in, n);
    return true;
}

bool GuestMemory::write_force(uint64_t addr, const void* in, size_t n) {
    if (!n) return true;
    std::unique_lock lock(mutex_);
    if (!covered(addr, n, kProtNone, true)) return false;
    forget_code(addr, n);
    for (auto it = std::prev(regions_.upper_bound(addr)); it != regions_.end() && it->first < addr + n; ++it)
        if (it->second.private_vnode) return false;
    // Temporarily open every touched page for writing on the host side.
    const uint64_t s = page_floor(addr), e = page_ceil(addr + n);
    // host_ranges can open a prefix before a read-only section refuses
    // write access. Restore the guest protections on either outcome.
    bool ok = host_protect(s, e - s, kProtRead | kProtWrite);
    if (ok) std::memcpy(base_ + addr, in, n);
    for (uint64_t a = s; a < e;) {
        auto it = std::prev(regions_.upper_bound(a));
        const uint64_t re = std::min(it->second.start + it->second.size, e);
        if (!host_protect(a, re - a, it->second.prot)) ok = false;
        a = re;
    }
    return ok;
}

std::optional<std::string> GuestMemory::cstring(uint64_t addr, size_t max) const {
    std::shared_lock lock(mutex_);
    std::string out;
    while (out.size() < max) {
        // Validate one page at a time so long strings stay cheap.
        const uint64_t page_end = page_floor(addr) + kPage;
        if (!checked_access(addr, 1, kProtRead)) return std::nullopt;
        const size_t span = std::min(max - out.size(), static_cast<size_t>(page_end - addr));
        const void* nul = std::memchr(base_ + addr, 0, span);
        if (nul) {
            out.append(reinterpret_cast<const char*>(base_ + addr), static_cast<const uint8_t*>(nul) - (base_ + addr));
            return out;
        }
        out.append(reinterpret_cast<const char*>(base_ + addr), span);
        addr = page_end;
    }
    return std::nullopt;
}

}  // namespace ipa
