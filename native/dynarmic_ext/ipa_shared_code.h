// ipa-runner: translated code shared by every guest thread of one process and
// kept on disk between launches. Installed into dynarmic's
// interface/A64 directory by scripts/patch_dynarmic.py.
//
// Emitted blocks hold no pointer to a particular Jit: everything thread
// specific is reached through the JitState register (r15). A block is compiled
// once, by whichever thread needs it first.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace Dynarmic::A64 {

struct UserConfig;
struct UserCallbacks;
class SharedCode;

/// `conf` supplies the code generation options and the translation buffer size.
/// Its callbacks, processor_id and TPIDR pointers are not used: each Jit
/// constructed with UserConfig::shared_code brings its own.
std::shared_ptr<SharedCode> CreateSharedCode(const UserConfig& conf);

/// The guest code in [start, start + length) is being replaced or removed.
/// Blocks already running on other threads finish; later entries look the
/// address up again.
void InvalidateSharedCode(SharedCode& code, std::uint64_t start, std::uint64_t length);

struct SharedCodeStatistics {
    std::size_t translated = 0;  // blocks compiled by this process
    std::size_t loaded = 0;      // blocks read from the file
    std::size_t reused = 0;      // loaded blocks whose guest code matched when first entered
    std::size_t rejected = 0;    // loaded blocks whose guest code differed
    std::size_t code_bytes = 0;
    // Summed over all threads: IR translation and passes, waiting for the
    // emission lock, x64 emission, checking loaded blocks against guest code.
    std::uint64_t translate_ns = 0, lock_wait_ns = 0, emit_ns = 0, verify_ns = 0;
    std::size_t stored_bytes_copied = 0; // code of loaded blocks that this process took out of the file
    bool full = false; // the file has as many blocks as a launch loads: SaveSharedCode has nothing to add
    std::size_t indexed = 0; // of the loaded blocks, those that the launch did not read (IndexSharedCode)
};
SharedCodeStatistics GetSharedCodeStatistics(const SharedCode& code);

/// The most blocks that LoadSharedCode takes from a file. Only tests change it.
inline constexpr std::size_t shared_code_most_loaded = std::size_t(7) << 19;
inline std::size_t shared_code_load_limit = shared_code_most_loaded;

/// Reads translations written by SaveSharedCode. `identity` must identify the
/// translator: its sources, options and compiler, not the host executable. A loaded block is entered only after its guest
/// instructions were compared with the current guest memory. Call before any
/// Jit runs. `will_save` says that SaveSharedCode follows. Returns false when there was nothing usable.
bool LoadSharedCode(SharedCode& code, const std::filesystem::path& file, std::uint64_t identity, bool will_save);

/// Check and link previously used image blocks without running them. Hints
/// are only locations. A failed speculative read leaves demand lookup intact.
struct PreparedCode {
    std::size_t blocks = 0, links = 0;
    bool limited = false; // memory pressure or page budget
};
PreparedCode PrepareStoredCode(SharedCode& code, const std::vector<std::uint64_t>& locations,
                               UserCallbacks& callbacks, const std::atomic<bool>& stop);

/// Enable before running any guest threads. Only the first successful
/// on-demand verification or compilation is logged, never speculation.
struct DemandLocation {
    std::uint64_t location;
    std::uint32_t elapsed_ms;
};
void TrackSharedCodeDemand(SharedCode& code, std::size_t limit);
std::vector<DemandLocation> SharedCodeDemand(SharedCode& code);

/// Appends everything translated since the previous load or save.
/// The installer's final save also discards damaged tails on all-hit installs.
bool SaveSharedCode(SharedCode& code, const std::filesystem::path& file, std::uint64_t identity, bool finish_install = false);

/// Writes <file>.index, with which the next LoadSharedCode does not have to read all of a large file. For the process
/// that saves the file, in the background: this reads the whole file, again when it has grown by a thirty-second. Returns
/// at once when that is not needed. True when it wrote one. Nothing depends on it.
bool IndexSharedCode(SharedCode& code, const std::filesystem::path& file, std::uint64_t identity, const std::atomic<bool>& stop);

/// Files with fewer blocks have no index: reading them takes a few milliseconds. Only tests change it.
inline std::size_t shared_code_index_from = std::size_t(1) << 17;

/// Entry locations with a guest PC in [low, high) of blocks this process has
/// run (compiled, or loaded and checked against guest memory).
std::vector<std::uint64_t> UsedSharedCodeLocations(SharedCode& code, std::uint64_t low, std::uint64_t high);

/// Compiles the block at `location` ahead of time, fetching guest code through
/// `callbacks` (only its code reads are used). False when a block for it is
/// already known. Safe while other threads run.
bool PrecompileSharedCode(SharedCode& code, std::uint64_t location, UserCallbacks& callbacks);

/// Installation only: no guest threads, immutable mappings and one request
/// per location. Follow the actual link sites, including call continuations.
/// Create one cursor per worker after Load. SharedCode must outlive it.
class ImageInstaller {
public:
    explicit ImageInstaller(SharedCode& code);
    bool Precompile(std::uint64_t location, UserCallbacks& callbacks, std::vector<std::uint64_t>& targets);

private:
    std::shared_ptr<class Generation> generation;
    std::size_t site = 0;
};

bool PrecompileImageBlock(SharedCode& code, std::uint64_t location, UserCallbacks& callbacks,
                          std::vector<std::uint64_t>& targets);

/// Diagnostic on a fresh cache, after all install workers have joined.
bool CompareDemandCode(SharedCode& code);

/// Recompile likely entries of another translator's file. No saved host
/// bytes, relocations or call origins are installed or replayed.
std::size_t RecompilePrevious(SharedCode& code, const std::filesystem::path& path, UserCallbacks& callbacks,
                              const std::atomic<bool>& stop);

}  // namespace Dynarmic::A64
