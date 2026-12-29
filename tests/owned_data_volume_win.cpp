// File-only probe for the production vnode volume and Windows payload writer.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <cstring>
#include "kernel_files.h"
#include "state_database.h"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {
enum class Fault { None, FirstWrite, ShortThenError, Flush };
struct Injection {
    Fault type = Fault::None;
    int writes = 0, flushes = 0, failures = 0;
    DWORD prefix = 0;
};
Injection injection;
BOOL probe_write(HANDLE file, LPCVOID bytes, DWORD length, LPDWORD sent, LPOVERLAPPED ov) {
    if (injection.type == Fault::FirstWrite || injection.type == Fault::ShortThenError) {
        ++injection.writes;
        if (injection.type == Fault::ShortThenError && injection.writes == 1) {
            const auto ok = ::WriteFile(file, bytes, std::min<DWORD>(4096, length), sent, ov);
            if (ok) injection.prefix = *sent;
            return ok;
        }
        ++injection.failures;
        *sent = 0;
        SetLastError(ERROR_WRITE_FAULT);
        return FALSE;
    }
    return ::WriteFile(file, bytes, length, sent, ov);
}
BOOL probe_flush(HANDLE file) {
    if (injection.type == Fault::Flush && injection.flushes++ == 0) {
        ++injection.failures;
        SetLastError(ERROR_WRITE_FAULT);
        return FALSE;
    }
    return ::FlushFileBuffers(file);
}
}

#define WriteFile probe_write
#define FlushFileBuffers probe_flush
#include "../native/src/data_file.cpp"
#undef FlushFileBuffers
#undef WriteFile

namespace ipa {
// No transport, sockets, device or guest is constructed by this file-only binary.
struct HostNetwork::Impl {};
HostNetwork::~HostNetwork() { std::abort(); }
struct DnsService::Impl {};
DnsService::~DnsService() { std::abort(); }

// These tiny fixture bootstrap pieces replace the unrelated BSD dispatcher
// object in this executable. No guest authorization layer is constructed.
std::array<uint8_t, 32> sha256(std::span<const uint8_t> bytes) {
    // Only for deterministic fixture volume names; no signatures or trust are tested.
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("cannot name owned fixture");
    std::array<uint8_t, 32> id{};
    const auto status = BCryptHash(alg, nullptr, 0, const_cast<uint8_t*>(bytes.data()),
                                   ULONG(bytes.size()), id.data(), ULONG(id.size()));
    BCryptCloseAlgorithmProvider(alg, 0);
    if (status < 0) throw std::runtime_error("cannot name owned fixture");
    return id;
}
void KernelFiles::add_file(std::string, std::vector<uint8_t>, const VerifiedCode*, uint64_t) { std::abort(); }
std::array<int64_t, 2> KernelFiles::Pipe::now() { return {}; }
int KernelFiles::allocate_fd(Descriptor d, int minimum) {
    // KernelFiles initializes only its three local output pipes here.
    if (minimum || !d.file || !d.file->pipe || d.file->node || d.file->socket || descriptors_.size() >= 3)
        std::abort();
    const int next = int(descriptors_.size());
    descriptors_.emplace(next, std::move(d));
    return next;
}
void KernelFiles::add_node(std::string path, std::vector<uint8_t> bytes,
                           const VerifiedCode* signature, uint64_t slice_offset) {
    if (signature || slice_offset || !path.starts_with("/private/var/mobile/Containers")) std::abort();
    auto node = std::make_shared<Node>();
    node->path = path;
    node->bytes = std::move(bytes);
    const auto [inode, inserted] = inode_numbers_.try_emplace(path, next_inode_);
    if (inserted) ++next_inode_;
    node->inode = inode->second;
    namespace_paths_.insert(path);
    nodes_[path] = std::move(node);
}
void KernelFiles::Node::read_bytes(uint64_t offset, uint8_t* out, uint64_t length) const {
    if (!shared_pages.empty() || offset > size() || length > size() - offset) std::abort();
    if (storage) storage->read(offset, out, length);
    else std::memcpy(out, bytes.data() + offset, size_t(length));
}
std::array<int64_t, 2> KernelFiles::Node::stat_time(bool) const { std::abort(); }


struct DataVolumeProbe {
    static bool open(KernelFiles& files, const std::string& bundle, const std::filesystem::path& root,
                     std::string& home, std::string& error) {
        return files.open_data_volume_for_bundle(bundle, root, home, error);
    }
    static bool defer(KernelFiles& files, const std::string& path) {
        std::lock_guard lock(files.mutex_);
        return files.flush_volume(files.nodes_.at(path).get(), false);
    }
    static std::filesystem::path checkpoint_database(KernelFiles& files) {
        std::lock_guard lock(files.mutex_);
        return files.volume_directory_.parent_path() / "volume.sqlite3";
    }
    static std::array<std::string, 3> payload_tokens(KernelFiles& files,
                                                     const std::array<std::string, 3>& paths) {
        std::lock_guard lock(files.mutex_);
        return {files.nodes_.at(paths[0])->payload, files.nodes_.at(paths[1])->payload,
                files.nodes_.at(paths[2])->payload};
    }
    static void stage(KernelFiles& files, const std::string& path, std::vector<uint8_t> bytes) {
        // At the storage boundary, receive an owned vnode update awaiting publication.
        // This does not exercise a guest syscall, descriptor, permission, or rename.
        std::lock_guard lock(files.mutex_);
        files.add_node(path, std::move(bytes));
        auto& node = *files.nodes_.at(path);
        node.data_volume = true; node.device = 2; node.mode = 0600;
        files.dirty_path(path);
    }
    static bool directory(KernelFiles& files, const std::string& path) {
        std::lock_guard lock(files.mutex_);
        auto it = files.nodes_.find(path);
        return it != files.nodes_.end() && it->second->data_volume && it->second->directory;
    }
    static bool legacy_metadata(KernelFiles& files, const std::string& path) {
        std::lock_guard lock(files.mutex_);
        const auto& n = *files.nodes_.at(path);
        const auto tag = n.xattrs.find("user.owned-label");
        return n.mode == 0600 && n.uid == 501 && n.gid == 501 && n.inode == 70 &&
               n.birth_time == std::array<int64_t, 2>{1700000000, 1234} &&
               n.access_time == std::array<int64_t, 2>{1700000300, 4321} &&
               n.modification_time == std::array<int64_t, 2>{1700000400, 5555} &&
               tag != n.xattrs.end() && tag->second == std::vector<uint8_t>{'o', 'w', 'n'};
    }
    static void resize_payload(KernelFiles& files, const std::string& path, uint64_t length) {
        std::lock_guard lock(files.mutex_);
        auto& node = *files.nodes_.at(path);
        if (!node.data_volume || !node.storage || !node.shared_pages.empty())
            throw std::runtime_error("fixture resize needs an ordinary persisted file");
        node.storage->resize(length);
        files.dirty_path(path);
    }
    static void write_payload(KernelFiles& files, const std::string& path, uint64_t offset,
                              std::span<const uint8_t> bytes) {
        std::lock_guard lock(files.mutex_);
        auto& node = *files.nodes_.at(path);
        if (!node.data_volume || !node.storage || !node.shared_pages.empty())
            throw std::runtime_error("fixture write needs an ordinary persisted file");
        node.storage->write(offset, bytes.data(), bytes.size());
        files.dirty_path(path);
    }
    static std::vector<uint8_t> read(KernelFiles& files, const std::string& path) {
        std::lock_guard lock(files.mutex_);
        const auto& node = *files.nodes_.at(path);
        if (!node.data_volume || node.directory) throw std::runtime_error("missing data file");
        std::vector<uint8_t> result(node.size());
        if (!result.empty()) node.read_bytes(0, result.data(), result.size());
        return result;
    }
};
}

namespace {
namespace fs = std::filesystem;
using ipa::DataVolumeProbe;
using ipa::KernelFiles;
void check(bool ok, const char* description) { if (!ok) throw std::runtime_error(description); }

struct Session {
    KernelFiles files;
    std::string home;
    explicit Session(const fs::path& root, std::string id = "org.owned.volume-fixture") {
        std::string error;
        if (!DataVolumeProbe::open(files, id, root, home, error)) throw std::runtime_error(error);
    }
    std::string path(std::string_view name) const { return "/private" + home + "/Documents/" + std::string(name); }
    void stage(std::string_view name, const std::vector<uint8_t>& bytes) {
        DataVolumeProbe::stage(files, path(name), bytes);
    }
    std::vector<uint8_t> read(std::string_view name) { return DataVolumeProbe::read(files, path(name)); }
    bool save() { return files.save_data_volume(); }
};

std::vector<uint8_t> pattern(size_t length, unsigned seed) {
    std::vector<uint8_t> bytes(length);
    for (size_t i = 0; i < length; ++i) bytes[i] = uint8_t(1 + (i * 127 + i / 193 + seed) % 250);
    return bytes;
}
size_t mismatches(const std::vector<uint8_t>& actual, const std::vector<uint8_t>& expected) {
    check(actual.size() == expected.size(), "payload length changed");
    size_t result = 0;
    for (size_t i = 0; i < actual.size(); ++i) result += actual[i] != expected[i];
    return result;
}

struct Result {
    size_t replay_diff = 0, reopen_diff = 0, compared = 0;
    int reopens = 0, injected = 0, old_checks = 0, queued_checks = 0, cancellations = 0;
    DWORD prefix = 0;
};

Result run_case(const fs::path& root, Fault mode, bool cancel, unsigned index) {
    constexpr std::string_view active = "10-save.bin", other = "20-aux.bin";
    auto old = pattern(30001 + index * 19, 3 + index);
    auto updated = pattern(70123 + index * 31, 139 + index);
    auto sibling = pattern(303 + index, 231 - index);
    Result result;
    std::string home;
    {
        Session session(root);
        home = session.home;
        session.stage(active, old);
        session.stage(other, sibling);
        check(session.save(), "initial volume save");
    }
    {
        Session session(root);
        ++result.reopens;
        check(session.home == home && session.read(active) == old && session.read(other) == sibling,
              "first close/reopen did not preserve old save");
        ++result.old_checks;
        result.compared += old.size() + sibling.size();
        session.stage(active, updated);
        if (mode != Fault::None) {
            injection = {mode};
            const bool saved = session.save();
            const auto observed = injection;
            injection = {};
            check(!saved && observed.failures == 1, "a refused local write did not surface as save failure");
            check(mode != Fault::ShortThenError || (observed.writes == 2 && observed.prefix == 4096),
                  "requested partial write did not precede the error");
            result.injected += observed.failures;
            result.prefix = observed.prefix;
            if (cancel) ++result.cancellations;
            else {
                result.replay_diff = mismatches(session.read(active), updated);
                result.compared += updated.size();
                ++result.queued_checks;
            }
        }
        if (!cancel) check(session.save(), "retry after ordinary storage failure");
    }
    {
        Session session(root);
        ++result.reopens;
        check(session.home == home && session.read(other) == sibling, "unrelated file or primary home changed");
        result.compared += sibling.size();
        if (cancel) {
            check(session.read(active) == old, "cancel after save failure changed the last committed bytes");
            ++result.old_checks;
            result.compared += old.size();
        } else {
            result.reopen_diff = mismatches(session.read(active), updated);
            result.compared += updated.size();
        }
    }
    return result;
}

#include "owned_volume_checkpoint_win.h"

int verify_legacy_migration(std::string_view phase) {
    const auto root = fs::current_path() / "owned-legacy-state";
    const std::string bundle = "org.owned.volume.legacy";
    check(fs::is_directory(root), "owned fixture database needs to be generated first");
    if (phase == "fail-first-write" || phase == "fail-flush" || phase == "fail-short-write") {
        KernelFiles files;
        std::string home, error;
        const auto f = phase == "fail-flush" ? Fault::Flush :
                       phase == "fail-short-write" ? Fault::ShortThenError : Fault::FirstWrite;
        injection = {f};
        const bool opened = DataVolumeProbe::open(files, bundle, root, home, error);
        const auto observed = injection;
        injection = {};
        const char* expected = f == Fault::Flush ?
            "open application data volume: data file flush: Windows 29" :
            "open application data volume: data file write: Windows 29";
        check(!opened && observed.failures == 1 && error == expected, "expected ordinary migration failure");
        check(f != Fault::ShortThenError || (observed.writes == 2 && observed.prefix == 4096),
              "expected a real short write before migration failure");
        std::cout << "legacy " << phase << " stopping_before_commit=1 written_prefix=" << observed.prefix << "\n";
        return 0;
    }
    if (phase != "open" && phase != "edit" && phase != "reopen-edited") return 64;
    Session session(root, bundle);
    check(session.home == "/var/mobile/Containers/Data/Application/7aea3120-e2dd-403d-8bb0-a44b6586ad91",
          "stored application home changed");
    const auto full = "/private" + session.home;
    for (const char* dir : {"", "/Documents", "/Documents/Slots", "/Documents/Slots/Autosave",
                            "/Library", "/Library/Preferences"})
        check(DataVolumeProbe::directory(session.files, full + dir), "expected old parent directory was not restored");
    const auto big = pattern(1055287, 31), old_note = pattern(626, 73), new_note = pattern(979, 167);
    const auto settings = pattern(73, 51);
    const auto document = "Slots/Autosave/session.bin";
    const auto note = "notes.bin";
    const auto preferences = full + "/Library/Preferences/options.bin";
    const auto& wanted_note = phase == "reopen-edited" ? new_note : old_note;
    check(session.read(document) == big && session.read(note) == wanted_note &&
          session.read("empty.bin").empty() && DataVolumeProbe::read(session.files, preferences) == settings,
          "owned legacy data did not round trip");
    check(DataVolumeProbe::legacy_metadata(session.files, session.path(document)),
          "legacy file metadata did not round trip");
    size_t compared = big.size() + wanted_note.size() + settings.size();
    if (phase == "edit") {
        DataVolumeProbe::resize_payload(session.files, session.path(note), new_note.size());
        DataVolumeProbe::write_payload(session.files, session.path(note), 0, new_note);
        check(session.save(), "normal post-migration edit did not save");
        check(session.read(note) == new_note, "normal post-migration edit did not retain bytes");
        compared += new_note.size();
    }
    std::cout << "legacy " << phase << " files=4 regenerated_directories=6 compared_bytes=" << compared << "\n";
    return 0;
}

int verify_resize() {
    const auto root = fs::current_path() / "owned-volume-resize-fixtures";
    check(fs::create_directory(root), "run from a fresh dedicated working directory");
    struct Case { const char* name; size_t original, keep, expanded; };
    const Case cases[] = {
        {"empty-regrow", 4096, 0, 6144},
        {"within-block", 8192, 1357, 7003},
        {"block-boundary", 32768, 4096, 16384},
        {"nonaligned-page", 65536, 16003, 45056},
        {"original-length", 131072, 49152, 131072},
        {"beyond-original", 2097152, 1114112, 2228224},
    };
    size_t compared = 0, zero_on_reopen = 0, removed = 0;
    int index = 0, reopens = 0;
    constexpr std::string_view active = "save.bin", other = "unchanged.bin";
    for (const auto& test : cases) {
        const auto dir = root / test.name;
        auto original = pattern(test.original, 15 + ++index);
        auto sibling = pattern(415 + index, 71 - index);
        auto prefix = std::vector<uint8_t>(original.begin(), original.begin() + test.keep);
        auto grown = std::vector<uint8_t>(test.expanded, 0);
        std::copy(prefix.begin(), prefix.end(), grown.begin());
        auto patch = pattern(97, 131 + index);
        auto append = pattern(127, 197 + index);
        const size_t patch_at = test.keep + (test.expanded - test.keep) / 2;
        const size_t gap = 137, append_at = test.expanded + gap;
        auto final = std::vector<uint8_t>(append_at + append.size(), 0);
        std::copy(grown.begin(), grown.end(), final.begin());
        std::copy(patch.begin(), patch.end(), final.begin() + patch_at);
        std::copy(append.begin(), append.end(), final.begin() + append_at);

        std::string home;
        {
            Session session(dir);
            home = session.home;
            session.stage(active, original);
            session.stage(other, sibling);
            check(session.save(), "initial file save before truncation");
        }
        auto compare = [&](Session& session, std::string_view name, const auto& expected, const char* failure) {
            check(session.home == home, "container location changed on reopen");
            auto actual = session.read(name);
            check(actual.size() == expected.size(), "normal file length did not persist");
            check(actual == expected, failure);
            compared += expected.size();
        };
        {
            Session session(dir); ++reopens;
            compare(session, active, original, "initial file did not round trip");
            DataVolumeProbe::resize_payload(session.files, session.path(active), test.keep);
            compare(session, active, prefix, "truncation altered retained prefix");
            check(session.save(), "save of truncated file");
        }
        {
            Session session(dir); ++reopens;
            compare(session, active, prefix, "truncated prefix did not survive close/reopen");
            DataVolumeProbe::resize_payload(session.files, session.path(active), test.expanded);
            compare(session, active, grown, "resized file did not retain prefix and zero extension");
            check(session.save(), "save of zero-extended file");
        }
        {
            Session session(dir); ++reopens;
            compare(session, active, grown, "zero extension did not survive close/reopen");
            zero_on_reopen += test.expanded - test.keep;
            DataVolumeProbe::write_payload(session.files, session.path(active), patch_at, patch);
            DataVolumeProbe::write_payload(session.files, session.path(active), append_at, append);
            compare(session, active, final, "new data or zero-filled append gap was incorrect");
            check(session.save(), "save following ordinary gap and append");
        }
        {
            Session session(dir); ++reopens;
            compare(session, active, final, "new data or zero gaps did not survive close/reopen");
            compare(session, other, sibling, "unrelated file changed");
            zero_on_reopen += test.expanded - test.keep - patch.size() + gap;
        }
        removed += test.original - test.keep;
        std::cout << test.name << " original=" << test.original << " truncated=" << test.keep
                  << " extended=" << test.expanded << " appended=" << append.size()
                  << " gap=" << gap << " reopens=4\n";
    }
    std::cout << "owned-volume-resize cases=" << index << " reopens=" << reopens
              << " removed_bytes=" << removed << " reopened_zero_bytes=" << zero_on_reopen
              << " compared_bytes=" << compared << "\n";
    return 0;
}

int verify() {
    const auto root = fs::current_path() / "owned-volume-fixtures";
    check(fs::create_directory(root), "run from a fresh dedicated working directory");
    struct Case { const char* name; Fault fault; bool cancel; };
    const Case cases[] = {
        {"plain-save", Fault::None, false},
        {"first-write-cancel", Fault::FirstWrite, true},
        {"partial-write-cancel", Fault::ShortThenError, true},
        {"flush-cancel", Fault::Flush, true},
        {"first-write-retry", Fault::FirstWrite, false},
        {"partial-write-retry", Fault::ShortThenError, false},
        {"flush-retry", Fault::Flush, false},
    };
    size_t replay_diff = 0, reopen_diff = 0, compared = 0;
    int index = 0, reopens = 0, injected = 0, old_checks = 0, queued_checks = 0, cancellations = 0;
    for (const auto& test : cases) {
        auto r = run_case(root / test.name, test.fault, test.cancel, ++index);
        replay_diff += r.replay_diff; reopen_diff += r.reopen_diff; compared += r.compared;
        reopens += r.reopens; injected += r.injected; old_checks += r.old_checks;
        queued_checks += r.queued_checks; cancellations += r.cancellations;
        std::cout << test.name << " reopens=" << r.reopens << " injected=" << r.injected
                  << " written_prefix=" << r.prefix << " pending_diff=" << r.replay_diff
                  << " reopened_diff=" << r.reopen_diff << "\n";
    }
    // Use separate app names on one store, and the same name on two stores.
    const auto a = root / "separate-apps";
    const auto b = root / "separate-sessions";
    const auto state_a = pattern(471, 17), state_b = pattern(553, 71), state_c = pattern(339, 129);
    auto write = [&](const fs::path& store, const char* id, const auto& value) {
        Session s(store, id); s.stage("state.bin", value); check(s.save(), "isolation staging"); return s.home;
    };
    auto ha = write(a, "org.owned.volume.alpha", state_a);
    auto hb = write(a, "org.owned.volume.beta", state_b);
    auto hc = write(b, "org.owned.volume.alpha", state_c);
    check(ha != hb && ha != hc && hb != hc, "isolated volumes shared a home");
    auto read = [&](const fs::path& store, const char* id, const auto& want, const auto& home) {
        Session s(store, id);
        check(s.home == home && s.read("state.bin") == want, "isolated state mismatch");
        compared += want.size(); ++reopens;
    };
    read(a, "org.owned.volume.alpha", state_a, ha);
    read(a, "org.owned.volume.beta", state_b, hb);
    read(b, "org.owned.volume.alpha", state_c, hc);
    std::cout << "owned-volume cases=" << index << " isolated_reopens=3"
              << " reopens=" << reopens << " injected=" << injected << " cancellations=" << cancellations
              << " prior_saves_checked=" << old_checks << " queued_retries=" << queued_checks
              << " compared_bytes=" << compared << " pending_diff=" << replay_diff
              << " reopened_diff=" << reopen_diff << "\n";
    return replay_diff || reopen_diff ? 2 : 0;
}
}

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--verify-owned-volume-migration")
            return verify_legacy_migration(argv[2]);
        if (argc != 2) return 64;
        const std::string_view mode(argv[1]);
        if (mode == "--verify-owned-volume-checkpoint") return owned_checkpoints::run(false);
        if (mode == "--reopen-owned-volume-checkpoint") return owned_checkpoints::run(true);
        if (mode == "--verify-owned-volume-resize") return verify_resize();
        if (mode == "--verify-owned-volume") return verify();
        return 64;
    }
    catch (const std::exception& e) { std::cerr << "owned-volume: " << e.what() << "\n"; return 1; }
}
