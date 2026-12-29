// Translated guest code of one process: shared by its threads and, for installed
// apps, kept between launches (see native/dynarmic_ext/ipa_shared_code.h).
#pragma once
#include <array>
#include <condition_variable>
#include <cstdint>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace Dynarmic::A64 {
struct UserConfig;
class SharedCode;
}

namespace ipa {
class Translations {
public:
    ~Translations();
    using Fetch = std::function<bool(uint64_t address, uint32_t* words, size_t count)>;
    // Set before the first guest thread starts. Empty: nothing is kept.
    //
    // One process writes the file. Others with the same file at the same time
    // (the WebContent processes of an App, a daemon of a second App) load it,
    // and leave the entry locations of the code in [low, high), the shared
    // cache, that they ran in the directory "more/<name>" beside it. The writer
    // compiles from there what its file does not have, also in the next launch.
    // Blocks themselves cannot be merged: their code and records are numbered
    // on from those before them in one file. `fetch` reads guest instruction words.
    void keep_in(const std::filesystem::path& file, uint64_t low, uint64_t high, Fetch fetch) {
        file_ = file;
        more_ = file.parent_path() / "more" / file.stem();
        more_low_ = low;
        more_high_ = high;
        fetch_ = std::move(fetch);
    }
    // A process with no file of its own yet starts from a copy of this one.
    // Every stored block is checked against guest memory before it runs, so
    // blocks of other code are only skipped (system libraries mostly match).
    void seed_from(const std::filesystem::path& file) { seed_ = file; }
    // An App: at exit, the entry locations of system code it ran (guest PCs in
    // [low, high), the shared cache) are added to a file in `directory` named
    // after its own (keep_in).
    void record_used(const std::filesystem::path& directory, uint64_t low, uint64_t high) {
        record_file_ = directory;
        record_low_ = low;
        record_high_ = high;
    }
    // The scene host: compiles on otherwise idle cores the system code that
    // Apps recorded in `directory` (what two or more of them ran). Its file
    // seeds every App's first launch (seed_from).
    void precompile(const std::filesystem::path& directory) { precompile_file_ = directory; }
    // Foreground App only. Old records predict entry points, never host code.
    void recompile_on_upgrade(Fetch fetch) { image_fetch_ = std::move(fetch); }
    // Main executable ranges before get(), then bundle mappings as dyld
    // installs them. The key never includes a guest load address.
    void track_image(uint64_t start, uint64_t size, const std::array<uint8_t, 20>& image_id,
                     uint64_t file_offset, Fetch fetch = {});
    std::shared_ptr<Dynarmic::A64::SharedCode> get(const Dynarmic::A64::UserConfig& config);
    // An immutable part of the bundle is now executable in the guest.
    // Offsets only predict work. The guest addresses and instructions are
    // read anew and the usual invalidation rules apply.
    void mapped_image(uint64_t start, uint64_t size, std::shared_ptr<const uint8_t> bytes, Fetch fetch);
    // Guest code in this range is being replaced, unmapped or made writable.
    void invalidate(uint64_t start, uint64_t size);
    // Cumulative counts for the launch window, including work before the scene opened.
    struct Activity { size_t compiled = 0, reused = 0; };
    Activity activity();
    // Installation is exclusive. No periodic saving, history recording,
    // upgrade or page preparation worker competes with these workers.
    void begin_install() { installing_ = true; }
    bool owns_install_cache() const { return installing_ && owner_; }
    static bool install_receipt(const std::filesystem::path& file, const std::vector<std::filesystem::path>& inputs,
                                bool strict, bool shim, bool publish);
    std::vector<uint64_t> install_system_locations() const;
    bool install(const std::vector<uint64_t>& entries, const std::vector<uint64_t>& system,
                 const std::function<bool(uint64_t)>& is_code);
    void finish(); // writes what is new and reports reuse
    void release(); // after finish(): the code itself goes with the last thread that ran it

private:
    void save_periodically();
    void write_index();
    void leave_periodically();
    void leave();
    bool take_left();
    void stop_workers();
    void run_precompile();
    void recompile_previous(const std::filesystem::path& previous);
    void record();
    void prepare_history();
    void save_history();
    struct Mapping;
    std::vector<std::shared_ptr<Mapping>> mappings_;
    bool tracking_ = false;
    struct Image;
    void prepare_images();
    void record_images();
    std::thread image_worker_;
    std::vector<std::shared_ptr<Image>> images_;
    uint64_t image_bytes_ = 0;
    std::filesystem::path record_file_, precompile_file_;
    uint64_t record_low_ = 0, record_high_ = 0;
    Fetch fetch_, image_fetch_;
    std::thread precompiler_;
    std::atomic<bool> stop_precompile_{false};
    std::mutex mutex_;
    std::shared_ptr<Dynarmic::A64::SharedCode> code_;
    std::filesystem::path file_, seed_, more_, install_previous_;
    uint64_t more_low_ = 0, more_high_ = 0;
    std::vector<uint64_t> left_; // sorted: what leave() has written
    bool leaves_ = false;        // another process writes file_
    void copy_seed();
    void* owner_ = nullptr; // exclusive handle: one writer per file
    std::thread saver_;
    std::condition_variable wake_;
    bool stop_ = false, installing_ = false;
};
} // namespace ipa
