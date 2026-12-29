#include "kernel_files.h"
#include "../guest/shim/picker_bridge.h"
#include "guest_process.h"
#include "file_page.h"
#include "cf_plist.h"
#include "code_signature.h"
#include <algorithm>
#include <cctype>
#include <array>
#include <chrono>
#include <cstring>
#include <climits>
#include <stdexcept>
#include <utility>
#include "state_database.h"

namespace ipa {
namespace {
void sql_check(sqlite3* db, int rc) {
    if (rc != SQLITE_OK) throw std::runtime_error(db ? sqlite3_errmsg(db) : "cannot open application data volume");
}
void sql(sqlite3* db, const char* command) {
    sql_check(db, sqlite3_exec(db, command, nullptr, nullptr, nullptr));
}
struct Statement {
    sqlite3* db;
    sqlite3_stmt* row = nullptr;
    Statement(sqlite3* db, const char* query) : db(db) {
        sql_check(db, sqlite3_prepare_v2(db, query, -1, &row, nullptr));
    }
    ~Statement() { sqlite3_finalize(row); }
    void bind(int i, const std::string& s) { sql_check(db, sqlite3_bind_text(row, i, s.data(), int(s.size()), SQLITE_TRANSIENT)); }
    void integer(int i, int64_t v) { sql_check(db, sqlite3_bind_int64(row, i, v)); }
    void blob(int i, const std::vector<uint8_t>& bytes) {
        if (bytes.size() > INT_MAX) throw std::runtime_error("persisted vnode exceeds SQLite BLOB limit");
        sql_check(db, bytes.empty() ? sqlite3_bind_zeroblob(row, i, 0) :
                  sqlite3_bind_blob(row, i, bytes.data(), int(bytes.size()), SQLITE_TRANSIENT));
    }
    bool next() {
        int rc = sqlite3_step(row);
        if (rc == SQLITE_ROW) return true;
        if (rc != SQLITE_DONE) sql_check(db, rc);
        return false;
    }
    void execute() {
        if (next()) throw std::runtime_error("unexpected row during application volume update");
        sql_check(db, sqlite3_reset(row));
        sql_check(db, sqlite3_clear_bindings(row)); // release transient BLOBs even on a long-lived statement
    }
    std::string text(int i) const {
        const auto* s = sqlite3_column_text(row, i);
        if (!s) throw std::runtime_error("missing application volume text");
        return {reinterpret_cast<const char*>(s), size_t(sqlite3_column_bytes(row, i))};
    }
    std::vector<uint8_t> bytes(int i) const {
        auto count = sqlite3_column_bytes(row, i);
        auto* data = static_cast<const uint8_t*>(sqlite3_column_blob(row, i));
        if (!count) return {};
        if (!data) throw std::runtime_error("unreadable application volume BLOB");
        return {data, data + count};
    }
};
// One connection per mounted volume, serialized by the namespace lock.
// Keep only the SQL programs, never a row, snapshot or guest buffer.
struct VolumeWrites {
    Statement remove, remove_link, save_link, save, attr, birth, flags, times;
    explicit VolumeWrites(sqlite3* db)
        : remove(db, "DELETE FROM nodes WHERE path=?"),
          remove_link(db, "DELETE FROM hard_links WHERE path=?"),
          save_link(db, "INSERT INTO hard_links(path,primary_path) VALUES(?,?)"),
          save(db, "INSERT INTO nodes(path,inode,directory,mode,uid,gid,created,changed,mtime,bytes,payload) VALUES(?,?,?,?,?,?,?,?,?,?,?)"),
          attr(db, "INSERT INTO attrs VALUES(?,?,?)"),
          birth(db, "INSERT INTO birth_times(path,seconds,nanoseconds) VALUES(?,?,?)"),
          flags(db, "INSERT INTO file_flags(path,flags) VALUES(?,?)"),
          times(db, "INSERT INTO file_times(path,access_sec,access_nsec,modify_sec,modify_nsec) VALUES(?,?,?,?,?)") {}
};
std::string hex(std::span<const uint8_t> bytes) {
    std::string encoded;
    for (uint8_t b : bytes) {
        constexpr char digits[] = "0123456789abcdef";
        encoded.push_back(digits[b >> 4]);
        encoded.push_back(digits[b & 15]);
    }
    return encoded;
}
// A version-4 UUID string from 16 bytes, upper case as NSUUID prints it.
std::string uuid_string(std::span<const uint8_t> source, bool upper) {
    std::array<uint8_t, 16> bytes{};
    std::copy_n(source.begin(), 16, bytes.begin());
    bytes[6] = (bytes[6] & 15) | 64;
    bytes[8] = (bytes[8] & 63) | 128;
    auto s = hex(bytes);
    if (upper) std::transform(s.begin(), s.end(), s.begin(), [](char c) { return char(std::toupper(uint8_t(c))); });
    return s.substr(0, 8) + "-" + s.substr(8, 4) + "-" + s.substr(12, 4) + "-" + s.substr(16, 4) + "-" + s.substr(20);
}
constexpr const char* kContainerMetadata = "/.com.apple.mobile_container_manager.metadata.plist";
// 21D61 ContainerManagerCommon writes MCMMetadata as a binary plist: the
// identifier, Info (com.apple.MobileInstallation.ContentProtectionClass, the
// container's dataProtectionClass, -1 when the creator asks for none, as at
// 0x1d25050ac), MCMMetadataVersion 7, the user identity unless
// +[MCMUserIdentity isUserIdentityRequiredForContainerClass:] (0x1d24cca3c:
// neither a global bundle nor a global system class) says it is not needed,
// the content class, a container UUID, schema 1 and the active class -1.
// Key order and values are those containermanagerd itself wrote for the
// containers it created in a 21D61 boot here (data containers of class 2:
// posixUID/posixGID 501, type 2, version "2"; system group class 13: none).
std::vector<uint8_t> container_metadata(const std::string& identifier, int64_t content_class, const std::string& uuid,
                                        bool user_identity) {
    auto info = CfValue::dictionary();
    info.set("com.apple.MobileInstallation.ContentProtectionClass", CfValue::number(-1));
    auto plist = CfValue::dictionary();
    plist.set("MCMMetadataIdentifier", CfValue::text(identifier));
    plist.set("MCMMetadataInfo", std::move(info));
    plist.set("MCMMetadataVersion", CfValue::number(7));
    if (user_identity) {
        auto identity = CfValue::dictionary();
        identity.set("posixUID", CfValue::number(501));
        identity.set("posixGID", CfValue::number(501));
        identity.set("type", CfValue::number(2));
        identity.set("version", CfValue::text("2"));
        plist.set("MCMMetadataUserIdentity", std::move(identity));
    }
    plist.set("MCMMetadataContentClass", CfValue::number(content_class));
    plist.set("MCMMetadataUUID", CfValue::text(uuid));
    plist.set("MCMMetadataSchemaVersion", CfValue::number(1));
    plist.set("MCMMetadataActiveDPClass", CfValue::number(-1));
    return encode_bplist(plist);
}
}

void KernelFiles::mount_bundle(std::shared_ptr<Bundle> bundle) {
    std::lock_guard lock(mutex_);
    namespace_->bundle = std::move(bundle);
    namespace_->bundle_root = bundle_root;
    resolved_parent_ = {};
}

void KernelFiles::add_bundle_container_metadata(const std::string& identifier, const std::string& version) {
    // The bundle container is the .app's parent. Installation gives it a new
    // UUID; here the identifier and version of the build stand for that one
    // installation, so the same build keeps its container identity.
    const auto container = bundle_root.substr(0, bundle_root.rfind('/'));
    const std::string seed = "bundle-container\n" + identifier + "\n" + version;
    const auto digest = sha256({reinterpret_cast<const uint8_t*>(seed.data()), seed.size()});
    // containermanagerd class 1 (app bundle): a global bundle container.
    add_file(container + kContainerMetadata, container_metadata(identifier, 1, uuid_string(digest, true), false));
}

struct KernelFiles::VolumeStore {
    sqlite3* db = nullptr;
    std::unique_ptr<VolumeWrites> writes;
    std::filesystem::path directory;
    std::set<std::string> dirty;
    bool moved = false; // names in `dirty` that were renamed, linked or removed
    bool unsynced = false; // committed, but the log is not on the disk yet
    ~VolumeStore() {
        writes.reset();
        if (db) sqlite3_close(db);
    }
};
KernelFiles::Namespace::Namespace() = default;
KernelFiles::Namespace::~Namespace() = default;
KernelFiles::KernelFiles(KernelFiles* shared)
    : namespace_(shared ? shared->namespace_ : std::make_shared<Namespace>()) {
    std::lock_guard lock(mutex_);
    // Studio supplies no input and captures the two output channels separately.
    for (int stream = 0; stream < 3; ++stream) {
        auto file = std::make_shared<OpenFile>();
        file->pipe = std::make_shared<Pipe>();
        file->pipe_inode = next_inode_++;
        file->pipe->writer_open = stream != 0;
        file->flags = stream ? 1 : 0; // bsd/sys/fcntl.h O_WRONLY or O_RDONLY
        file->output_stream = stream;
        allocate_fd({file});
    }
}
KernelFiles::~KernelFiles() = default;

// The capability table belongs to the installed App's volume, outside
// the vnode namespace. A guest bookmark contains only the random token.
int KernelFiles::folder_record(const std::string& owner, bool save, std::string& token, std::string& record) {
    std::lock_guard lock(mutex_);
    if (!volume_ || token.size() != 32 || owner.empty()) return 22;
    auto* db = volume_->db;
    try {
        sql(db, "CREATE TABLE IF NOT EXISTS picked_folders("
                "owner BLOB NOT NULL, token BLOB NOT NULL, record BLOB NOT NULL,"
                "PRIMARY KEY(owner,token), UNIQUE(owner,record))");
        const auto bind = [&](Statement& s, int i, const std::string& bytes) {
            sql_check(db, sqlite3_bind_blob(s.row, i, bytes.data(), int(bytes.size()), SQLITE_TRANSIENT));
        };
        if (save) {
            Statement insert(db, "INSERT OR IGNORE INTO picked_folders(owner,token,record) VALUES(?,?,?)");
            bind(insert, 1, owner);
            bind(insert, 2, token);
            bind(insert, 3, record);
            insert.execute();
        }
        Statement find(db, save ? "SELECT token FROM picked_folders WHERE owner=? AND record=?"
                                : "SELECT record FROM picked_folders WHERE owner=? AND token=?");
        bind(find, 1, owner);
        bind(find, 2, save ? record : token);
        if (!find.next()) return save ? 5 : 22;
        auto bytes = find.bytes(0);
        if (bytes.empty() || (save && bytes.size() != 32)) return 5;
        (save ? token : record).assign(bytes.begin(), bytes.end());
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[picker] folder bookmark: %s\n", e.what());
        return 5;
    }
}

bool KernelFiles::open_data_volume(Process& process, const std::filesystem::path& root, std::string& home, std::string& error) {
    return open_data_volume_for_bundle(process.bundle_identifier, root, home, error);
}

bool KernelFiles::open_data_volume_for_bundle(const std::string& bundle, const std::filesystem::path& root,
                                              std::string& home, std::string& error) {
    std::lock_guard lock(mutex_);
    try {
        if (volume_) throw std::runtime_error("this file system already has its data volume");
        if (bundle.empty()) throw std::runtime_error("application data volume requires CFBundleIdentifier");
        auto identity = sha256({reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size()});
        auto directory = root / hex(identity);
        std::filesystem::create_directories(directory);
        auto store = std::make_unique<VolumeStore>();
        store->directory = directory / "files";
        std::filesystem::create_directories(store->directory);
        volume_directory_ = store->directory;
        int rc = open_state_database(directory / "volume.sqlite3", &store->db);
        sqlite3* db = store->db;
        sql_check(db, rc);
        sql_check(db, sqlite3_busy_timeout(db, 1500));
        bool legacy_schema = false;
        { Statement columns(db, "PRAGMA table_info(nodes)");
          bool exists = false, external = false;
          while (columns.next()) { exists = true; external |= columns.text(1) == "payload"; }
          legacy_schema = exists && !external; }
        const auto backup_path = directory / "volume-before-external-files.sqlite3";
        if (legacy_schema && !std::filesystem::exists(backup_path)) {
            // SQLite backup takes a consistent read snapshot before migration.
            // Publish the recovery copy only after the backup has completed.
            auto temporary = backup_path; temporary += ".tmp";
            sqlite3* backup_raw = nullptr;
            int opened = open_state_database(temporary, &backup_raw);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> backup_db(backup_raw, sqlite3_close);
            sql_check(backup_raw, opened);
            auto copy = sqlite3_backup_init(backup_raw, "main", db, "main");
            if (!copy) throw std::runtime_error("cannot back up legacy data volume");
            int result = sqlite3_backup_step(copy, -1);
            int finished = sqlite3_backup_finish(copy);
            if (result != SQLITE_DONE) sql_check(backup_raw, result);
            sql_check(backup_raw, finished);
            backup_db.reset();
            std::filesystem::rename(temporary, backup_path);
        }
        // One live guest owns this application's vnode cache. SQLite holds
        // the exclusive lock across commits and releases it on process death.
        // With a write-ahead log, a commit survives the end of the process without
        // a wait for the disk. Only fsync and the orderly exit wait.
        sql(db, "PRAGMA locking_mode=EXCLUSIVE; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON; BEGIN EXCLUSIVE");
        sql(db, "CREATE TABLE IF NOT EXISTS container(bundle TEXT PRIMARY KEY,uuid TEXT NOT NULL);"
                "CREATE TABLE IF NOT EXISTS nodes(path TEXT PRIMARY KEY,inode INTEGER UNIQUE NOT NULL,"
                "directory INTEGER NOT NULL,mode INTEGER NOT NULL,uid INTEGER NOT NULL,gid INTEGER NOT NULL,"
                "created INTEGER NOT NULL,changed INTEGER NOT NULL,mtime INTEGER NOT NULL,bytes BLOB NOT NULL);"
                "CREATE TABLE IF NOT EXISTS attrs(path TEXT REFERENCES nodes(path) ON DELETE CASCADE,"
                "name TEXT,value BLOB NOT NULL,PRIMARY KEY(path,name));"
                "CREATE TABLE IF NOT EXISTS birth_times(path TEXT NOT NULL PRIMARY KEY REFERENCES nodes(path) ON DELETE CASCADE,"
                "seconds INTEGER NOT NULL,nanoseconds INTEGER NOT NULL);"
                "CREATE TABLE IF NOT EXISTS file_times(path TEXT NOT NULL PRIMARY KEY REFERENCES nodes(path) ON DELETE CASCADE,"
                "access_sec INTEGER NOT NULL,access_nsec INTEGER NOT NULL,modify_sec INTEGER NOT NULL,modify_nsec INTEGER NOT NULL);"
                // st_flags of the files that have some.
                "CREATE TABLE IF NOT EXISTS file_flags(path TEXT NOT NULL PRIMARY KEY REFERENCES nodes(path) ON DELETE CASCADE,"
                "flags INTEGER NOT NULL);"
                // Further names of a vnode (link(2)); the vnode is the row of its primary name.
                "CREATE TABLE IF NOT EXISTS hard_links(path TEXT PRIMARY KEY,primary_path TEXT NOT NULL)");
        bool has_payload = false;
        { Statement columns(db, "PRAGMA table_info(nodes)");
          while (columns.next()) if (columns.text(1) == "payload") has_payload = true; }
        if (!has_payload) sql(db, "ALTER TABLE nodes ADD COLUMN payload TEXT NOT NULL DEFAULT ''");
        std::string id;
        Statement manifest(db, "SELECT bundle,uuid FROM container");
        bool fresh = !manifest.next();
        if (fresh) {
            Statement uuid(db, "SELECT randomblob(16)");
            if (!uuid.next()) throw std::runtime_error("application container UUID unavailable");
            auto bytes = uuid.bytes(0);
            bytes[6] = (bytes[6] & 15) | 64;
            bytes[8] = (bytes[8] & 63) | 128;
            auto s = hex(bytes);
            id = s.substr(0,8) + "-" + s.substr(8,4) + "-" + s.substr(12,4) + "-" + s.substr(16,4) + "-" + s.substr(20);
            Statement insert(db, "INSERT INTO container VALUES(?,?)");
            insert.bind(1, bundle); insert.bind(2, id); insert.execute();
        } else {
            if (manifest.text(0) != bundle) throw std::runtime_error("application data volume identity mismatch");
            id = manifest.text(1);
            if (id.size() != 36 || id.find_first_not_of("0123456789abcdef-") != std::string::npos || manifest.next())
                throw std::runtime_error("invalid application container UUID");
        }
        home = "/var/mobile/Containers/Data/Application/" + id;
        // Do not SELECT the BLOB into SQLite's result buffer. Legacy content
        // is streamed through incremental BLOB I/O and retained until a later
        // successful metadata save. A crash before COMMIT leaves it readable.
        Statement nodes(db, "SELECT path,inode,directory,mode,uid,gid,created,changed,mtime,length(bytes),payload,rowid FROM nodes");
        while (nodes.next()) {
            auto path = nodes.text(0);
            if (path != "/private/var" && !path.starts_with("/private/var/"))
                throw std::runtime_error("invalid data-volume vnode path");
            auto n = std::make_shared<Node>();
            n->path = path; n->data_volume = true; n->device = 2;
            n->inode = sqlite3_column_int64(nodes.row, 1); n->directory = sqlite3_column_int(nodes.row, 2) == 1;
            n->symlink = sqlite3_column_int(nodes.row, 2) == 2;
            n->fifo = sqlite3_column_int(nodes.row, 2) == 3;
            n->mode = sqlite3_column_int(nodes.row, 3); n->uid = sqlite3_column_int(nodes.row, 4);
            n->gid = sqlite3_column_int(nodes.row, 5); n->created_ns = sqlite3_column_int64(nodes.row, 6);
            n->changed_ns = sqlite3_column_int64(nodes.row, 7); n->mtime = sqlite3_column_int64(nodes.row, 8);
            n->payload = nodes.text(10);
            if (!n->payload.empty()) {
                if (n->directory || n->symlink || n->payload.size() != 32 ||
                    n->payload.find_first_not_of("0123456789abcdef") != std::string::npos)
                    throw std::runtime_error("invalid data-volume payload name");
                n->storage = std::make_shared<DataFile>(store->directory / n->payload, false);
            } else if (!n->directory && !n->fifo) {
                const auto length = sqlite3_column_int(nodes.row, 9);
                sqlite3_blob* raw_blob = nullptr;
                sql_check(db, sqlite3_blob_open(db, "main", "nodes", "bytes", sqlite3_column_int64(nodes.row, 11), 0, &raw_blob));
                std::unique_ptr<sqlite3_blob, decltype(&sqlite3_blob_close)> blob(raw_blob, sqlite3_blob_close);
                if (n->symlink) {
                    n->bytes.resize(length);
                    if (length) sql_check(db, sqlite3_blob_read(raw_blob, n->bytes.data(), length, 0));
                } else {
                    Statement token(db, "SELECT lower(hex(randomblob(16)))");
                    if (!token.next()) throw std::runtime_error("payload identity unavailable");
                    n->payload = token.text(0);
                    n->storage = std::make_shared<DataFile>(store->directory / n->payload, true);
                    std::vector<uint8_t> buffer(1024 * 1024);
                    for (int at = 0; at < length;) {
                        const int count = std::min<int>(length - at, buffer.size());
                        sql_check(db, sqlite3_blob_read(raw_blob, buffer.data(), count, at));
                        n->storage->write(at, buffer.data(), count);
                        at += count;
                    }
                    n->storage->flush();
                    store->dirty.insert(path);
                }
            }
            if (n->symlink) {
                n->link.assign(n->bytes.begin(), n->bytes.end());
                n->bytes.clear();
                has_system_symlinks_ = true;
            }
            inode_numbers_[path] = n->inode;
            next_inode_ = std::max(next_inode_, n->inode + 1);
            namespace_paths_.insert(path);
        nodes_[path] = std::move(n);
        }
        Statement attrs(db, "SELECT path,name,value FROM attrs");
        while (attrs.next()) nodes_.at(attrs.text(0))->xattrs.emplace(attrs.text(1), attrs.bytes(2));
        Statement births(db, "SELECT path,seconds,nanoseconds FROM birth_times");
        while (births.next()) {
            nodes_.at(births.text(0))->birth_time = std::array<int64_t, 2>{
                sqlite3_column_int64(births.row, 1), sqlite3_column_int64(births.row, 2)};
        }
        Statement times(db, "SELECT path,access_sec,access_nsec,modify_sec,modify_nsec FROM file_times");
        while (times.next()) {
            auto& n = *nodes_.at(times.text(0));
            n.access_time = std::array<int64_t, 2>{
                sqlite3_column_int64(times.row, 1), sqlite3_column_int64(times.row, 2)};
            n.modification_time = std::array<int64_t, 2>{
                sqlite3_column_int64(times.row, 3), sqlite3_column_int64(times.row, 4)};
        }
        Statement flags(db, "SELECT path,flags FROM file_flags");
        while (flags.next()) nodes_.at(flags.text(0))->flags = uint32_t(sqlite3_column_int64(flags.row, 1));
        Statement links(db, "SELECT path,primary_path FROM hard_links");
        while (links.next()) {
            auto path = links.text(0);
            auto primary = nodes_.find(links.text(1));
            if ((path != "/private/var" && !path.starts_with("/private/var/")) || nodes_.contains(path) ||
                primary == nodes_.end() || primary->second->directory || primary->second->links == UINT16_MAX)
                throw std::runtime_error("invalid data-volume hard link");
            auto node = primary->second;
            ++node->links;
            inode_numbers_[path] = node->inode;
            namespace_paths_.insert(path);
            nodes_[path] = std::move(node);
        }
        volume_ = std::move(store);
        // The initial migration commits only the reference, preserving each
        // original BLOB as a recovery copy until that vnode is modified.
        for (const auto& path : volume_->dirty) {
            Statement migrate(db, "UPDATE nodes SET payload=? WHERE path=?");
            migrate.bind(1, nodes_.at(path)->payload); migrate.bind(2, path); migrate.execute();
        }
        volume_->dirty.clear();
        // Volumes written before 2026-12 lack the directories that mkdir made, only their contents were saved.
        std::set<std::string> missing;
        for (const auto& [path, node] : nodes_) {
            if (!node->data_volume) continue;
            for (auto at = path.rfind('/'); at > std::strlen("/private/var/mobile/Containers/Data/Application/"); at = path.rfind('/', at - 1)) {
                auto directory = path.substr(0, at);
                if (at == std::string::npos || nodes_.contains(directory)) break;
                missing.insert(std::move(directory));
            }
        }
        for (const auto& path : missing) {
            add_node(path, {});
            auto& n = *nodes_.at(path);
            n.directory = n.data_volume = true;
            n.mode = 0755; n.device = 2;
            volume_->dirty.insert(path);
        }
        if (fresh) {
            const std::string canonical = "/private" + home;
            for (const std::string& p : std::vector<std::string>{"/private/var/mobile/Containers",
                "/private/var/mobile/Containers/Data", "/private/var/mobile/Containers/Data/Application",
                canonical, canonical + "/Documents", canonical + "/Library", canonical + "/Library/Preferences",
                canonical + "/Library/Caches", canonical + "/tmp"}) {
                add_node(p, {});
                auto& n = *nodes_.at(p);
                n.directory = n.data_volume = true;
                n.mode = 0755; n.device = 2;
                volume_->dirty.insert(p);
            }
        }
        // The data container's metadata, written by containermanagerd when
        // installation creates the container (class 2, the mobile user's).
        // Without it containermanagerd treats the container as abandoned and
        // moves it to its Dead directory for removal. Volumes made before
        // 2026-12-15 get it on their next open; its UUID is chosen once.
        const std::string metadata = "/private" + home + kContainerMetadata;
        if (!nodes_.contains(metadata)) {
            Statement uuid(db, "SELECT randomblob(16)");
            if (!uuid.next()) throw std::runtime_error("container metadata UUID unavailable");
            add_node(metadata, container_metadata(bundle, 2, uuid_string(uuid.bytes(0), true), true));
            auto& n = *nodes_.at(metadata);
            n.data_volume = true; n.device = 2;
            n.mode = 0644; n.uid = n.gid = 0;
            volume_->dirty.insert(metadata);
        }
        if (fresh || !volume_->dirty.empty()) {
            if (!flush_volume()) throw std::runtime_error("initial application directories could not be saved");
        }
        else sql(db, "COMMIT");
        remove_unused(std::filesystem::exists(backup_path));
        return true;
    } catch (const std::exception& e) {
        error = std::string("open application data volume: ") + e.what();
        return false;
    }
}

// Contents that no committed name refers to: files that were deleted, or written
// by a process that ended before the next commit. The lock is held, so nothing
// else creates files here.
void KernelFiles::remove_unused(bool has_backup) {
    std::set<std::string> used;
    for (const auto& [_, node] : nodes_)
        if (!node->payload.empty()) used.insert(node->payload);
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(volume_->directory, error)) {
        const auto name = entry.path().filename().string();
        if (name.size() == 32 && name.find_first_not_of("0123456789abcdef") == std::string::npos && !used.erase(name))
            std::filesystem::remove(entry.path(), error);
    }
    // Files are opened when they are first used, and a missing one is an error now.
    if (!used.empty()) throw std::runtime_error("a file of the volume is missing: " + *used.begin());
    sqlite3* db = volume_->db;
    if (has_backup) sql(db, "UPDATE nodes SET bytes=zeroblob(0) WHERE payload<>'' AND length(bytes)>0"); // moved to files
    Statement unused(db, "SELECT freelist_count*page_size FROM pragma_freelist_count, pragma_page_size");
    const bool large = unused.next() && sqlite3_column_int64(unused.row, 0) > 64 << 20;
    sqlite3_reset(unused.row);
    if (large) sql(db, "VACUUM; PRAGMA wal_checkpoint(TRUNCATE)");
}

void KernelFiles::dirty_path(const std::string& path) {
    if (volume_ && !path.starts_with(IPA_SCOPE_PREFIX)) volume_->dirty.insert(path);
}
// A rename, link or unlink is in memory until the next commit, but write(2) puts contents into the file on the PC at once.
// When this program is stopped in between, a database would have rows about files that still have their old names. No App
// can see that on a device: there the kernel goes on when a process is killed, and APFS keeps the order when it does not.
// So the names are saved before the next contents are written.
void KernelFiles::names_changed() {
    if (volume_) volume_->moved = true;
}
void KernelFiles::save_names_before_write(Node& n) {
    if (!volume_ || !volume_->moved || !n.data_volume || n.picked) return;
    volume_->moved = false; // an error is reported at the next close or fsync, which tries again
    flush_volume(&n, false, 0, 0);
}
void KernelFiles::dirty_names(const Node& n) {
    dirty_path(n.path);
    if (n.links > 1)
        for (const auto& [path, node] : nodes_) if (node.get() == &n) dirty_path(path);
}
void KernelFiles::drop_name(const std::shared_ptr<Node>& n, const std::string& removed) {
    if (n->links <= 1) return;
    --n->links;
    if (n->path == removed)
        for (const auto& [path, node] : nodes_)
            if (node == n) { n->path = path; break; }
    n->changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    dirty_names(*n);
}
void KernelFiles::prepare_file(Node& n) {
    if (!volume_ || !n.data_volume || n.directory || n.symlink || n.storage) return;
    Statement token(volume_->db, "SELECT lower(hex(randomblob(16)))");
    if (!token.next()) throw std::runtime_error("payload identity unavailable");
    auto payload = token.text(0);
    const auto path = volume_->directory / payload;
    auto storage = std::make_shared<DataFile>(path, true);
    try {
        if (!n.bytes.empty()) storage->write(0, n.bytes.data(), n.bytes.size());
    } catch (...) {
        // A refused/partial write must not make a later save reuse this image.
        // Close and discard only the new payload; the vnode still owns its bytes.
        storage.reset();
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        throw;
    }
    n.payload = std::move(payload);
    n.storage = std::move(storage);
    std::vector<uint8_t>().swap(n.bytes);
    dirty_path(n.path);
}
bool KernelFiles::flush_volume(Node* only, bool durable, uint64_t first_page, uint64_t end_page) {
    // Caller owns the fd table or is preparing exec.
    if (!volume_) return true;
    const HoldTrace::Timed timed{"volume flush"};
    auto& store = *volume_;
    sqlite3* db = store.db;
    try {
    auto flush_file = [&](Node& n) {
        if (!n.storage) return;
        // xnu vm_map_msync passes the mapped object offset and length to
        // vm_object_sync. Do not publish other fastmem pages during msync.
        // A newly externalized, unrelated file still needs its whole image.
        const auto start = only == &n ? first_page : 0;
        const auto end = n.picked && !n.picked_write_mapping ? 0 : only == &n ? end_page : UINT64_MAX;
        for (auto it = n.shared_pages.lower_bound(start); it != n.shared_pages.end() && it->first < end; ++it) {
            const auto& [at, page] = *it;
            if (at < n.size()) n.storage->write(at, page->data(), std::min<uint64_t>(16384, n.size() - at));
        }
        if (durable) n.storage->flush();
    };
    // fsync/close flush the requested vnode, including an unlinked open file.
    // Process shutdown flushes all live namespace entries. Metadata remains
    // transactional, but another large file's payload is not recopied/flushed.
    if (only) flush_file(*only);
    else {
        for (const auto& [_, n] : nodes_) flush_file(*n);
        for (const auto& n : namespace_->detached_picks) flush_file(*n);
        std::erase_if(namespace_->detached_picks, [](const auto& n) {
            return std::none_of(n->shared_pages.begin(), n->shared_pages.end(),
                                [](const auto& page) { return page.second.use_count() > 1; });
        });
    }
    // ARM64 fastmem writes bypass the syscall layer. Its mapped vnodes
    // are candidates for each explicit durability boundary.
    for (const auto& weak : mapped_files_) if (auto n = weak.lock()) {
        if (n->picked || (only && only != n.get())) continue;
        auto it = nodes_.find(n->path);
        if (it != nodes_.end() && it->second == n) store.dirty.insert(n->path);
    }
    if (store.dirty.empty()) {
        if (durable && store.unsynced) {
            // A failed checkpoint leaves deferred commits pending for the next save.
            sql(db, "PRAGMA wal_checkpoint(FULL)");
            store.unsynced = false;
        }
        return true;
    }
        if (sqlite3_get_autocommit(db)) sql(db, durable ? "PRAGMA synchronous=FULL; BEGIN IMMEDIATE" : "PRAGMA synchronous=NORMAL; BEGIN IMMEDIATE");
        if (!store.writes) store.writes = std::make_unique<VolumeWrites>(db);
        auto& [remove, remove_link, save_link, save, attr, birth, flags, times] = *store.writes;
        // Remove every old name before inserting renamed nodes. The inode
        // uniqueness constraint then also covers renames onto existing files.
        for (const auto& path : store.dirty) {
            remove.bind(1, path); remove.execute();
            remove_link.bind(1, path); remove_link.execute();
        }
        for (const auto& path : store.dirty) {
            auto it = nodes_.find(path);
            if (it == nodes_.end() || !it->second->data_volume || it->second->picked) continue;
            auto& n = *it->second;
            if (n.socket) continue; // the path of a local socket, unlinked before every bind
            if (n.path != path) {
                save_link.bind(1, path); save_link.bind(2, n.path); save_link.execute();
                continue;
            }
            const bool had_storage = bool(n.storage);
            if (!n.fifo) prepare_file(n);
            if (!had_storage && n.storage) flush_file(n);
            else if (!n.storage && !n.shared_pages.empty()) n.read_bytes(0, n.bytes.data(), n.size());
            save.bind(1, path); save.integer(2,n.inode); save.integer(3,n.fifo ? 3 : n.symlink ? 2 : n.directory); save.integer(4,n.mode);
            save.integer(5,n.uid); save.integer(6,n.gid); save.integer(7,n.created_ns);
            save.integer(8,n.changed_ns); save.integer(9,n.mtime);
            save.blob(10,n.symlink ? std::vector<uint8_t>(n.link.begin(), n.link.end()) : n.bytes);
            save.bind(11,n.payload); save.execute();
            if (n.flags) {
                flags.bind(1, path);
                flags.integer(2, n.flags);
                flags.execute();
            }
            if (n.birth_time) {
                birth.bind(1, path);
                birth.integer(2, (*n.birth_time)[0]);
                birth.integer(3, (*n.birth_time)[1]);
                birth.execute();
            }
            if (n.access_time || n.modification_time) {
                const auto access = n.access_time.value_or(n.stat_time());
                const auto modified = n.modification_time.value_or(n.stat_time());
                times.bind(1, path);
                times.integer(2, access[0]);
                times.integer(3, access[1]);
                times.integer(4, modified[0]);
                times.integer(5, modified[1]);
                times.execute();
            }
            for (const auto& [name,value] : n.xattrs) {
                attr.bind(1,path); attr.bind(2,name); attr.blob(3,value); attr.execute();
            }
        }
        sql(db, "COMMIT");
        store.dirty.clear();
        store.moved = false;
        store.unsynced = !durable;
        return true;
    } catch (const std::exception& e) {
        store.writes.reset(); // a failed bind or step may have left a statement active
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        std::fprintf(stderr, "[vfs] application data commit failed: %s\n", e.what());
        return false;
    }
}
bool KernelFiles::save_data_volume() {
    std::lock_guard lock(mutex_);
    return flush_volume();
}
}
