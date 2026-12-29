#include "translations.h"
#include "translator_identity.h"
#include "code_signature.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/A64/ipa_shared_code.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <intrin.h>

namespace ipa {
namespace {
// Whether this build can use the translations in `file` (translator_identity.cmake).
bool usable(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    uint64_t header[2]{}; // a64_interface.cpp FileHeader: magic, identity
    return in.read(reinterpret_cast<char*>(header), sizeof header) && header[1] == kTranslatorIdentity;
}

// cpu.cpp steers the guest main thread to the fastest class. Keep this
// worker off those cores on hybrid processors, even during startup.
bool use_background_cores() {
    if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST)) return false;
    GROUP_AFFINITY group{};
    if (!GetThreadGroupAffinity(GetCurrentThread(), &group)) return false;
    ULONG size = 0;
    GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
    std::vector<uint8_t> bytes(size);
    if (!size || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(bytes.data()), size,
                                            &size, GetCurrentProcess(), 0)) return false;
    BYTE fastest = 0, slowest = 255;
    DWORD_PTR mask = 0;
    for (size_t at = 0; at < size;) {
        const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(bytes.data() + at);
        at += info->Size;
        if (info->Type != CpuSetInformation) continue;
        const auto& cpu = info->CpuSet;
        fastest = std::max(fastest, cpu.EfficiencyClass);
        if (cpu.EfficiencyClass < slowest) {
            slowest = cpu.EfficiencyClass;
            mask = 0;
        }
        if (cpu.Group == group.Group && cpu.EfficiencyClass == slowest && (!cpu.Allocated || cpu.AllocatedToTargetProcess))
            mask |= DWORD_PTR(1) << cpu.LogicalProcessorIndex;
    }
    if (fastest == slowest) return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
    mask &= group.Mask;
    return mask && SetThreadAffinityMask(GetCurrentThread(), mask);
}
// The seed's blocks stay in every copy: the scene host's own code and the
// system code Apps share (precompile).
constexpr uint64_t kLargestSeed = uint64_t(128) << 20;
// System entry points recorded per App (one file each, in the order the App
// first ran them). Two games share 87% of theirs, 99% of the first quarter;
// a game engine's shader compiler adds many that other Apps never run.
constexpr size_t kMostRecorded = 400000;
// Precompiled: what at least two Apps ran, or the earliest of a single App.
constexpr size_t kEarliestOfOne = 100000;
// Lists that wait in "more/<name>" (keep_in): no more are added to so many.
constexpr size_t kMostLists = 16;

// Host policy: one low-priority compiler per foreground task, bounded even
// for an app that repeatedly maps large frameworks. No guest address is
// chosen or reserved by this cache.
constexpr size_t kImageLocations = 32768, kImageCount = 64;
constexpr uint64_t kImageBytes = uint64_t(256) << 20;
// dynarmic/frontend/A64/a64_location_descriptor.h: the low 56 bits are
// the PC. Preserve FPCR mode, discard single-step and reserved flags.
constexpr uint64_t kPcMask = (uint64_t{1} << 56) - 1;
constexpr uint64_t kFpcrMask = uint64_t{0x07c80000} << 37;

// A list of save_locations(checked) with at most `most` entries. Empty when it is damaged.
std::vector<uint64_t> checked_locations(const std::filesystem::path& file, size_t most) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return {};
    std::array<uint8_t,32> digest;
    const auto bytes = size_t(in.tellg());
    if (bytes <= digest.size() || bytes > digest.size() + most * 8 || bytes % 8) return {};
    std::vector<uint64_t> offsets((bytes - digest.size()) / 8);
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(digest.data()), digest.size()) ||
        !in.read(reinterpret_cast<char*>(offsets.data()), offsets.size() * 8) ||
        sha256({reinterpret_cast<const uint8_t*>(offsets.data()), offsets.size() * 8}) != digest) return {};
    return offsets;
}

bool within(uint64_t location, uint64_t low, uint64_t high) {
    return !(location & ~(kPcMask | kFpcrMask)) && !(location & 3) && (location & kPcMask) >= low && (location & kPcMask) < high;
}

// .timeline, distinct from the scene host's .locations and the optional
// image compiler's .offsets. The whole file belongs to one main image.
// A section belongs to one executable mapping of a specific slice.
using ImageKey = std::array<uint64_t, 5>; // image ID (20 bytes), kind, slice-relative file offset, size
using History = std::map<ImageKey, std::vector<uint64_t>>;
constexpr uint64_t kTimeline = 0x3130454d49544150; // PATIME01
constexpr size_t kMaxMappings = 512;
constexpr size_t kMaxDemand = 1536 * 1024;
constexpr size_t kMaxWords = 1 + ImageKey{}.size() + (kMaxMappings + 1) * (ImageKey{}.size() + 1) + kMaxDemand;
// All ranges are <= 4 GiB. Keep FPCR and offset intact, using bits
// 32..55 for the first demand in ms (saturates after about 4.6 hours).
constexpr uint64_t kTimeMask = kPcMask & ~uint64_t(UINT32_MAX);
uint64_t when(uint64_t entry) { return entry & kTimeMask; }
bool earlier(uint64_t a, uint64_t b) { return when(a) < when(b); }

History read_history(const std::filesystem::path& file, const ImageKey& main) {
    const auto words = checked_locations(file, kMaxWords);
    size_t at = 1 + main.size();
    if (words.size() < at || words[0] != kTimeline || !std::equal(main.begin(), main.end(), words.begin() + 1)) return {};
    History history;
    size_t remaining = kMaxDemand;
    while (at < words.size()) {
        ImageKey key;
        if (history.size() >= kMaxMappings + 1 || words.size() - at <= key.size()) return {};
        std::copy_n(words.begin() + at, key.size(), key.begin());
        at += key.size();
        const size_t count = size_t(words[at++]);
        if (!count || count > remaining || count > words.size() - at || history.contains(key)) return {};
        auto& entries = history[key];
        entries.assign(words.begin() + at, words.begin() + at + count);
        for (auto entry : entries)
            if (!within(entry & ~kTimeMask, 0, key.back())) return {};
        if (!std::is_sorted(entries.begin(), entries.end(), earlier)) return {};
        remaining -= count;
        at += count;
    }
    return history;
}

std::vector<uint64_t> image_offsets(const std::filesystem::path& file, uint64_t size) {
    auto offsets = checked_locations(file, kImageLocations);
    for (const auto location : offsets)
        if (!within(location, 0, size)) return {};
    return offsets;
}

std::vector<uint64_t> read_locations(const std::filesystem::path& file) {
    std::vector<uint64_t> out;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return out;
    const auto bytes = size_t(in.tellg());
    out.resize(std::min(bytes / 8, kMostRecorded));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size() * 8));
    out.resize(size_t(in.gcount()) / 8);
    return out;
}

// Only guest instruction words are read while compiling; nothing runs.
struct CodeReader final : Dynarmic::A64::UserCallbacks {
    explicit CodeReader(const Translations::Fetch& fetch) : fetch(fetch) {}
    const Translations::Fetch& fetch;
    std::optional<std::uint32_t> MemoryReadCode(Dynarmic::A64::VAddr vaddr) override {
        std::uint32_t word;
        if (!fetch(vaddr, &word, 1)) return {};
        return word;
    }
    bool MemoryReadCodeWords(Dynarmic::A64::VAddr vaddr, std::uint32_t* out, size_t count) override { return fetch(vaddr, out, count); }
    std::uint8_t MemoryRead8(Dynarmic::A64::VAddr) override { return 0; }
    std::uint16_t MemoryRead16(Dynarmic::A64::VAddr) override { return 0; }
    std::uint32_t MemoryRead32(Dynarmic::A64::VAddr) override { return 0; }
    std::uint64_t MemoryRead64(Dynarmic::A64::VAddr) override { return 0; }
    Dynarmic::A64::Vector MemoryRead128(Dynarmic::A64::VAddr) override { return {}; }
    void MemoryWrite8(Dynarmic::A64::VAddr, std::uint8_t) override {}
    void MemoryWrite16(Dynarmic::A64::VAddr, std::uint16_t) override {}
    void MemoryWrite32(Dynarmic::A64::VAddr, std::uint32_t) override {}
    void MemoryWrite64(Dynarmic::A64::VAddr, std::uint64_t) override {}
    void MemoryWrite128(Dynarmic::A64::VAddr, Dynarmic::A64::Vector) override {}
    void InterpreterFallback(Dynarmic::A64::VAddr, size_t) override {}
    void CallSVC(std::uint32_t) override {}
    void ExceptionRaised(Dynarmic::A64::VAddr, Dynarmic::A64::Exception) override {}
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 0; }
    std::uint64_t GetCNTPCT() override { return 0; }
};
} // namespace

struct Translations::Mapping {
    ImageKey key{};
    uint64_t base;
    Fetch fetch;
    std::atomic<bool> live{true};
};

void Translations::track_image(uint64_t start, uint64_t size, const std::array<uint8_t, 20>& image_id,
                               uint64_t file_offset, Fetch fetch) try {
    if (!size || size > (1ULL << 32) || ((start | size) & 3) || start > kPcMask - size ||
        image_id == std::array<uint8_t, 20>{}) return;
    std::lock_guard lock(mutex_);
    if (stop_ || mappings_.size() >= kMaxMappings || (fetch && !tracking_)) return;
    auto range = std::make_shared<Mapping>();
    std::memcpy(range->key.data(), image_id.data(), image_id.size());
    range->key[2] |= (fetch ? 2ULL : 1ULL) << 32;
    range->key[3] = file_offset;
    range->key[4] = size;
    range->base = start;
    range->fetch = std::move(fetch);
    mappings_.push_back(std::move(range));
    wake_.notify_all();
} catch (const std::bad_alloc&) {
    // The guest mapping has already succeeded.
}

std::shared_ptr<Dynarmic::A64::SharedCode> Translations::get(const Dynarmic::A64::UserConfig& config) {
    std::lock_guard lock(mutex_);
    if (code_) return code_;
    code_ = Dynarmic::A64::CreateSharedCode(config);
    // IPA_PROBE (cpu.cpp) changes fetched instructions: nothing is loaded or stored.
    if (file_.empty() || std::getenv("IPA_PROBE")) return code_;
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    const auto start = std::chrono::steady_clock::now();
    auto owner = file_;
    owner += L".lock";
    const auto open_owner = [&] {
        return CreateFileW(owner.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    };
    HANDLE handle = open_owner();
    DWORD failure = handle == INVALID_HANDLE_VALUE ? GetLastError() : 0;
    // A lock file left behind read-only (copied or restored by another tool)
    // refuses CREATE_ALWAYS with access denied although nobody holds it. A
    // holder makes it a sharing violation instead.
    if (failure == ERROR_ACCESS_DENIED) {
        const DWORD attributes = GetFileAttributesW(owner.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_READONLY) &&
            SetFileAttributesW(owner.c_str(), attributes & ~DWORD(FILE_ATTRIBUTE_READONLY))) {
            handle = open_owner();
            failure = handle == INVALID_HANDLE_VALUE ? GetLastError() : 0;
        }
    }
    if (handle != INVALID_HANDLE_VALUE) owner_ = handle;
    // A losing installer cannot append anything. In particular, do not
    // pin a view while the writer may need to truncate a torn segment.
    if (installing_ && !owner_) {
        std::fprintf(stderr, "[install] no exclusive translation cache (Windows error %lu)\n", failure);
        return code_;
    }
    if (installing_) {
        // Retire the completion marker before moving the previous version,
        // copying a seed or saving any checkpoints. Losing installers must
        // leave the winner's marker alone.
        auto receipt = file_;
        receipt += L".installed";
        if (!DeleteFileW(receipt.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
            std::fprintf(stderr, "[install] cannot retire completion receipt\n");
            CloseHandle(owner_);
            owner_ = nullptr;
            return code_;
        }
    }
    // Preserve the old file before a seed copy or the first save replaces
    // it. Only the owner touches this sibling, until the worker joins.
    auto previous = file_;
    previous += L".previous";
    bool upgrade = false;
    if (owner_ && image_fetch_ && precompile_file_.empty()) {
        if (!usable(file_) && std::filesystem::is_regular_file(file_, ec)) {
            std::filesystem::rename(file_, previous, ec);
            upgrade = !ec;
            // Keep the same upgrade hints across an interrupted seed
            // copy or first segment. Only a later guest runs the worker.
            if (installing_ && !ec) install_previous_ = previous;
            if (installing_ && ec) {
                std::fprintf(stderr, "[install] cannot preserve previous translations\n");
                CloseHandle(owner_);
                owner_ = nullptr;
                return code_;
            }
        } else {
            // The previous owner may have exited after the rename, even
            // after writing a new seed or segment. Resume hints only.
            upgrade = std::filesystem::is_regular_file(std::filesystem::symlink_status(previous, ec));
        }
    }
    if (owner_ && !seed_.empty() && usable(seed_) && !usable(file_)) copy_seed();
    const bool loaded = Dynarmic::A64::LoadSharedCode(*code_, file_, kTranslatorIdentity, owner_ != nullptr);
    const auto s = Dynarmic::A64::GetSharedCodeStatistics(*code_);
    char why[96] = "";
    if (failure == ERROR_SHARING_VIOLATION)
        std::snprintf(why, sizeof why, " (in use by another process, which compiles what this one adds)");
    else if (failure)
        std::snprintf(why, sizeof why, " (lock file not writable, Windows error %lu, not saved)", failure);
    std::fprintf(stderr, "[translations] %s: %zu blocks, %.0f MiB%s%s%s, %.1f ms\n", loaded ? "loaded" : "none stored", s.loaded,
                 double(s.code_bytes) / 1048576.0, s.full ? " (full)" : "", s.indexed ? " (indexed)" : "", why,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    if (installing_) return code_;
    leaves_ = failure == ERROR_SHARING_VIOLATION && !more_.empty();
    if (owner_ && image_fetch_ && !mappings_.empty() && !upgrade && precompile_file_.empty()) {
        try {
            Dynarmic::A64::TrackSharedCodeDemand(*code_, kMaxDemand);
            tracking_ = true;
        } catch (const std::bad_alloc&) {} // speculation is optional
    }
    if (owner_) saver_ = std::thread([this] { save_periodically(); });
    else if (leaves_) saver_ = std::thread([this] { leave_periodically(); });
    if (owner_ && !precompile_file_.empty() && fetch_) precompiler_ = std::thread([this] { run_precompile(); });
    if (upgrade) precompiler_ = std::thread([this, previous] { recompile_previous(previous); });
    else if (loaded && owner_ && image_fetch_ && (tracking_ || !record_file_.empty()) && !precompiler_.joinable()) {
        // Only the foreground App keeps this history. A service sharing
        // a much larger file should continue taking its pages on demand.
        precompiler_ = std::thread([this] {
            try {
                if (!use_background_cores()) return;
                prepare_history();
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[translations] preparation stopped: %s\n", error.what());
            }
        });
    }
    return code_;
}

void Translations::recompile_previous(const std::filesystem::path& previous) {
    const auto start = std::chrono::steady_clock::now();
    CodeReader reader(image_fetch_);
    size_t prepared = 0;
    if (use_background_cores()) prepared = Dynarmic::A64::RecompilePrevious(*code_, previous, reader, stop_precompile_);
    std::error_code ec;
    std::filesystem::remove(previous, ec);
    std::fprintf(stderr, "[cold-hints] recompiled %zu blocks, %.0f ms\n", prepared,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

// Locations run by at least two Apps (or the earliest ones, with one App
// recorded), earliest first.
std::vector<uint64_t> shared_locations(const std::filesystem::path& directory, uint64_t low = 0, uint64_t high = 0) {
    struct Seen { uint32_t first_list = 0; uint32_t first = UINT32_MAX; };
    std::unordered_map<uint64_t, Seen> seen;
    size_t lists = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (entry.path().extension() != ".locations") continue;
        const auto locations = read_locations(entry.path());
        ++lists;
        for (size_t i = 0; i < locations.size(); ++i) {
            // For installation, filter before allocating. Bound the union
            // like the image walk, still counting later hits of known keys.
            if (high && (!within(locations[i], low, high) ||
                         (seen.size() >= (3u << 20) && !seen.contains(locations[i])))) continue;
            auto& s = seen[locations[i]];
            if (!s.first_list) s.first_list = uint32_t(lists);
            else if (!high || s.first_list != lists) s.first_list = UINT32_MAX; // shared
            s.first = std::min(s.first, uint32_t(i));
        }
    }
    std::vector<std::pair<uint32_t, uint64_t>> chosen;
    for (const auto& [location, s] : seen)
        if (lists > 1 ? s.first_list == UINT32_MAX : s.first < kEarliestOfOne) chosen.push_back({s.first, location});
    std::sort(chosen.begin(), chosen.end());
    std::vector<uint64_t> out;
    out.reserve(chosen.size());
    for (const auto& [first, location] : chosen) out.push_back(location);
    return out;
}

std::vector<uint64_t> Translations::install_system_locations() const {
    auto system = shared_locations(file_.parent_path() / "system-code", more_low_, more_high_);
    system.resize(std::min(system.size(), kMostRecorded));
    return system;
}

bool Translations::install(const std::vector<uint64_t>& entries, const std::vector<uint64_t>& system,
                           const std::function<bool(uint64_t)>& is_code) {
    if (!installing_ || !owner_ || !code_ || !image_fetch_) {
        std::fprintf(stderr, "[install] no exclusive translation cache\n");
        return false;
    }
    const auto start = std::chrono::steady_clock::now();

    // Emission is serial. Many producers waiting on that lock also
    // scatter the hot code of a function over unrelated pages. Keep
    // just enough independent walks to overlap IR generation with Emit.
    const unsigned workers = std::clamp(std::thread::hardware_concurrency(), 1u, 3u);
    const bool check = std::getenv("IPA_COMPARE_INSTALL") != nullptr;
    std::unordered_set<uint64_t> seen;
    std::mutex visiting;
    std::atomic<size_t> completed{0};
    std::atomic<bool> failed{false};
    auto run = [&](const std::vector<uint64_t>& queue, bool follow) {
        std::atomic<size_t> next{0};
        std::vector<std::future<size_t>> tasks;
        const auto n = std::min<size_t>(workers, queue.size());
        for (size_t i = 0; i < n; ++i) {
            tasks.push_back(std::async(std::launch::async, [&] {
                CodeReader reader(image_fetch_);
                Dynarmic::A64::ImageInstaller installer(*code_);
                std::vector<uint64_t> stack, edges;
                size_t done = 0;
                while (!failed) {
                    if (stack.empty()) {
                        const size_t at = next.fetch_add(16, std::memory_order_relaxed);
                        if (at >= queue.size()) break;
                        for (size_t j = std::min(queue.size(), at + 16); j != at; --j)
                            stack.push_back(queue[j - 1]);
                    }
                    const auto location = stack.back();
                    stack.pop_back();
                    if (follow) {
                        // Claim at visit time. Even a queued function entry
                        // may belong next to the caller we just emitted.
                        if (!is_code(location & kPcMask)) continue;
                        std::lock_guard lock(visiting);
                        if (seen.size() >= (3u << 20)) break;
                        if (!seen.insert(location).second) continue;
                    }
                    edges.clear();
                    if (!installer.Precompile(location, reader, edges)) continue;
                    if (follow) stack.insert(stack.end(), edges.rbegin(), edges.rend());
                    ++done;
                    // Bound saved segments and keep a usable prefix on
                    // cancellation. Save serializes snapshots separately.
                    if ((completed.fetch_add(1, std::memory_order_relaxed) + 1) % 32768 == 0 &&
                        !Dynarmic::A64::SaveSharedCode(*code_, file_, kTranslatorIdentity)) failed = true;
                }
                return done;
            }));
        }
        size_t accepted = 0;
        for (auto& task : tasks) accepted += task.get();
        return accepted;
    };
    const auto prepared = run(system, false);
    const auto images = run(entries, true);
    if (failed || !Dynarmic::A64::SaveSharedCode(*code_, file_, kTranslatorIdentity, true)) return false;
    // The file is as the first launch will find it, and still in memory.
    write_index();
    const auto s = Dynarmic::A64::GetSharedCodeStatistics(*code_);
    std::fprintf(stderr, "[install] workers<=%u candidates=%zu images=%zu/%zu system=%zu/%zu new=%zu elapsed=%.0f ms\n",
                 workers, entries.size(), images, seen.size(), prepared, system.size(), s.translated,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    if (check) {
        if (!Dynarmic::A64::CompareDemandCode(*code_)) return false;
        std::fprintf(stderr, "[install] demand identical: %zu blocks\n", s.translated);
    }
    if (images && !install_previous_.empty()) {
        // A finished installation replaces the previous version as before.
        // Do not start an extra upgrade pass on the next launch.
        std::error_code ec;
        std::filesystem::remove(install_previous_, ec);
    }
    return images != 0;
}

void Translations::run_precompile() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    const auto locations = shared_locations(precompile_file_);
    if (locations.empty()) return;
    const auto start = std::chrono::steady_clock::now();
    CodeReader reader(fetch_);
    size_t compiled = 0;
    for (const uint64_t location : locations) {
        if (stop_precompile_.load(std::memory_order_relaxed)) break;
        compiled += Dynarmic::A64::PrecompileSharedCode(*code_, location, reader);
    }
    std::fprintf(stderr, "[translations] precompiled %zu of %zu recorded system blocks, %.0f ms\n", compiled, locations.size(),
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
}

static bool save_locations(const std::filesystem::path& file, const std::vector<uint64_t>& known, bool checked) {
    // Another runner may record at the same time: each writes a whole file
    // under its own name and renames it into place.
    auto partial = file;
    // Only the exclusive owner can write a timeline. Reuse one staging
    // file even if successive owners are killed in the middle of writing.
    if (file.extension() == ".timeline" || file.extension() == ".installed") partial += ".tmp";
    else partial += "." + std::to_string(GetCurrentProcessId()) + ".tmp";
    std::error_code made;
    std::filesystem::create_directories(file.parent_path(), made);
    if (made) return false;
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        if (checked) {
            const auto digest = sha256({reinterpret_cast<const uint8_t*>(known.data()), known.size() * 8});
            out.write(reinterpret_cast<const char*>(digest.data()), digest.size());
        }
        out.write(reinterpret_cast<const char*>(known.data()), std::streamsize(known.size() * 8));
        out.close();
        if (!out) {
            std::filesystem::remove(partial, made);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(partial, file, ec);
    if (!ec) return true;
    std::filesystem::remove(partial, ec);
    return false;
}

void Translations::prepare_history() {
    auto begin = std::chrono::steady_clock::now();
    History history;
    if (tracking_) {
        ImageKey main;
        {
            std::lock_guard lock(mutex_);
            main = mappings_.front()->key;
        }
        history = read_history(std::filesystem::path(file_).replace_extension(".timeline"), main);
    }
    // Merge sorted streams by first-use time. Check for new dyld mappings
    // between batches. A late image can get ahead of a later page of main.
    struct Stream {
        const Mapping* range;
        const std::vector<uint64_t>* entries;
        size_t at = 0;
        uint64_t time() const { return when((*entries)[at]); }
        bool operator<(const Stream& other) const { return time() > other.time(); }
    };
    std::priority_queue<Stream> ready;
    Mapping system;
    system.key.back() = more_high_ - more_low_;
    system.base = more_low_;
    std::vector<uint64_t> legacy;
    if (!record_file_.empty()) {
        // A partial first timeline can miss everything that the previous
        // system-only list prelinked. Retain that list as a fallback
        // after timed entries. Ready blocks need just a directory probe.
        legacy = read_locations(record_file_ / file_.stem().concat(".locations"));
        std::erase_if(legacy, [&](uint64_t loc) { return !within(loc, record_low_, record_high_); });
        for (auto& loc : legacy) loc = (loc - system.base) | kTimeMask;
        if (!legacy.empty()) ready.push({&system, &legacy});
    }
    if (const auto it = history.find(system.key); it != history.end()) ready.push({&system, &it->second});
    size_t next = 0, total = 0, blocks = 0, links = 0;
    std::vector<uint64_t> batch;
    bool limited = false;
    while (!stop_precompile_) {
        {
            std::unique_lock lock(mutex_);
            while (next < mappings_.size()) {
                const auto* range = mappings_[next++].get();
                if (const auto it = history.find(range->key); it != history.end())
                    ready.push({range, &it->second});
            }
        }
        if (limited || ready.empty()) {
            if (total) {
                std::fprintf(stderr, "[translations] prepared %zu of %zu recorded blocks, %zu links, %.0f ms (%s)\n",
                             blocks, total, links,
                             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count(),
                             file_.stem().string().c_str());
                total = blocks = links = 0;
            }
            if (limited || !tracking_ || history.empty()) return;
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&] { return stop_ || next < mappings_.size(); });
            begin = std::chrono::steady_clock::now();
            continue;
        }
        auto stream = ready.top();
        ready.pop();
        const auto* range = stream.range;
        if (!range->live) continue;
        batch.clear();
        do {
            batch.push_back(range->base + ((*stream.entries)[stream.at++] & ~kTimeMask));
        } while (batch.size() < 4096 && stream.at < stream.entries->size() &&
                 (ready.empty() || stream.time() <= ready.top().time()));
        if (stream.at < stream.entries->size()) ready.push(stream);
        const Fetch checked = [&](uint64_t pc, uint32_t* words, size_t count) {
            const uint64_t off = pc - range->base;
            return range->live && off < range->key.back() && count <= (range->key.back() - off) / 4 &&
                   (range->fetch ? range->fetch : image_fetch_)(pc, words, count) && range->live;
        };
        CodeReader reader(checked);
        const auto prepared = Dynarmic::A64::PrepareStoredCode(*code_, batch, reader, stop_precompile_);
        total += batch.size();
        blocks += prepared.blocks;
        links += prepared.links;
        limited = prepared.limited;
    }
}

void Translations::save_history() {
    // After stop_workers(). Keep unmapped images for a future launch,
    // never attribute a retired block to a new tenant of its address.
    const auto file = std::filesystem::path(file_).replace_extension(".timeline");
    const auto& main = mappings_.front()->key;
    // finish() stops cache workers, but another guest can still invalidate
    // a mapping and compile its replacement. Snapshot blocks first: no new
    // mapping can be registered after stop_, and live only goes to false.
    auto demand = Dynarmic::A64::SharedCodeDemand(*code_);
    std::map<uint64_t, ImageKey> active;
    active[more_low_].back() = more_high_ - more_low_;
    for (const auto& range : mappings_)
        if (range->live) active[range->base] = range->key;
    History added;
    for (const auto& event : demand) {
        const uint64_t pc = event.location & kPcMask;
        auto it = active.upper_bound(pc);
        if (it == active.begin()) continue;
        const auto& [base, key] = *--it;
        if (!within(event.location, base, base + key.back())) continue;
        const auto time = std::min<uint64_t>(uint64_t(event.elapsed_ms) << 32, kTimeMask);
        added[key].push_back((event.location - base) | time);
    }
    if (added.empty()) return;
    decltype(demand){}.swap(demand);
    std::map<ImageKey, size_t> copies;
    for (const auto& [base, key] : active) ++copies[key];
    auto history = read_history(file, main);
    bool changed = false;
    for (auto& [key, events] : added) {
        // Different PCs can denote the same offset of two live copies.
        // The events are in time order, so retain the first for each mode.
        if (copies[key] > 1) {
            std::unordered_set<uint64_t> seen;
            std::erase_if(events, [&](uint64_t entry) { return !seen.insert(entry & ~kTimeMask).second; });
        }
        auto& old = history[key];
        if (old.empty()) {
            old = std::move(events);
            changed = true;
            continue;
        }
        // A miss that occurs earlier this time moves up. Prelinked hits
        // can bypass the host entirely and retain their previous time.
        // finish() runs on the exiting thread. Index the bounded log with
        // one allocation instead of a node allocation per demand. At most
        // half full; a consumed event keeps its slot occupied so collisions
        // still probe past it. UINT64_MAX cannot be a valid aligned entry.
        const size_t capacity = std::bit_ceil(events.size() * 2);
        const unsigned shift = 64 - std::countr_zero(capacity);
        std::vector<uint32_t> fresh(capacity);
        const auto slot = [&](uint64_t entry) {
            const uint64_t key = entry & ~kTimeMask;
            size_t i = (key * 0x9e3779b97f4a7c15ULL) >> shift;
            while (fresh[i] && (events[fresh[i] - 1] & ~kTimeMask) != key)
                i = (i + 1) & (capacity - 1);
            return i;
        };
        for (size_t i = 0; i < events.size(); ++i)
            fresh[slot(events[i])] = uint32_t(i + 1);
        std::erase_if(old, [&](uint64_t entry) {
            const auto index = fresh[slot(entry)];
            if (!index) return false;
            auto& event = events[index - 1];
            if (earlier(event, entry)) return true;
            event = UINT64_MAX;
            return false;
        });
        std::erase(events, UINT64_MAX);
        if (events.empty()) continue;
        changed = true;
        const auto split = old.size();
        old.insert(old.end(), events.begin(), events.end());
        std::inplace_merge(old.begin(), old.begin() + split, old.end(), earlier);
    }
    if (!changed) return;
    // An updated framework has a new key. At capacity, old unloaded
    // versions must not permanently crowd out this run's live mappings.
    // Preserve all inactive sections when the whole profile still fits.
    size_t total = 0;
    for (const auto& [key, entries] : history) total += entries.size();
    if (total > kMaxDemand || history.size() > kMaxMappings + 1) {
        std::erase_if(history, [&](const auto& section) { return !copies.contains(section.first); });
        total = 0;
        for (const auto& [key, entries] : history) total += entries.size();
    }
    std::vector<uint64_t> times;
    if (total > kMaxDemand) {
        times.reserve(total);
        for (const auto& [key, entries] : history)
            for (auto entry : entries) times.push_back(when(entry));
    }
    uint64_t cutoff = kTimeMask;
    size_t ties = kMaxDemand;
    if (times.size() > kMaxDemand) {
        std::nth_element(times.begin(), times.begin() + kMaxDemand, times.end());
        cutoff = times[kMaxDemand];
        ties -= std::count_if(times.begin(), times.end(), [&](auto time) { return time < cutoff; });
    }
    std::vector<uint64_t> out{kTimeline};
    out.reserve(1 + main.size() + history.size() * (main.size() + 1) + std::min(total, kMaxDemand));
    out.insert(out.end(), main.begin(), main.end());
    size_t sections = 0;
    for (const auto& [key, entries] : history) {
        size_t n = 0;
        for (auto entry : entries) {
            if (when(entry) > cutoff || (when(entry) == cutoff && !ties)) break;
            if (when(entry) == cutoff) --ties;
            ++n;
        }
        if (!n || sections >= kMaxMappings + 1) continue;
        out.insert(out.end(), key.begin(), key.end());
        out.push_back(n);
        out.insert(out.end(), entries.begin(), entries.begin() + n);
        ++sections;
    }
    save_locations(file, out, true);
}

void Translations::record() {
    const auto file = record_file_ / file_.stem().concat(".locations");
    auto known = read_locations(file);
    const size_t before = known.size();
    std::unordered_set<uint64_t> seen(known.begin(), known.end());
    for (const uint64_t location : Dynarmic::A64::UsedSharedCodeLocations(*code_, record_low_, record_high_)) {
        if (known.size() >= kMostRecorded) break;
        if (seen.insert(location).second) known.push_back(location);
    }
    if (known.size() != before) save_locations(file, known, false);
}

// A scheduling hint, never permission to run a block. The owner publishes
// only after the last successful Save. Ordinary runs append to this prefix.
// Load still checks Layout and every segment, and Verify checks guest bytes.
bool Translations::install_receipt(const std::filesystem::path& file, const std::vector<std::filesystem::path>& inputs,
                                   bool strict, bool shim, bool publish) {
    auto receipt = file;
    receipt += L".installed";
    // Readers must not prevent the owner from renaming or truncating.
    constexpr auto share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    struct Reader {
        HANDLE h;
        ~Reader() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
        bool read(uint64_t offset, void* dest, DWORD count) const {
            LARGE_INTEGER pos;
            pos.QuadPart = offset;
            DWORD got;
            return SetFilePointerEx(h, pos, nullptr, FILE_BEGIN) && ReadFile(h, dest, count, &got, nullptr) && got == count;
        }
    };
    std::vector<uint64_t> saved;
    if (!publish) {
        Reader marker{CreateFileW(receipt.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        LARGE_INTEGER bytes;
        std::array<uint8_t, 32> digest;
        if (marker.h == INVALID_HANDLE_VALUE || !GetFileSizeEx(marker.h, &bytes) ||
            bytes.QuadPart < 40 || bytes.QuadPart > 32 + 4096 * 8 || bytes.QuadPart % 8) return false;
        saved.resize(size_t(bytes.QuadPart - 32) / 8);
        if (!marker.read(0, digest.data(), 32) || !marker.read(32, saved.data(), DWORD(saved.size() * 8)) ||
            sha256({reinterpret_cast<const uint8_t*>(saved.data()), saved.size() * 8}) != digest) return false;
    }
    Reader in{CreateFileW(file.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    BY_HANDLE_FILE_INFORMATION id{};
    if (in.h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(in.h, &id)) return false;
    const uint64_t size = (uint64_t(id.nFileSizeHigh) << 32) | id.nFileSizeLow;
    const auto prefix = publish ? size : saved.front();
    if (prefix < 144 || prefix > size) return false;
    std::vector<uint64_t> key{prefix, 2, strict, shim, std::getenv("IPA_TRACE_DISPATCH") != nullptr,
                              id.dwVolumeSerialNumber, id.nFileIndexHigh, id.nFileIndexLow};
    int regs[4];
    __cpuidex(regs, 1, 0);
    key.push_back(uint32_t(regs[2]));
    key.push_back(uint32_t(regs[3]));
    __cpuidex(regs, 7, 0);
    for (int reg : regs) key.push_back(uint32_t(reg));
    // Format 07 (a64_interface.cpp). Observe every segment boundary,
    // including normal appends, without mapping or hashing the payload.
    // Remember checksums only for the installed prefix.
    uint64_t head[4], tail[8];
    if (!in.read(0, head, sizeof head) || head[0] != 0x3730434854414e49ull || head[1] != kTranslatorIdentity ||
        !in.read(prefix - sizeof tail, tail, sizeof tail)) return false;
    key.insert(key.end(), std::begin(head), std::end(head));
    key.insert(key.end(), std::begin(tail), std::end(tail));
    uint64_t at = sizeof head;
    for (unsigned n = 0; at < size; ++n) {
        uint64_t s[14];
        if (n >= 4096 || size - at < sizeof s || !in.read(at, s, sizeof s) ||
            s[0] != 0x3130474553435049ull || !s[11]) return false;
        const auto end = at < prefix ? prefix : size;
        if (end - at < sizeof s) return false;
        at += sizeof s;
        auto skip = [&](uint64_t count, unsigned bytes) {
            if (count > (end - at) / bytes) return false;
            at += count * bytes;
            return true;
        };
        if (!skip(s[3], 1) || !skip(s[5], 1) || !skip(s[7], 16) || !skip(s[10], 8) ||
            !skip(s[11], 56) || !skip(s[12], 16) || !skip(s[13], 16)) return false;
        if (at <= prefix) key.push_back(s[1]);
    }
    for (const auto& path : inputs) {
        const auto h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION info{};
        const auto ok = GetFileInformationByHandle(h, &info);
        CloseHandle(h);
        if (!ok) return false;
        key.insert(key.end(), {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow,
                               info.nFileSizeHigh, info.nFileSizeLow, info.ftLastWriteTime.dwHighDateTime,
                               info.ftLastWriteTime.dwLowDateTime});
    }
    if (key.size() > 4096) return false;
    return publish ? save_locations(receipt, key, true) : key == saved;
}

struct Translations::Image {
    uint64_t base, size;
    std::shared_ptr<const uint8_t> source;
    Fetch fetch;
    std::atomic<bool> live{true};
    std::filesystem::path file;
    std::vector<uint64_t> known;
};

void Translations::mapped_image(uint64_t start, uint64_t size, std::shared_ptr<const uint8_t> bytes, Fetch fetch) {
    static const bool enabled = [] {
        const char* opt = std::getenv("IPA_PRECOMPILE_IMAGES");
        return opt && !std::strcmp(opt,"1");
    }();
    if (!enabled || !bytes || !size || (size & 3) || (start & 3) || start > kPcMask || size > kPcMask - start) return;
    std::lock_guard lock(mutex_);
    if (stop_ || !owner_ || !code_ || images_.size() >= kImageCount || size > kImageBytes - image_bytes_) return;
    auto image = std::make_shared<Image>();
    image->base = start;
    image->size = size;
    image->source = std::move(bytes);
    image->fetch = std::move(fetch);
    if (!image_worker_.joinable()) image_worker_ = std::thread([this] { prepare_images(); });
    images_.push_back(std::move(image));
    image_bytes_ += size;
    wake_.notify_all();
}

void Translations::prepare_images() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    size_t next = 0, budget = kImageLocations;
    for (;;) {
        std::shared_ptr<Image> image;
        {
            std::unique_lock lock(mutex_);
            wake_.wait(lock, [&]{ return stop_ || next < images_.size(); });
            if (stop_) return;
            image = images_[next++];
        }
        if (!image->live) continue;
        const auto begin = std::chrono::steady_clock::now();
        const auto digest = sha256({image->source.get(), size_t(image->size)});
        std::string name;
        for (uint8_t byte : digest) {
            constexpr char hex[] = "0123456789abcdef";
            name += hex[byte >> 4];
            name += hex[byte & 15];
        }
        image->file = file_.parent_path() / "image-code" / file_.stem() / (name + ".offsets");
        image->known = image_offsets(image->file, image->size);
        // Do not substitute source bytes for guest reads. A mapping may
        // have been replaced or lost execute permission since mmap. Also
        // decline any block whose fetch would cross this image's boundary.
        const Fetch checked = [&](uint64_t pc, uint32_t* words, size_t count) {
            const auto offset = pc - image->base;
            return image->live && !stop_precompile_ && offset < image->size &&
                   count <= (image->size - offset) / sizeof(*words) &&
                   image->fetch(pc, words, count) &&
                   !std::memcmp(words, image->source.get() + offset, count * sizeof(*words));
        };
        CodeReader reader(checked);
        size_t prepared = 0;
        for (const auto relative : image->known) {
            if (stop_precompile_ || !image->live || !budget) break;
            if (Dynarmic::A64::PrecompileSharedCode(*code_, relative + image->base, reader)) {
                ++prepared;
                --budget;
            }
        }
        image->source.reset();
        image->fetch = {};
        std::fprintf(stderr, "[image-code] base=%#llx bytes=%llu hints=%zu prepared=%zu live=%d elapsed_us=%lld\n",
            (unsigned long long)image->base, (unsigned long long)image->size, image->known.size(), prepared,
            int(image->live.load()), (long long)std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - begin).count());
    }
}

void Translations::record_images() {
    // Only at shutdown, after the worker has joined. A single walk of the
    // translation directory accounts for all still-live image mappings.
    std::vector<Image*> active;
    for (const auto& image : images_)
        if (image->live && !image->file.empty()) active.push_back(image.get());
    if (active.empty()) return;
    std::sort(active.begin(), active.end(), [](const auto* a, const auto* b) { return a->base < b->base; });
    std::vector<std::unordered_set<uint64_t>> seen;
    std::vector<size_t> stored;
    for (auto* image : active) {
        seen.emplace_back(image->known.begin(), image->known.end());
        stored.push_back(image->known.size());
    }
    const auto last = active.back();
    const auto locations = Dynarmic::A64::UsedSharedCodeLocations(*code_, active.front()->base, last->base + last->size);
    for (uint64_t loc : locations) {
        if ((loc & ~(kPcMask | kFpcrMask)) || (loc & 3)) continue;
        const uint64_t pc = loc & kPcMask;
        auto it = std::upper_bound(active.begin(), active.end(), pc,
            [](uint64_t address, const Image* image) { return address < image->base; });
        if (it == active.begin()) continue;
        auto* image = *--it;
        if (pc - image->base >= image->size || image->known.size() >= kImageLocations) continue;
        if (seen[it - active.begin()].insert(loc - image->base).second)
            image->known.push_back(loc - image->base);
    }
    for (size_t i = 0; i < active.size(); ++i) {
        const auto* image = active[i];
        if (!image->live || image->known.size() == stored[i]) continue; // nothing new to write
        save_locations(image->file, image->known, true);
    }
}

void Translations::copy_seed() {
    // The seed's owner may be appending to it: share it, and leave a cut
    // final segment to LoadSharedCode, which stops at the first bad checksum.
    const HANDLE in = CreateFileW(seed_.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (in == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    std::vector<char> bytes;
    if (GetFileSizeEx(in, &size) && size.QuadPart > 0 && uint64_t(size.QuadPart) <= kLargestSeed) {
        bytes.resize(size_t(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(in, bytes.data(), DWORD(bytes.size()), &read, nullptr)) read = 0;
        bytes.resize(read);
    }
    CloseHandle(in);
    if (bytes.empty()) return;
    const HANDLE out = CreateFileW(file_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const bool ok = WriteFile(out, bytes.data(), DWORD(bytes.size()), &written, nullptr) && written == bytes.size();
    CloseHandle(out);
    std::error_code ec;
    if (!ok) { std::filesystem::remove(file_, ec); return; }
    std::fprintf(stderr, "[translations] new file starts from %s (%.0f MiB)\n", seed_.filename().string().c_str(),
                 double(bytes.size()) / 1048576.0);
}

// A process that does not write the file: what it ran since the last time goes
// into a list of its own. Lists survive a runner that is ended by force.
void Translations::leave() {
    if (Dynarmic::A64::GetSharedCodeStatistics(*code_).full) return; // nobody can add it
    std::error_code ec;
    size_t waiting = 0;
    for (const auto& entry : std::filesystem::directory_iterator(more_, ec)) waiting += entry.path().extension() == ".locations";
    if (waiting >= kMostLists) return;
    auto ran = Dynarmic::A64::UsedSharedCodeLocations(*code_, more_low_, more_high_);
    std::erase_if(ran, [&](uint64_t location) { return !within(location, more_low_, more_high_); });
    std::sort(ran.begin(), ran.end());
    std::vector<uint64_t> more;
    std::set_difference(ran.begin(), ran.end(), left_.begin(), left_.end(), std::back_inserter(more));
    if (more.size() > kMostRecorded) more.resize(kMostRecorded);
    if (more.empty()) return;
    static std::atomic<unsigned> number{0};
    const auto name = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()) + "-" + std::to_string(++number);
    if (!save_locations(more_ / (name + ".locations"), more, true)) return;
    const auto old = std::ptrdiff_t(left_.size());
    left_.insert(left_.end(), more.begin(), more.end());
    std::inplace_merge(left_.begin(), left_.begin() + old, left_.end());
}

void Translations::leave_periodically() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    size_t seen = 0;
    std::unique_lock lock(mutex_);
    while (!wake_.wait_for(lock, std::chrono::seconds(3), [&] { return stop_; })) {
        const auto translated = Dynarmic::A64::GetSharedCodeStatistics(*code_).translated;
        if (translated < seen + std::max<size_t>(256, seen / 8)) continue; // each time looks at every block
        seen = translated;
        lock.unlock();
        leave();
        lock.lock();
    }
}

// The process that writes the file: compiles what others left, saves it, and
// only then removes their lists. True when it saved. A long list is saved in
// parts, for processes that start meanwhile and in case the runner is ended.
bool Translations::take_left() {
    std::error_code ec;
    if (more_.empty() || !fetch_ || !std::filesystem::is_directory(more_, ec)) return false;
    std::vector<std::filesystem::path> lists;
    for (const auto& entry : std::filesystem::directory_iterator(more_, ec)) {
        if (entry.path().extension() == ".locations") lists.push_back(entry.path());
        // Of a runner that was ended while it wrote.
        else if (const auto written = entry.last_write_time(ec); !ec && std::filesystem::file_time_type::clock::now() - written > std::chrono::minutes(1))
            std::filesystem::remove(entry.path(), ec);
    }
    if (lists.empty()) return false;
    if (Dynarmic::A64::GetSharedCodeStatistics(*code_).full) {
        for (const auto& list : lists) std::filesystem::remove(list, ec);
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    CodeReader reader(fetch_);
    size_t compiled = 0, locations = 0, done = 0;
    for (; done < lists.size() && !stop_precompile_; ++done) {
        const auto list = checked_locations(lists[done], kMostRecorded);
        for (const uint64_t location : list) {
            if (stop_precompile_) break;
            ++locations;
            if (!within(location, more_low_, more_high_) || !Dynarmic::A64::PrecompileSharedCode(*code_, location, reader)) continue;
            // Guest threads of this process wait for the same lock when they compile.
            if (++compiled % 64 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (compiled % 16384 == 0) Dynarmic::A64::SaveSharedCode(*code_, file_, kTranslatorIdentity);
        }
        if (stop_precompile_) break; // the rest of this list in the next launch
    }
    if (!done || !Dynarmic::A64::SaveSharedCode(*code_, file_, kTranslatorIdentity)) return false;
    for (size_t i = 0; i < done; ++i) std::filesystem::remove(lists[i], ec);
    std::fprintf(stderr, "[translations] %s: compiled %zu of %zu blocks that %zu other processes ran, %.0f ms\n",
                 file_.stem().string().c_str(), compiled, locations, done,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    return true;
}

void Translations::save_periodically() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    size_t saved = 0, quiet = 0;
    std::unique_lock lock(mutex_);
    while (!wake_.wait_for(lock, std::chrono::seconds(3), [&] { return stop_; })) {
        const auto translated = Dynarmic::A64::GetSharedCodeStatistics(*code_).translated;
        const bool save = translated >= saved + std::max<size_t>(256, saved / 8);
        lock.unlock();
        // Its own blocks first: what others left can take seconds.
        if (save) Dynarmic::A64::SaveSharedCode(*code_, file_, kTranslatorIdentity);
        const bool took = take_left();
        lock.lock();
        if (took) saved = Dynarmic::A64::GetSharedCodeStatistics(*code_).translated;
        else if (save) saved = translated;
        // Not while the App starts or loads much new code, and one process of
        // the runner at a time. Nothing waits for this but the next save.
        if (save || took || ++quiet < 4) continue;
        lock.unlock();
        write_index();
        lock.lock();
    }
}

void Translations::write_index() {
    static std::mutex one;
    std::unique_lock lock(one, std::try_to_lock);
    if (!lock) return;
    const int before = GetThreadPriority(GetCurrentThread());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    try {
        Dynarmic::A64::IndexSharedCode(*code_, file_, kTranslatorIdentity, stop_precompile_);
    } catch (const std::bad_alloc&) {} // the next launch reads the whole file again
    SetThreadPriority(GetCurrentThread(), before);
}

void Translations::invalidate(uint64_t start, uint64_t size) {
    std::shared_ptr<Dynarmic::A64::SharedCode> code;
    {
        std::lock_guard lock(mutex_);
        for (const auto& range : mappings_)
            if (size && start < range->base + range->key.back() &&
                (start >= range->base || range->base - start < size))
                range->live = false;
        for (const auto& image : images_)
            if (size && start < image->base + image->size &&
                (start >= image->base || image->base - start < size))
                image->live = false;
        code = code_;
    }
    if (code) Dynarmic::A64::InvalidateSharedCode(*code, start, size);
}

Translations::Activity Translations::activity() {
    std::shared_ptr<Dynarmic::A64::SharedCode> code;
    {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock || !code_) return {};
        code = code_; // release() can run while the window is still open
    }
    const auto s = Dynarmic::A64::GetSharedCodeStatistics(*code);
    return {s.translated, s.reused};
}

void Translations::stop_workers() {
    {
        std::lock_guard lock(mutex_);
        stop_precompile_ = true;
        stop_ = true;
        wake_.notify_all();
    }
    if (precompiler_.joinable()) precompiler_.join();
    if (image_worker_.joinable()) image_worker_.join();
    if (saver_.joinable()) saver_.join();
}

void Translations::finish() {
    stop_workers();
    if (!code_) return;
    if (leaves_ && Dynarmic::A64::GetSharedCodeStatistics(*code_).translated) leave();
    if (owner_ && !record_file_.empty()) record();
    if (owner_) {
        if (tracking_) {
            try {
                save_history();
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[translations] history not saved: %s\n", error.what());
            }
        }
        record_images();
        Dynarmic::A64::SaveSharedCode(*code_, file_, kTranslatorIdentity);
        CloseHandle(owner_);
        owner_ = nullptr;
    }
    const auto s = Dynarmic::A64::GetSharedCodeStatistics(*code_);
    if (!file_.empty())
        std::fprintf(stderr, "[translations] %zu compiled, %zu of %zu stored blocks used, %zu outdated, %.0f MiB, %.0f MiB of the stored code taken; "
                     "translate %.0f ms, lock wait %.0f ms, emit %.0f ms, verify %.0f ms (%s)\n", s.translated,
                     s.reused, s.loaded, s.rejected, double(s.code_bytes) / 1048576.0, double(s.stored_bytes_copied) / 1048576.0, s.translate_ns / 1e6,
                     s.lock_wait_ns / 1e6, s.emit_ns / 1e6, s.verify_ns / 1e6, file_.stem().string().c_str());
}

void Translations::release() {
    std::lock_guard lock(mutex_);
    images_.clear();
    mappings_.clear();
    code_.reset();
}

Translations::~Translations() {
    stop_workers();
    if (owner_) CloseHandle(owner_);
}
} // namespace ipa
