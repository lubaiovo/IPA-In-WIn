// Guest address space backed by one host reservation.
//
// Guest address A lives at host address base()+A, so the JIT (dynarmic
// fastmem) and native system code read and write guest memory without
// copying. Host page protection mirrors guest read/write permission; guest
// execute permission is tracked here and checked when the JIT fetches code.
#pragma once

#include "hold_trace.h"
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <string_view>
#include <vector>

namespace ipa {

class FilePage;

enum Prot : int { kProtNone = 0, kProtRead = 1, kProtWrite = 2, kProtExec = 4 };

struct SharedAnonymousObject {
    std::shared_ptr<void> section;
    mutable std::mutex mutex;
    // Optional offset-zero native view. IOSurface keeps this view to update
    // shared state even when no task currently maps the object.
    std::shared_ptr<void> host_view;
    uint64_t host_view_size = 0;
    // Pending Metal write to an IOSurface pixel object, shared by all task mappings.
    std::shared_ptr<struct SurfaceReadback> surface_readback;
    // Sparse words indexed by physical object page / 64. Only pages actually
    // accessed or observed in a mapped view enter this bitmap.
    std::map<uint64_t, uint64_t> observed;
    std::map<uint64_t, unsigned> wired_offsets;
};

// Metal retirement and a CPU IOSurfaceLock can race. Either may publish
// the pixels, even from inside the producer's scheduled handler.
struct SurfaceReadback {
    std::once_flag once;
    std::function<void()> await, copy;
    void finish(SharedAnonymousObject& pixels) {
        // Each importer has its own cancellation and event. Never make
        // another task wait inside call_once for the GPU.
        if (await) await();
        std::call_once(once, [&] { copy(); });
        std::lock_guard lock(pixels.mutex);
        if (pixels.surface_readback.get() == this) pixels.surface_readback.reset();
    }
};

struct PurgeableObject {
    uint64_t base = 0; // address at object offset zero, even after clipping
    std::atomic<int> state{0}; // VM_PURGABLE_NONVOLATILE, shared across maps
    bool exported = false; // set under all map locks before a named entry can escape
    std::atomic<bool> ever_executable{false};
    // vm_object vo_ledger_tag (mach/vm_statistics.h VM_LEDGER_TAG_*), changed by
    // mach_memory_entry_ownership. NONE keeps the purgeable ledgers.
    std::atomic<int> ledger_tag{0};
    std::atomic<bool> no_footprint{false}; // vm_object vo_no_footprint, set by the same call
    // Named entries retain this object even when its original map is gone.
    // A purge replaces the section under every live GuestMemory's map lock.
    std::shared_ptr<void> section;
    uint64_t size = 0;
    mutable std::mutex mutex; // first faults and physical-page accounting
    std::vector<uint64_t> committed;
    uint64_t committed_pages = 0;
    std::map<uint64_t, unsigned> wired_offsets; // references from wired aliases
};

// A VM_SHARE named entry retains objects and their offsets, never source VAs.
// The entry list is independent of both the exporting map and the Mach port.
struct MemoryEntryBacking {
    struct Piece {
        uint64_t start = 0, size = 0; // relative to the entry list
        std::shared_ptr<void> section;
        uint64_t offset = 0;
        std::shared_ptr<PurgeableObject> purgeable;
        std::shared_ptr<SharedAnonymousObject> anonymous_object;
        bool readonly_file = false;
        // Vnode pager: retain the actual pages and size, not the exporting map.
        std::string file_tag; // bsd/kern/proc_info.c proc_pidregionpath
        std::vector<std::shared_ptr<FilePage>> file_pages;
        std::shared_ptr<const std::atomic<uint64_t>> eof;
    };
    uint64_t size = 0;
    bool single_object = false; // vm_user.c: is_object, rather than VM_SHARE/is_copy
    std::vector<Piece> pieces;
};

// One pristine shared-region object. prepare, if present, makes a complete
// page available before any task maps it. It never calls back into a task.
struct CacheTemplate {
    std::shared_ptr<void> section;
    std::function<bool(uint64_t)> prepare;
};

struct Region {
    uint64_t start = 0;
    uint64_t size = 0;
    int prot = kProtNone;
    std::string tag;
    int max_prot = kProtRead | kProtWrite | kProtExec;
    uint8_t alias = 0;
    uint8_t behavior = 0; // xnu mach/vm_behavior.h VM_BEHAVIOR_DEFAULT
    // One state per VM_FLAGS_PURGABLE allocation, shared by its clipped entries.
    // State and storage belong to the object, including across different maps.
    std::shared_ptr<PurgeableObject> purgeable_object;
    bool permanent = false;
    bool immutable_submap_entry = false;
    uint64_t shared_cache_file_id = 0;
    // Object offset for a guest address A is A - object_origin (unsigned).
    // Region splits preserve the origin; a shared alias translates it.
    std::shared_ptr<void> anonymous_section;
    uint64_t object_origin = 0;
    bool sparse = false; // anonymous pages/views installed by checked access
    // Of a large private allocation (sparse): what a first access commits at
    // once. Windows charges committed memory whether it is used or not, and
    // libmalloc reserves 8 and 128 MiB at a time in every process. The other
    // pages of such a piece are used without a fault, so unlike in the other
    // sparse regions their marks (is_resident) say nothing about them.
    uint64_t commit_chunk = 0;
    bool aliased = false; // remap_shared once gave its pages a second address
    std::shared_ptr<SharedAnonymousObject> anonymous_object;
    bool readonly_file_section = false;
    // A vnode view whose pages past EOF are attached on first access.
    std::shared_ptr<const std::atomic<uint64_t>> file_eof;
    bool private_vnode = false; // unshadowed read-only MAP_PRIVATE view
    // A sparse private copy of an immutable file: a page takes its bytes on
    // first access, as vm_fault pages in from the vnode pager. The file
    // offset of address A is A - file_origin; bytes past file_size are zero.
    std::shared_ptr<const uint8_t> file_source;
    uint64_t file_origin = 0, file_size = 0;
    bool is_shared = false; // vm_map_remap_extract sets this on both entries
    uint8_t inheritance = 1; // mach/vm_inherit.h VM_INHERIT_DEFAULT
    // Pre-slid shared-region data. Each task writes through private COW
    // views. This is not a shared anonymous object or an IPC sync key.
    std::shared_ptr<CacheTemplate> cache_template;
    // What RegionMap has in its sums for this entry. A copy is another entry, not counted yet.
    struct Counted {
        enum Kind : uint8_t { none, skipped, internal, external, marked, chunked } kind = none;
        const SharedAnonymousObject* shared = nullptr;
        bool purgeable = false;
        uint64_t size = 0;
        mutable uint64_t committed = 0; // of `chunked`; under GuestMemory::sparse_mutex_ or the exclusive map lock
        Counted() = default;
        Counted(const Counted&) {}
        Counted& operator=(const Counted&) { return *this; }
    } counted;
};

// The entries of a map, keyed by start, with the sums that task_info asks for. XNU reads ledgers, which every
// mapping and fault changes (task.c task_info, ledger_get_entries). To walk the entries took 0.7 ms and more, with the
// map locked, and Apps ask for every picture and every piece of script. So all changes of an entry's place, kind or
// objects are made here, or end with recount(). Under the exclusive map lock, except for add_committed.
class RegionMap {
    using Map = std::map<uint64_t, Region>;
    Map map_;
    void add(uint64_t start, const Region& region);
    void remove(uint64_t start, const Region& region);
    std::optional<uint64_t> known_; // during split(): what is committed, instead of looking
public:
    const uint8_t* base = nullptr;
    struct Sums { uint64_t regions = 0, virtual_size = 0, internal = 0, external = 0; } sums;
    mutable std::atomic<uint64_t> committed{0}; // bytes in the pieces of the large private allocations (commit_chunk)
    // The entries whose pages are counted by their marks, the purgeable ones and those of each shared anonymous object.
    std::set<uint64_t> marked, purgeable;
    std::set<std::pair<const SharedAnonymousObject*, uint64_t>> shared;

    auto begin() { return map_.begin(); }
    auto end() { return map_.end(); }
    auto begin() const { return map_.begin(); }
    auto end() const { return map_.end(); }
    auto find(uint64_t at) { return map_.find(at); }
    auto find(uint64_t at) const { return map_.find(at); }
    auto lower_bound(uint64_t at) { return map_.lower_bound(at); }
    auto lower_bound(uint64_t at) const { return map_.lower_bound(at); }
    auto upper_bound(uint64_t at) { return map_.upper_bound(at); }
    auto upper_bound(uint64_t at) const { return map_.upper_bound(at); }
    Region& at(uint64_t start) { return map_.at(start); }
    const Region& at(uint64_t start) const { return map_.at(start); }
    std::pair<Map::iterator, bool> emplace(uint64_t start, Region region);
    Map::iterator erase(Map::iterator it);
    void merge(RegionMap& others);
    void clear();
    void recount(Region& region);
    void split(Region& left, uint64_t address); // makes an entry of what is from the address on
    void refresh_committed(uint64_t start, uint64_t size);
    void add_committed(const Region& region, uint64_t bytes) const;
};

// Says in the log when Windows has no memory left for `wanted` more bytes; `error`
// is what the failed call returned.
void report_host_memory(uint64_t wanted, unsigned long error = 0);

// See GuestMemory::hold_for_device.
struct DevicePages {
    uint64_t start = 0, size = 0; // whole pages
    std::map<uint64_t, std::unique_ptr<uint8_t[]>> kept; // page address -> bytes, guarded by the map's lock
};

// For a task of std::async that must not slow down the guest threads. Its thread
// comes from the pool of the process and later does other work: it gets its priority back.
class BelowNormalPriority {
public:
    BelowNormalPriority();
    ~BelowNormalPriority();
    BelowNormalPriority(const BelowNormalPriority&) = delete;
    BelowNormalPriority& operator=(const BelowNormalPriority&) = delete;
private:
    int before_ = 0;
};

class GuestMemory {
    // A successful checked page access is reusable only while the same
    // map has had no writer. This includes changes through another map
    // (purge, named entries, file truncation). Advance on every exclusive
    // unlock, including failed/partial operations. No mutex is bypassed.
    class MapMutex {
        std::shared_mutex gate_;
        inline static std::atomic<uint64_t> next_id_{1};
    public:
        const uint64_t id = next_id_.fetch_add(1, std::memory_order_relaxed);
        uint64_t version = 1; // accessed under gate_
        void lock_shared() {
            gate_.lock_shared();
            if (HoldTrace::begin) shared_since_ = HoldTrace::begin();
        }
        bool try_lock_shared() {
            const bool locked = gate_.try_lock_shared();
            if (locked && HoldTrace::begin) shared_since_ = HoldTrace::begin();
            return locked;
        }
        void unlock_shared() {
            if (HoldTrace::begin) HoldTrace::end("map shared", shared_since_);
            gate_.unlock_shared();
        }
        void lock() {
            if (!gate_.try_lock()) {
                ++waiting_;
                gate_.lock();
                --waiting_;
            }
            if (HoldTrace::begin) {
                since_ = HoldTrace::begin();
                if (HoldTrace::map == this) HoldTrace::map_writer = since_.thread, ++HoldTrace::map_writes;
            }
        }
        void unlock() {
            ++version;
            if (HoldTrace::begin) HoldTrace::end("map", since_);
            gate_.unlock();
        }
        // For a reader that comes back in a loop, between two turns. The gate prefers the thread that runs: a
        // writer that has to wake up first would wait for the whole loop.
        void let_writers_in() const {
            for (int i = 0; i < 1000 && waiting_.load(std::memory_order_relaxed); ++i) std::this_thread::yield();
        }
    private:
        std::atomic<uint32_t> waiting_{0};
        inline static thread_local HoldTrace::Start shared_since_;
        HoldTrace::Start since_;
    };
public:
    static constexpr unsigned kAddressBits = 39;  // 512 GiB of guest VA
    static constexpr uint64_t kAddressLimit = uint64_t{1} << kAddressBits;
    // Reserved and never used, before base() and after the space. Translated code keeps the low kAddressBits of a
    // base register once, and adds the constant offsets of the accesses from it afterwards (Dynarmic's
    // fastmem_guard, cpu.cpp): what leaves the space that way faults here, and takes the checked path.
    static constexpr uint64_t kGuard = uint64_t{1} << 20;
    static constexpr uint64_t kPage = 0x4000;    // iOS arm64 page size
    // Allocation hint for shared views, inside the ordinary 21D61 application map,
    // above the first thread stacks (libpthread asks for 0x380000000).
    // Only a hint: XNU has no arena for files, so the search goes on through the
    // rest of the map when this part is full (accepts_file_view).
    static constexpr uint64_t kFileViewBase = 0x390000000;
    static constexpr uint64_t kFileViewEnd = 0xfc0000000; // layout::kJumboMapEnd
    static bool accepts_file_view(uint64_t addr, uint64_t size);
    // The shared region. Its read-only mappings can be views of the cache files,
    // so that nothing is copied and every task shares one set of pages.
    static constexpr uint64_t kCacheBase = 0x180000000;
    static constexpr uint64_t kCacheEnd = 0x280000000;
    struct FileView {
        uint64_t addr, size;
        void* section;
        uint64_t offset;
        int prot, max_prot;
        uint64_t file_id;
        std::shared_ptr<CacheTemplate> cache_template;
    };
    // Before anything else is mapped in the shared region.
    bool map_cache_views(const std::vector<FileView>& views, const std::string& tag);
    // Whole host sections mapped into the guest, for memory the GPU reads in
    // place. Outside the ranges ordinary guest allocations grow into.
    static constexpr uint64_t kSectionBase = 0x1000000000;
    static constexpr uint64_t kSectionEnd = 0x1100000000;
    static constexpr uint64_t kSectionGranularity = 0x10000;
    std::optional<uint64_t> map_section(void* section, uint64_t size, std::string tag,
                                      std::shared_ptr<SharedAnonymousObject> object = {});
    bool unmap_section(uint64_t addr, uint64_t size);
    static std::shared_ptr<SharedAnonymousObject> shared_anonymous_object(
        std::shared_ptr<void> section, std::shared_ptr<void> host_view = {}, uint64_t host_view_size = 0);
    // Refresh live aliases and the optional native view, then count this
    // object's pages once. Results are bytes, restricted to the given range.
    static bool shared_object_residency(const std::shared_ptr<SharedAnonymousObject>& object,
                                       uint64_t offset, uint64_t size, uint64_t& resident, uint64_t& wired);
    // A view of vnode pages. With `eof` (the vnode size, kept by
    // the file system), pages wholly at or past EOF stay detached: an access
    // is KERN_MEMORY_ERROR (SIGBUS), and the first access after the file grew
    // attaches the same shared page (xnu-10002.81.5 vnode_pager_data_request
    // / ubc_setsize_ex).
    bool map_file_pages(uint64_t addr, const std::vector<std::shared_ptr<FilePage>>& pages,
                        int prot, int max_prot, std::string tag,
                        std::shared_ptr<const std::atomic<uint64_t>> eof = {}, uint64_t file_offset = 0,
                        bool replace = false, bool private_vnode = false);
    // Detach one attached page of a view after its vnode shrank below it.
    // Safe against the map being destroyed meanwhile. False if Windows
    // refused to unmap the view.
    static bool revoke_file_page(GuestMemory* memory, uint64_t addr, const FilePage* page);

    // Called with the region lock held, before code in a range changes or goes.
    std::function<void(uint64_t start, uint64_t size)> executable_removed;

    GuestMemory();
    ~GuestMemory();
    // vm_map.c vm_map_terminate, for a task without threads: nothing is mapped from here on, and nothing can be.
    void release();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    uint8_t* base() const { return base_; }

    // All ranges must be page aligned. map() fails on overlap unless `fixed`
    // is set, in which case the overlapped part is replaced.
    bool map(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed = false, int max_prot = 7,
             uint8_t alias = 0, bool purgeable = false, bool permanent = false, int* mach_error = nullptr);
    // Maps the first free range at or above `hint` that ends below `limit`.
    // Searching and mapping are one step: other threads map at the same time.
    std::optional<uint64_t> map_anywhere(uint64_t size, uint64_t hint, uint64_t align, uint64_t limit, int prot,
                                         std::string tag, int max_prot = 7, uint8_t alias = 0, bool purgeable = false,
                                         bool permanent = false, int* mach_error = nullptr);
    // A fastmem fault of translated code at `addr`: installs the page when it
    // is a sparse page not given out yet (zero fill, or a deferred file page
    // that appears whole, see touch_sparse)
    // and the region allows the access, as the checked accessor would on its
    // first touch. True only when this call installed it, so the faulting
    // instruction can run again; false leaves the fault to the fallback.
    bool resolve_fastmem_fault(uint64_t addr, bool write) const;
    // [addr, addr + size), a whole fresh private mapping, takes its bytes
    // from `bytes` (the file from `offset`, `file_size` bytes long) page by
    // page on first access instead of now. The bytes must never change. False
    // leaves the mapping as it was: the caller copies the file itself.
    bool defer_file_copy(uint64_t addr, uint64_t size, std::shared_ptr<const uint8_t> bytes, uint64_t offset,
                         uint64_t file_size);
    // A new private mapping of that kind, which is never committed as a whole. False also when this range cannot have one.
    bool map_file_copy(uint64_t addr, uint64_t size, int prot, std::string tag, int max_prot,
                       std::shared_ptr<const uint8_t> bytes, uint64_t offset, uint64_t file_size);
    // The iOS MAP_JIT entry is randomly placed, and only created once per map.
    int map_jit(uint64_t size, uint64_t low, uint64_t limit, int prot, uint8_t alias, uint64_t& address);
    int purgable_control(uint64_t address, int control, int& state, std::string& unsupported);
    bool unmap(uint64_t addr, uint64_t size, bool remove_shared_region = false, int* mach_error = nullptr);
    int mach_protect(uint64_t addr, uint64_t size, int prot, bool set_max, bool copy, std::string& unsupported);
    bool mark_reusable(uint64_t addr, uint64_t size);
    // Without a value, why names the unsupported case.
    std::optional<bool> advise_reusable(uint64_t start, uint64_t end, int advice, std::string* why = nullptr);
    bool protect(uint64_t addr, uint64_t size, int prot, bool set_max = false);
    bool set_access_behavior(uint64_t start, uint64_t end, uint8_t behavior);
    bool will_need(uint64_t start, uint64_t end);
    std::optional<bool> free_pages(uint64_t start, uint64_t end);
    // Legacy mach_vm_remap, fixed destination, same-map private copy.
    // Returns a kern_return_t, or an explanation for an unsupported mapping.
    int remap_copy(uint64_t target, uint64_t source, uint64_t size, bool overwrite,
                   int& current, int& maximum, std::string& unsupported, uint8_t inheritance = 1,
                   bool asked = false); // current and maximum are the protections of the copy (mach_vm_remap_new)
    int remap_shared(uint64_t& target, uint64_t source, uint64_t size, bool overwrite,
                     int& current, int& maximum, std::string& unsupported,
                     bool anywhere = false, bool random = false, uint64_t mask = 0, uint64_t limit = kAddressLimit,
                     uint8_t inheritance = 1);
    int export_memory_entry(uint64_t source, uint64_t size, int requested_prot, bool protection_is_mask,
                            std::shared_ptr<MemoryEntryBacking>& backing, int& allowed_prot,
                            std::string& unsupported, bool single_object = false);
    // A new zero-filled object no map holds yet (MAP_MEM_NAMED_CREATE), of a
    // page-multiple size. Null when the host has no memory for it.
    static std::shared_ptr<MemoryEntryBacking> create_named_entry(uint64_t size);
    // MAP_MEM_VM_COPY: an entry list holding a copy of [source, source + size)
    // as it is now. Returns a kern_return_t.
    int snapshot_memory_entry(uint64_t source, uint64_t size, std::shared_ptr<MemoryEntryBacking>& backing);
    int map_memory_entry(uint64_t& target, uint64_t size, const std::shared_ptr<MemoryEntryBacking>& backing,
                         uint64_t object_offset, int current, int maximum, bool overwrite,
                         std::string& unsupported, bool anywhere = false, bool random = false,
                         uint64_t mask = 0, uint64_t limit = kAddressLimit, bool private_copy = false,
                         uint8_t inheritance = 1);
    // First free page-aligned range of `size` at or above `hint`. Another thread
    // can take it before it is mapped; use map_anywhere() once guest code runs.
    std::optional<uint64_t> find_free(uint64_t size, uint64_t hint, uint64_t align = kPage) const;

    // Memory of the task that a GPU object uses in place (MTLDevice.h
    // newBufferWithBytesNoCopy:). On a device the kernel wraps the range with
    // an IOMemoryDescriptor, which keeps its pages whatever the task does with
    // its mapping: a command buffer that waits for an event still reads them
    // after munmap. Here the pages keep their last bytes when they are
    // unmapped, and the address belongs to whatever is mapped there next.
    std::shared_ptr<DevicePages> hold_for_device(uint64_t addr, uint64_t size);
    // The pages held at an address that is still mapped, or null.
    std::shared_ptr<DevicePages> held_for_device(uint64_t addr) const;
    // check/read/write for a GPU object's range; `pages` may be null.
    bool device_check(const DevicePages* pages, uint64_t addr, uint64_t size, int need) const;
    bool device_read(const DevicePages* pages, uint64_t addr, void* out, size_t n) const;
    bool device_write(const DevicePages* pages, uint64_t addr, const void* in, size_t n);
    // Whether the task has given some of them back: the address is no longer the same memory.
    bool device_pages_unmapped(const DevicePages& pages) const;

    // Permission check for [addr, addr+size). Lock-free fast path is not
    // needed: the JIT only asks when fastmem faulted or for code fetch.
    // check() prepares checked native access, including first-touch commitment.
    bool check(uint64_t addr, uint64_t size, int need) const;
    bool permits(uint64_t addr, uint64_t size, int need) const;
    struct LockedAccess {
        std::shared_lock<MapMutex> lock;
        uint8_t* data = nullptr;
    };
    std::optional<LockedAccess> lock_access(uint64_t addr, uint64_t size, int need) const;
    // The range as one piece, when it all lies in the task's own mapping.
    std::optional<LockedAccess> device_access(const DevicePages* pages, uint64_t addr, uint64_t size, int need) const;
    std::optional<uint64_t> read_atomic(uint64_t addr, size_t width) const;
    std::optional<Region> region_at(uint64_t addr) const;
    // The object behind an address and where the object begins, without a copy of the whole region.
    struct ObjectAt { std::shared_ptr<SharedAnonymousObject> object; uint64_t origin; };
    std::optional<ObjectAt> object_at(uint64_t addr) const;
    // VM object and offset of a mapped address (kern_synch.c ksyn_findobj).
    std::optional<std::pair<const void*, uint64_t>> object_identity(uint64_t addr) const;
    std::optional<Region> next_region(uint64_t addr) const; // at the address or after it
    std::vector<Region> regions(uint64_t start = 0, uint64_t end = kAddressLimit) const;
    uint64_t mapped_bytes() const;
    int wire_pages(uint64_t address, uint64_t size, bool wiring);
    struct TaskUsage {
        uint64_t internal = 0, external = 0, regions = 0, virtual_size = 0;
    };
    TaskUsage task_usage() const;
    void trace_writers() const { HoldTrace::map = &mutex_; } // HoldTrace
    uint64_t map_version() const {
        std::shared_lock lock(mutex_);
        return mutex_.version;
    }
    // Pin this map generation for publication of optional host metadata.
    // Like executable_removed, the caller must take the map lock first.
    auto lock_map_version(uint64_t expected) const {
        std::shared_lock lock(mutex_);
        if (mutex_.version != expected) lock.unlock();
        return lock;
    }
    struct VmPageCounts {
        uint64_t active = 0, wired = 0, external = 0, purgeable = 0, zero_fills = 0, purges = 0;
        uint64_t volatile_virtual = 0, volatile_resident = 0, volatile_pmap = 0;
        uint64_t ledger_volatile = 0, ledger_nonvolatile = 0;
        // vm_object.c vm_object_ledger_tag_ledgers: tagged objects charge
        // <tag>_footprint when nonvolatile and <tag>_nofootprint when volatile.
        uint64_t tagged_footprint[6] = {}, tagged_nofootprint[6] = {};
        // Pages of each shared cache file, one bit for every page of the shared region.
        struct CachePages { std::vector<uint64_t> present, wired; };
        std::map<uint64_t, CachePages> cache_pages;
        // Pages with more than one address count once: the object, the offset in it
        // and whether any address wired it.
        struct ObjectPage { bool wired = false, purgeable = false; };
        std::map<std::pair<const void*, uint64_t>, ObjectPage> object_pages;
        std::set<std::shared_ptr<CacheTemplate>> templates; // pin keys through the last task
    };
    // Adds the pages of this task. After the last task, add_cache_pages() adds
    // shared-cache pages and live named objects with no remaining task mapping.
    // For HW_USERMEM only, start with fresh counts, take just wired pages
    // from each map and use counts.wired directly (no add_cache_pages).
    // caller: the memory of the task that asks. What other tasks touched is at most a second old.
    bool count_vm_pages(VmPageCounts& counts, bool wired_only = false, bool caller = true) const;
    static void add_cache_pages(VmPageCounts& counts);
    bool count_purgeable_pages(VmPageCounts& counts) const;
    // Makes this task the owner (vm_object vo_owner) of a purgeable object.
    bool take_purgeable_ownership(const std::shared_ptr<PurgeableObject>& object);
    bool fetch_instructions(uint64_t addr, uint32_t* words, size_t count) const;
    bool fetch_image_instructions(uint64_t addr, uint32_t* words, size_t count, std::string_view mapping = {}) const;
    // The sizes in task_info, without the shared region.
    bool resident_size(uint64_t& virtual_size, uint64_t& resident) const;
    // One mincore(2) byte per page.
    std::optional<std::vector<uint8_t>> residency(uint64_t addr, uint64_t size, uint64_t* wired_bytes = nullptr) const;
    void add_vm_events(uint64_t& zero_fills, uint64_t& purges) const;

    // Raw host pointer, no checks. Callers must have validated the range.
    uint8_t* ptr(uint64_t addr) const { return base_ + addr; }

    // Checked accessors for native system code. They return false/nullopt on
    // a guest fault instead of crashing the host.
    bool read(uint64_t addr, void* out, size_t n) const;
    // Refresh a prior snapshot, returning nullopt on a read fault, false if
    // the whole range is identical, and true if bytes were copied.
    std::optional<bool> refresh(uint64_t addr, uint8_t* snapshot, size_t n) const;
    bool write(uint64_t addr, const void* in, size_t n);
    // Loader/host writes that ignore guest write protection (still require
    // the range to be mapped).
    bool write_force(uint64_t addr, const void* in, size_t n);
    template <typename T>
    std::optional<T> load(uint64_t addr) const {
        T v;
        if (!read(addr, &v, sizeof(T))) return std::nullopt;
        return v;
    }
    template <typename T>
    bool store(uint64_t addr, T v) { return write(addr, &v, sizeof(T)); }
    std::optional<std::string> cstring(uint64_t addr, size_t max = 1 << 20) const;

    static uint64_t page_floor(uint64_t a) { return a & ~(kPage - 1); }
    static uint64_t page_ceil(uint64_t a) { return (a + kPage - 1) & ~(kPage - 1); }

private:
    bool isolate_range(uint64_t addr, uint64_t size);
    bool host_commit(uint64_t addr, uint64_t size, int prot, bool fresh = false);
    bool host_protect(uint64_t addr, uint64_t size, int prot);
    bool host_decommit(uint64_t addr, uint64_t size);
    void forget_code(uint64_t addr, uint64_t size);
    void carve(uint64_t addr, uint64_t size);  // remove [addr,addr+size) from table
    void remove_user_wires(uint64_t start, uint64_t end);
    int check_permanent_overwrite(uint64_t addr, uint64_t size); // caller holds mutex_
    bool protect_locked(uint64_t addr, uint64_t size, int prot, bool set_max);
    void split_at(uint64_t address);
    bool unmap_locked(uint64_t addr, uint64_t size, bool remove_shared_region, int* mach_error);
    // The rounded range never changes. Reject unrelated mappings without
    // taking a strong reference to every live Metal buffer on each unmap.
    struct DeviceRange {
        uint64_t start, end;
        std::weak_ptr<DevicePages> pages;
    };
    std::vector<DeviceRange> device_pages_;
    void keep_device_pages(uint64_t addr, uint64_t size); // before the range goes; caller holds mutex_ alone
    template<class Operation> bool outside_device_pages(uint64_t from, uint64_t to, Operation operation) const;
    template<class Operation> bool each_device_piece(const DevicePages* pages, uint64_t addr, uint64_t n, Operation operation) const;
    int extract_locked(uint64_t source, uint64_t size, int requested_prot, bool protection_is_mask,
                       std::shared_ptr<MemoryEntryBacking>& backing, int& allowed_prot,
                       std::string& unsupported, bool single_object, bool local_remap);
    int install_shared_locked(uint64_t address, uint64_t size, const MemoryEntryBacking& backing,
                              uint64_t object_offset, int current, int maximum, uint8_t inheritance,
                              uint64_t remap_source, bool overwrite, std::string& unsupported);
    std::optional<uint64_t> find_free_locked(uint64_t size, uint64_t hint, uint64_t align) const;
    bool map_locked(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed, int max_prot, uint8_t alias,
                    bool purgeable, bool permanent, int* mach_error);
    bool covered(uint64_t addr, uint64_t size, int need, bool touch = false) const;
    // Pages of deferred file copies in the range get their bytes now, and the
    // regions become ordinary sparse memory (before sharing or remapping them).
    bool copy_deferred_files(uint64_t addr, uint64_t size);
    bool touch_sparse(const Region& region, uint64_t addr, uint64_t end) const;
public:
    // Told of every zero-fill fault a map services at access time: the page
    // and the host nanoseconds it took. Runs on the faulting thread under the
    // map's locks, so it must not touch guest memory.
    static inline void (*zero_fill_observer)(uint64_t address, uint64_t nanoseconds) = nullptr;
private:
    bool protect_region(const Region& region, uint64_t addr, uint64_t size, int prot);
    void account_purgeable_wire(uint64_t address, bool added);
    void observe_anonymous_pages(uint64_t address, uint64_t size) const;
    void bind_anonymous_object(const std::shared_ptr<SharedAnonymousObject>& object);
    mutable std::mutex sparse_mutex_; // serialize faults in the same placeholder
#ifdef _WIN32
    // Under sparse_mutex_. Only the staging view spans several pages.
    struct CodePages {
        void* section = nullptr;
        uint8_t* view = nullptr;
        size_t next = 0;
        void close();
        bool install(uint8_t* address, const uint8_t* source);
    };
    mutable CodePages code_pages_;
#endif
    mutable std::atomic<uint64_t> sparse_zero_fills_{0};

    bool jit_entry_exists_ = false; // vm_map.c leaves this set after deallocation
    uint8_t* base_ = nullptr;
    mutable MapMutex mutex_;
    bool checked_access(uint64_t addr, uint64_t size, int need) const; // shared map lock only
    RegionMap regions_;
    TaskUsage walk_usage() const; // IPA_CHECK_USAGE, caller holds map and sparse locks
    // XNU purgeable ledgers belong to the allocating task, not every alias.
    // Weak references leave storage lifetime to maps and named entries.
    std::vector<std::weak_ptr<PurgeableObject>> owned_purgeable_objects_;
    // For every 4 MiB of address space, at least the pages of the longest free
    // range that starts there. First-fit searches skip chunks with it.
    static constexpr uint64_t kGapChunk = 4 << 20;
    mutable std::vector<uint32_t> gaps_ = std::vector<uint32_t>(size_t(kAddressLimit / kGapChunk), UINT32_MAX);
    struct FirstFit { uint64_t hint, size, address; };
    FirstFit first_fit_{};
    void note_gap(uint64_t address); // after the region at the address was removed
    // One bit for every guest page that was seen in host memory since it was mapped.
    // A page stays resident as long as it is mapped, since a guest has no swap, so
    // only the others are asked for. Cleared under the exclusive map lock except
    // for MADV_FREE, which serializes with scan publication under reset_mutex_.
    mutable std::mutex reset_mutex_;
    uint64_t reset_version_ = 0;
    // In groups of 1 GiB, made by the first mark in each: most tasks use a few.
    static constexpr uint64_t kResidentWords = 1024;
    static inline const std::atomic<uint64_t> no_residents_[kResidentWords]{};
    std::unique_ptr<std::atomic<std::atomic<uint64_t>*>[]> resident_;
    uint64_t resident_word(uint64_t word) const {
        const auto* group = resident_[word / kResidentWords].load(std::memory_order_acquire);
        return (group ? group : no_residents_)[word % kResidentWords].load(std::memory_order_relaxed);
    }
    void set_resident(uint64_t page) const;
    mutable std::mutex refresh_mutex_;
    mutable std::chrono::steady_clock::time_point cache_refresh_{}, peer_refresh_{}, own_refresh_{};
    mutable std::chrono::steady_clock::duration own_refresh_cost_{};
    // What was mapped or given back since the task itself was last looked at as a
    // whole: looked at each time, or memory that an App just took would be missing.
    static constexpr size_t kNewRanges = 2048;
    mutable std::mutex new_ranges_mutex_;
    mutable std::vector<std::pair<uint64_t, uint64_t>> new_ranges_; // start, end
    void note_new(uint64_t start, uint64_t size) const;
    std::atomic<bool> closing_ = false;
    mutable std::future<void> cache_refresh_task_; // joined before the members above go
    bool refresh_resident(bool shared_region, bool caller = true) const;
    bool refresh_resident(uint64_t start, uint64_t size, bool background = false) const;
    void forget_resident(uint64_t start, uint64_t size);
    bool is_resident(uint64_t address) const {
        return resident_word(address / kPage / 64) >> (address / kPage % 64) & 1;
    }
    uint64_t count_resident(uint64_t start, uint64_t size) const;
    std::map<uint64_t, std::shared_ptr<FilePage>> file_pages_;
    // Pages of views that track their vnode's EOF. The map changes only with
    // mutex_ held exclusively; `attached` also changes on a first touch under
    // the shared lock and sparse_mutex_.
    struct FileViewPage {
        uint64_t offset = 0;
        mutable std::atomic<bool> attached{false};
    };
    std::map<uint64_t, std::unique_ptr<FileViewPage>> file_view_pages_;
    bool touch_file_view(const Region& region, uint64_t addr, uint64_t end) const;
#ifdef _WIN32
    // Up to one page-file section per original allocation. Each alias holds
    // a reference independent of the source address and maps the same offset.
    struct SectionPage {
        std::shared_ptr<void> handle;
        uint64_t offset;
        std::shared_ptr<SharedAnonymousObject> anonymous_object;
    };
    std::map<uint64_t, SectionPage> section_pages_;
    std::set<std::pair<const SharedAnonymousObject*, uint64_t>> shared_pages_; // those with an anonymous_object
    struct CacheFileBacking {
        uint64_t start, size, offset, file_id;
        std::shared_ptr<void> section;
    };
    std::vector<CacheFileBacking> cache_file_backings_;
    bool attach_page(uint64_t address, const SectionPage& page, int prot);
    bool map_section_pages(uint64_t address, uint64_t size, int prot);
#endif
    std::map<uint64_t, unsigned> wire_depth_;
    std::mutex wiring_mutex_; // taken before mutex_
    uint64_t zero_fills_ = 0, purges_ = 0;
};

}  // namespace ipa
