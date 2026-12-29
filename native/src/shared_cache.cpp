#include "shared_cache.h"
#include "code_signature.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>
#include <vector>

#include "layout.h"
#include "file_page.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ipa {

namespace {

template <typename T>
T rd(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

int guest_prot(uint32_t vm_prot) {
    int p = kProtNone;
    if (vm_prot & 1) p |= kProtRead;
    if (vm_prot & 2) p |= kProtWrite;
    if (vm_prot & 4) p |= kProtExec;
    return p;
}

// dyld_cache_slide_info3 (arm64e, iOS 12-17).
// A null output validates the chain and counts pointers without rebasing.
bool slide_chain_v3(const uint8_t* data, uint8_t* output, uint64_t size, uint64_t loc,
                    uint64_t auth_value_add, SharedCacheStats& st) {
    for (;;) {
        if (loc > size || size - loc < 8) return false;
        const uint64_t raw = rd<uint64_t>(data + loc);
        const uint64_t next = (raw >> 51) & 0x7FF;
        uint64_t value;
        if (raw >> 63) {  // authenticated: offset from cache base, PAC dropped
            value = auth_value_add + (raw & 0xFFFFFFFF);
            ++st.auth_pointers;
        } else {
            const uint64_t v51 = raw & 0x0007FFFFFFFFFFFFull;
            value = ((v51 & 0x0007F80000000000ull) << 13) | (v51 & 0x000007FFFFFFFFFFull);
            ++st.plain_pointers;
        }
        if (output) std::memcpy(output + loc, &value, 8);
        if (!next) break;
        loc += next * 8;
    }
    return true;
}

bool apply_slide_v3(uint8_t* data, const CacheMapping& m, const uint8_t* si, uint64_t si_size,
                    SharedCacheStats& st, std::string& error) {
    const uint32_t page_size = rd<uint32_t>(si + 4), count = rd<uint32_t>(si + 8);
    const uint64_t auth_value_add = rd<uint64_t>(si + 16);
    if (24 + uint64_t(count) * 2 > si_size) {
        error = "slide info v3 truncated";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t start = rd<uint16_t>(si + 24 + i * 2);
        if (start == 0xFFFF) continue;  // DYLD_CACHE_SLIDE_V3_PAGE_ATTR_NO_REBASE
        if (!slide_chain_v3(data, data, m.size, uint64_t(i) * page_size + start, auth_value_add, st)) {
            error = "slide chain leaves mapping";
            return false;
        }
    }
    return true;
}

// dyld_cache_slide_info5 (arm64e, iOS 18): DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE.
bool apply_slide_v5(uint8_t* data, const CacheMapping& m, const uint8_t* si, uint64_t si_size,
                    SharedCacheStats& st, std::string& error) {
    const uint32_t page_size = rd<uint32_t>(si + 4), count = rd<uint32_t>(si + 8);
    const uint64_t value_add = rd<uint64_t>(si + 16);
    if (24 + uint64_t(count) * 2 > si_size) {
        error = "slide info v5 truncated";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t start = rd<uint16_t>(si + 24 + i * 2);
        if (start == 0xFFFF) continue;
        uint64_t loc = m.address + uint64_t(i) * page_size + start;
        for (;;) {
            if (loc + 8 > m.address + m.size) {
                error = "slide chain leaves mapping";
                return false;
            }
            uint8_t* p = data + (loc - m.address);
            const uint64_t raw = rd<uint64_t>(p);
            const uint64_t next = (raw >> 52) & 0x7FF;
            uint64_t value = value_add + (raw & 0x3FFFFFFFFull);
            if (raw >> 63) {
                ++st.auth_pointers;
            } else {
                value |= ((raw >> 34) & 0xFF) << 56;
                ++st.plain_pointers;
            }
            std::memcpy(p, &value, 8);
            if (!next) break;
            loc += next * 8;
        }
    }
    return true;
}

}  // namespace

namespace {
// Runs work(i) for i in [0, count) on the host's processors.
template<class Work>
void in_parallel(size_t count, Work work) {
    std::atomic<size_t> next{0};
    const auto run = [&] { for (size_t i; (i = next.fetch_add(1)) < count;) work(i); };
    std::vector<std::thread> threads;
    const size_t helpers = std::min<size_t>(count, std::clamp(std::thread::hardware_concurrency(), 1u, 16u)) - (count ? 1 : 0);
    for (size_t i = 0; i < helpers; ++i) threads.emplace_back(run);
    run();
    for (auto& t : threads) t.join();
}

// The page hashes of a cache file are checked once for as long as the file
// stays the same. The kernel also validates a page when it is first read.
struct VerifiedFiles {
    std::mutex mutex;
    std::map<std::string, uint64_t> limits; // identity -> end of the covered range
};
std::string file_stamp(const DyldCache::File& file) {
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(file.path, ec);
    return file.path.filename().string() + " " + std::to_string(file.size) + " " +
           std::to_string(ec ? 0 : time.time_since_epoch().count()) + " " + std::to_string(file.file_id);
}

void slide_mapping(uint8_t* data, const DyldCache::File& f, const CacheMapping& m,
                   SharedCacheStats& stats, std::string& error) {
    if (!m.slide_info_size) return;
    if (m.slide_info_offset > f.size || m.slide_info_size > f.size - m.slide_info_offset ||
        m.slide_info_size < 24) { error = "invalid slide info extent"; return; }
    const uint8_t* si = f.data + m.slide_info_offset;
    const uint32_t version = rd<uint32_t>(si);
    stats.slide_info_version = version;
    if (version == 3) apply_slide_v3(data, m, si, m.slide_info_size, stats, error);
    else if (version == 5) apply_slide_v5(data, m, si, m.slide_info_size, stats, error);
    else error = "unsupported shared cache slide info version " + std::to_string(version);
}

#ifdef _WIN32
// xnu-10002.81.5 osfmk/vm/vm_shared_region_pager.c:
// shared_region_pager_data_request slides a page on page-in. Keep the
// rebased page in the section for all tasks, outside their own COW views.
struct SlidePages {
    static constexpr uint64_t page = GuestMemory::kPage;
    std::shared_ptr<void> file;
    std::shared_ptr<const uint8_t> source;
    std::shared_ptr<uint8_t> staging;
    uint64_t add;
    size_t stride;
    std::vector<uint16_t> starts;
    std::vector<uint8_t> ready;
    std::mutex mutex;

    bool prepare(uint64_t offset) {
        const size_t i = size_t(offset / page);
        if (i >= ready.size() || offset % page) return false;
        std::lock_guard lock(mutex);
        if (ready[i]) return true;
        auto* dest = staging.get() + offset;
        if (!VirtualAlloc(dest, page, MEM_COMMIT, PAGE_READWRITE)) {
            report_host_memory(page, GetLastError());
            return false;
        }
        std::memcpy(dest, source.get() + offset, page);
        SharedCacheStats unused;
        for (size_t at = 0; at < page; at += stride) {
            const auto start = starts[(offset + at) / stride];
            if (start != 0xffff && !slide_chain_v3(dest + at, dest + at, stride, start, add, unused)) return false;
        }
        ready[i] = 1;
        return true;
    }
};

// Use the existing whole-mapping path for any other format or for a
// chain that spans pages. The eager path diagnoses invalid data as before.
std::shared_ptr<CacheTemplate> sparse_template(const DyldCache::File& f, const CacheMapping& m,
                                               SharedCacheStats& stats) {
    constexpr auto page = SlidePages::page;
    if (m.slide_info_offset > f.size || m.slide_info_size > f.size - m.slide_info_offset ||
        m.slide_info_size < 24 || !f.map_handle) return {};
    const auto* si = f.data + m.slide_info_offset;
    // 21D61 has four 4 KiB slide chains per 16 KiB guest page.
    const auto stride = rd<uint32_t>(si + 4);
    const size_t count = rd<uint32_t>(si + 8);
    if (rd<uint32_t>(si) != 3 || (stride != 4096 && stride != page) ||
        count * stride != m.size || count * 2 + 24 > m.slide_info_size) return {};

    auto pages = std::make_shared<SlidePages>();
    // The last task can outlive the DyldCache that supplied the file.
    // Retain its deny-write open and use independent read-only views.
    HANDLE file;
    if (!DuplicateHandle(GetCurrentProcess(), f.file_handle, GetCurrentProcess(), &file, 0, FALSE, DUPLICATE_SAME_ACCESS)) return {};
    pages->file.reset(file, CloseHandle);
    const auto view = [&]() -> std::shared_ptr<const uint8_t> {
        auto* base = static_cast<const uint8_t*>(MapViewOfFile(f.map_handle, FILE_MAP_READ, 0, 0, 0));
        if (!base) return {};
        return {std::shared_ptr<const uint8_t>(base, UnmapViewOfFile), base + m.file_offset};
    };
    pages->add = rd<uint64_t>(si + 16);
    pages->stride = stride;
    pages->starts.resize(count);
    std::memcpy(pages->starts.data(), si + 24, count * 2);
    pages->ready.resize(size_t(m.size / page));
    SharedCacheStats checked;
    checked.slide_info_version = 3;
    {
        // Release the validation view and its working set before execution.
        auto data = view();
        if (!data) return {};
        for (size_t i = 0; i < count; ++i) {
            const auto start = pages->starts[i];
            if (start != 0xffff && !slide_chain_v3(data.get() + i * stride, nullptr, stride, start, pages->add, checked)) return {};
        }
    }
    pages->source = view();
    if (!pages->source) return {};
    auto object = std::make_shared<CacheTemplate>();
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                       DWORD(m.size >> 32), DWORD(m.size), nullptr);
    if (!handle) return {};
    object->section.reset(handle, CloseHandle);
    auto* staging = static_cast<uint8_t*>(MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, 0));
    if (!staging) return {};
    pages->staging.reset(staging, UnmapViewOfFile);
    object->prepare = [pages](uint64_t offset) { return pages->prepare(offset); };
    stats = checked;
    return object;
}

// xnu-10002.81.5 osfmk/vm/vm_shared_region.c maps shared-region
// objects with copy=TRUE. All tasks here use the same unslid addresses.
// Rebase once, then retain the pristine pagefile section only while mapped.
// File verification and bounds checks still precede every lookup.
struct TemplateSlot {
    std::mutex mutex;
    std::weak_ptr<CacheTemplate> section;
    SharedCacheStats stats;
};
std::shared_ptr<CacheTemplate> prepare_template(const DyldCache::File& f, const CacheMapping& m,
                                                SharedCacheStats& stats, std::string& error, bool make) {
    using Key = std::tuple<std::string, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t>;
    static std::mutex registry;
    static std::map<Key, TemplateSlot> mappings;
    Key key{file_stamp(f), f.fs_id, m.address, m.size, m.file_offset, m.slide_info_offset, m.slide_info_size};
    TemplateSlot* slot;
    {
        std::lock_guard guard(registry);
        slot = &mappings[key];
    }
    std::lock_guard lock(slot->mutex);
    if (auto live = slot->section.lock()) {
        stats = slot->stats;
        stats.reused = m.size;
        return live;
    }
    if (!make) return {};
    if (auto sparse = sparse_template(f, m, stats)) {
        slot->stats = stats;
        slot->section = sparse;
        return sparse;
    }
    auto section = std::make_shared<CacheTemplate>();
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(m.size >> 32),
                                       DWORD(m.size), nullptr);
    if (!handle) { report_host_memory(m.size, GetLastError()); return {}; }
    section->section.reset(handle, CloseHandle);
    auto* data = static_cast<uint8_t*>(MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, SIZE_T(m.size)));
    if (!data) return {};
    std::unique_ptr<void, decltype(&UnmapViewOfFile)> staging(data, UnmapViewOfFile);
    std::memcpy(data, f.data + m.file_offset, size_t(m.size));
    slide_mapping(data, f, m, stats, error);
    if (!error.empty()) return {};
    staging.reset();
    slot->stats = stats;
    slot->section = section;
    return section;
}
#endif

bool verify_files(const DyldCache& cache, SignaturePolicy policy, std::vector<uint64_t>& limits, std::string& error) {
    static VerifiedFiles known;
    std::lock_guard lock(known.mutex); // the second task of this launch reuses the result
    const auto record = cache.files().front().path.parent_path() / "verified-pages.txt";
    if (known.limits.empty() && policy == SignaturePolicy::Development) {
        std::ifstream in(record);
        std::string line;
        while (std::getline(in, line))
            if (const auto tab = line.find('\t'); tab != line.npos) known.limits[line.substr(0, tab)] = std::strtoull(line.c_str() + tab + 1, nullptr, 10);
    }
    const auto& files = cache.files();
    limits.assign(files.size(), 0);
    std::vector<std::string> errors(files.size());
    std::atomic<bool> added{false}, mismatch{false};
    std::mutex results;
    // Every task after the first finds all of them here: no threads for that.
    std::vector<std::string> stamps(files.size());
    std::vector<size_t> unknown;
    for (size_t i = 0; i < files.size(); ++i) {
        stamps[i] = file_stamp(files[i]);
        const auto it = policy == SignaturePolicy::Development ? known.limits.find(stamps[i]) : known.limits.end();
        if (it != known.limits.end()) limits[i] = it->second;
        else unknown.push_back(i);
    }
    in_parallel(unknown.size(), [&](size_t n) {
        const size_t i = unknown[n];
        const auto& file = files[i];
        const auto& stamp = stamps[i];
        if (file.size < 56) { errors[i] = "truncated cache signature fields"; return; }
        std::string why;
        const auto verified = verify_code_signature({file.data, size_t(file.size)}, rd<uint64_t>(file.data + 40),
                                                    rd<uint64_t>(file.data + 48), why, policy);
        if (!verified) { errors[i] = file.path.filename().string() + ": " + why; return; }
        std::lock_guard guard(results);
        report_signature_pages(file.path.filename().string(), *verified);
        limits[i] = verified->code_limit;
        if (verified->mismatches.empty()) { known.limits[stamp] = limits[i]; added = true; }
        else mismatch = true;
    });
    for (auto& e : errors) if (!e.empty()) { error = e; return false; }
    if (added && !mismatch && policy == SignaturePolicy::Development) {
        std::ofstream out(record, std::ios::trunc);
        for (const auto& file : files) {
            const auto stamp = file_stamp(file);
            if (const auto it = known.limits.find(stamp); it != known.limits.end()) out << stamp << '\t' << it->second << '\n';
        }
    }
    return true;
}
} // namespace

bool map_shared_cache(GuestMemory& mem, const DyldCache& cache, SharedCacheStats& st, std::string& error,
                      SignaturePolicy policy) {
    const auto t0 = std::chrono::steady_clock::now();
    // dyld-1122.1.2 cache-builder/dyld_cache_format.h: each file has its own
    // codeSignatureOffset/Size. Check the original file pages before sliding.
    std::vector<uint64_t> limits;
    if (!verify_files(cache, policy, limits, error)) return false;
    std::vector<GuestMemory::FileView> views;
    std::vector<const CacheMapping*> copied;
    for (const auto& m : cache.mappings()) {
        if (m.size == 0) continue;
        const auto& f = cache.files()[size_t(m.file)];
        const auto limit = limits.at(size_t(m.file));
        if (m.file_offset > limit || m.size > limit - m.file_offset) {
            error = "cache mapping outside verified code range"; return false;
        }
        if (m.file_offset > f.size || m.size > f.size - m.file_offset) {
            error = "cache mapping outside its file"; return false;
        }
        st.bytes += m.size;
        ++st.mappings;
        const int init = guest_prot(m.init_prot), max = guest_prot(m.max_prot);
        const bool aligned = !((m.address | m.size | m.file_offset) & (GuestMemory::kPage - 1));
#ifdef _WIN32
        if (aligned && !m.slide_info_size && !((init | max) & kProtWrite) && f.map_handle) {
            views.push_back({m.address, m.size, f.map_handle, m.file_offset, init, max, f.file_id});
            continue;
        }
#endif
        (void)aligned;
        copied.push_back(&m);
    }
#ifdef _WIN32
    if (!std::getenv("IPA_CACHE_EAGER")) {
        std::vector<std::shared_ptr<CacheTemplate>> sections(copied.size());
        std::vector<SharedCacheStats> counts(copied.size());
        std::vector<std::string> failures(copied.size());
        const auto prepare = [&](size_t i, bool make) {
            const auto& m = *copied[i];
            if (!m.slide_info_size || ((m.address | m.size) & (GuestMemory::kPage - 1)) ||
                m.address < GuestMemory::kCacheBase || m.address >= GuestMemory::kCacheEnd ||
                m.size > GuestMemory::kCacheEnd - m.address) return;
            sections[i] = prepare_template(cache.files()[size_t(m.file)], m, counts[i], failures[i], make);
        };
        std::vector<size_t> missing; // the first task makes them, for all that run meanwhile
        for (size_t i = 0; i < copied.size(); ++i) {
            prepare(i, false);
            if (!sections[i]) missing.push_back(i);
        }
        in_parallel(missing.size(), [&](size_t n) { prepare(missing[n], true); });
        std::vector<const CacheMapping*> remaining;
        for (size_t i = 0; i < copied.size(); ++i) {
            if (!failures[i].empty()) { error = failures[i]; return false; }
            if (!sections[i]) { remaining.push_back(copied[i]); continue; }
            const auto& m = *copied[i];
            views.push_back({m.address, m.size, nullptr, 0, guest_prot(m.init_prot), guest_prot(m.max_prot), 0, sections[i]});
            st.cow_bytes += m.size;
            st.reused += counts[i].reused;
            st.plain_pointers += counts[i].plain_pointers;
            st.auth_pointers += counts[i].auth_pointers;
            st.slide_info_version = counts[i].slide_info_version;
        }
        copied.swap(remaining);
    }
#endif
    if (!views.empty() && !mem.map_cache_views(views, "dyld-cache")) { error = "cannot map shared cache file views"; return false; }
    // Private copies: pages with pointers that the slide information rewrites.
    for (const auto* m : copied) {
        const uint64_t start = GuestMemory::page_floor(m->address), end = GuestMemory::page_ceil(m->address + m->size);
        if (!mem.map(start, end - start, kProtRead | kProtWrite, "dyld-cache", false, guest_prot(m->max_prot))) {
            error = "cannot map shared cache range at 0x" + std::to_string(m->address);
            return false;
        }
    }
    struct Piece { const CacheMapping* mapping; uint64_t offset, size; };
    std::vector<Piece> pieces;
    for (const auto* m : copied)
        for (uint64_t at = 0; at < m->size; at += 8 << 20) pieces.push_back({m, at, std::min<uint64_t>(8 << 20, m->size - at)});
    in_parallel(pieces.size(), [&](size_t i) {
        const auto& piece = pieces[i];
        std::memcpy(mem.ptr(piece.mapping->address + piece.offset),
                    cache.files()[size_t(piece.mapping->file)].data + piece.mapping->file_offset + piece.offset, size_t(piece.size));
    });
    std::vector<SharedCacheStats> stats(copied.size());
    std::vector<std::string> errors(copied.size());
    in_parallel(copied.size(), [&](size_t i) {
        const auto& m = *copied[i];
        slide_mapping(mem.ptr(m.address), cache.files()[size_t(m.file)], m, stats[i], errors[i]);
    });
    for (size_t i = 0; i < copied.size(); ++i) {
        if (!errors[i].empty()) { error = errors[i]; return false; }
        st.plain_pointers += stats[i].plain_pointers;
        st.auth_pointers += stats[i].auth_pointers;
        if (stats[i].slide_info_version) st.slide_info_version = stats[i].slide_info_version;
        const uint64_t start = GuestMemory::page_floor(copied[i]->address), end = GuestMemory::page_ceil(copied[i]->address + copied[i]->size);
        if (!mem.protect(start, end - start, guest_prot(copied[i]->init_prot))) {
            error = "cannot protect rebased cache mapping"; return false;
        }
    }
    // The pre-installed shared region also contains an anonymous dynamic
    // config page. dyld-1122.1.2 SharedCacheRuntime.cpp configureDynamicData()
    // supplies it; xnu-10002.81.5 bsd/vm/vm_unix.c shared_region_map_and_slide_2_np
    // accepts sf_fd=-1 and copies this page into the shared region read-only.
    // Use the actual backing cache file identity, shared with future stat calls.
    if (cache.dynamic_data_max_size) {
        if (cache.dynamic_data_max_size < 32 || !mem.map(cache.dynamic_data_address, GuestMemory::kPage,
            kProtRead | kProtWrite, "dyld-cache-dynamic-data", false, kProtRead)) {
            error = "cannot map shared cache dynamic data"; return false;
        }
        uint8_t data[32] = {};
        std::memcpy(data, "dyld_data    v0", 15);
        std::memcpy(data + 16, &cache.files().front().fs_id, 8);
        std::memcpy(data + 24, &cache.files().front().file_id, 8);
        mem.write(cache.dynamic_data_address, data, sizeof data);
        mem.protect(cache.dynamic_data_address, GuestMemory::kPage, kProtRead);
    }
    st.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

std::optional<uint64_t> SharedCacheSymbols::lookup(const std::string& library, const std::string& symbol) {
    const std::string lib = library.empty() ? "/usr/lib/libSystem.B.dylib" : library;
    auto idx = cache_.image_index(lib);
    if (!idx) return std::nullopt;
    return cache_.find_export(*idx, symbol);
}

}  // namespace ipa
