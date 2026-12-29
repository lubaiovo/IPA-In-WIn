// Included by the owned volume probe after its bootstrap helpers. This
// hooks only its own SQLite WAL file and forwards every ordinary I/O call.
struct OwnedWalSync {
    struct Counts { int calls = 0, refused = 0, succeeded = 0; };
    Counts counts;
    int refuse = 0;

    OwnedWalSync() {
        vfs_ = sqlite3_vfs_find(nullptr);
        check(vfs_ && vfs_->xOpen && !active_, "file probe needs the normal Windows SQLite VFS");
        original_open_ = vfs_->xOpen;
        active_ = this;
        vfs_->xOpen = &open;
    }
    ~OwnedWalSync() {
        if (wal_) std::abort();
        vfs_->xOpen = original_open_;
        active_ = nullptr;
    }
    OwnedWalSync(const OwnedWalSync&) = delete;
    OwnedWalSync& operator=(const OwnedWalSync&) = delete;

private:
    sqlite3_vfs* vfs_ = nullptr;
    int (*original_open_)(sqlite3_vfs*, sqlite3_filename, sqlite3_file*, int, int*) = nullptr;
    sqlite3_file* wal_ = nullptr;
    const sqlite3_io_methods* original_io_ = nullptr;
    sqlite3_io_methods local_io_{};
    static inline OwnedWalSync* active_ = nullptr;

    static int open(sqlite3_vfs* vfs, sqlite3_filename file, sqlite3_file* handle, int flags, int* actual) {
        auto& self = *active_;
        int result = self.original_open_(vfs, file, handle, flags, actual);
        if (result != SQLITE_OK || !(flags & SQLITE_OPEN_WAL) || !file ||
            !std::string_view(file).ends_with("volume.sqlite3-wal")) return result;
        if (self.wal_ || !handle->pMethods || !handle->pMethods->xSync || !handle->pMethods->xClose) std::abort();
        self.wal_ = handle;
        self.original_io_ = handle->pMethods;
        self.local_io_ = *self.original_io_;
        self.local_io_.xClose = &close;
        self.local_io_.xSync = &sync;
        handle->pMethods = &self.local_io_;
        return result;
    }
    static int close(sqlite3_file* handle) {
        auto& self = *active_;
        if (handle != self.wal_) std::abort();
        handle->pMethods = self.original_io_;
        self.wal_ = nullptr;
        self.original_io_ = nullptr;
        return handle->pMethods->xClose(handle);
    }
    static int sync(sqlite3_file* handle, int flags) {
        auto& self = *active_;
        if (handle != self.wal_) std::abort();
        ++self.counts.calls;
        if (self.refuse) {
            --self.refuse;
            ++self.counts.refused;
            return SQLITE_IOERR_FSYNC;
        }
        const int result = self.original_io_->xSync(handle, flags);
        if (result == SQLITE_OK) ++self.counts.succeeded;
        return result;
    }
};

namespace owned_checkpoints {
constexpr std::string_view active = "10-active.bin", periodic = "20-autosave.bin", fixed = "30-untouched.bin";
constexpr const char* id = "org.owned.volume.checkpoint";
struct Case { const char* name; bool inject, additional; };
constexpr Case cases[] = {{"plain", false, false}, {"retry", true, false}, {"timed-updates", true, true}};
struct Values {
    std::vector<uint8_t> old = pattern(911, 15);
    std::vector<uint8_t> old_periodic = pattern(411, 31);
    std::vector<uint8_t> background = pattern(515, 69);
    std::vector<uint8_t> newer = pattern(73017, 83);
    std::vector<uint8_t> latest_periodic = pattern(13731, 121);
};
using Tokens = std::array<std::string, 3>;

// Read only the fixture's main SQLite image, without a companion WAL file.
// Copy while the test thread is idle; there are no competing writers.
Tokens main_image(const fs::path& database, const fs::path& copy, const Session& s) {
    check(fs::copy_file(database, copy), "could not snapshot the owned main database");
    sqlite3* raw = nullptr;
    const auto filename = copy.u8string();
    const int rc = sqlite3_open_v2(reinterpret_cast<const char*>(filename.c_str()), &raw, SQLITE_OPEN_READONLY, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> conn(raw, sqlite3_close);
    check(rc == SQLITE_OK, "could not open the independent main database image");
    sqlite3_stmt* raw_stmt = nullptr;
    const int ready = sqlite3_prepare_v2(raw, "SELECT payload FROM nodes WHERE path=?", -1, &raw_stmt, nullptr);
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(raw_stmt, sqlite3_finalize);
    check(ready == SQLITE_OK, "could not prepare the independent checkpoint read");
    Tokens result;
    unsigned i = 0;
    for (const auto name : {active, periodic, fixed}) {
        auto path = s.path(name);
        check(sqlite3_bind_text(raw_stmt, 1, path.c_str(), int(path.size()), SQLITE_TRANSIENT) == SQLITE_OK &&
              sqlite3_step(raw_stmt) == SQLITE_ROW, "could not find a fixture vnode in the checkpoint image");
        auto token = sqlite3_column_text(raw_stmt, 0);
        check(token && sqlite3_column_bytes(raw_stmt, 0) == 32, "missing saved fixture payload");
        result[i++] = reinterpret_cast<const char*>(token);
        check(sqlite3_reset(raw_stmt) == SQLITE_OK, "could not reset checkpoint query");
    }
    return result;
}

void verify_values(Session& s, const Values& v, const Case& c) {
    check(s.read(active) == v.newer && s.read(periodic) == (c.additional ? v.latest_periodic : v.old_periodic) &&
          s.read(fixed) == v.background, "active, timed, or unchanged fixture contents differ");
}

int run(bool reopen) {
    const auto root = fs::current_path() / "owned-checkpoint-fixtures";
    const Values values;
    if (reopen) {
        size_t bytes = 0;
        for (const auto& c : cases) {
            Session s(root / c.name, id);
            verify_values(s, values, c);
            bytes += values.newer.size() + values.background.size() +
                     (c.additional ? values.latest_periodic.size() : values.old_periodic.size());
        }
        std::cout << "owned-checkpoint-reopen cases=3 exact_bytes=" << bytes << "\n";
        return 0;
    }

    check(fs::create_directory(root), "run the checkpoint probe from a fresh dedicated directory");
    int total_injected = 0, zero_sync_success = 0, main_confirmed = 0, timed = 0;
    for (const auto& c : cases) {
        const auto dir = root / c.name;
        {
            Session s(dir, id);
            s.stage(active, values.old);
            s.stage(periodic, values.old_periodic);
            s.stage(fixed, values.background);
            check(s.save(), "old fixture save");
        }

        OwnedWalSync io;
        Session s(dir, id);
        const auto db = DataVolumeProbe::checkpoint_database(s.files);
        const auto before = main_image(db, dir / "main-before.db", s);
        check(s.read(active) == values.old && s.read(periodic) == values.old_periodic, "previous state was not available");
        s.stage(active, values.newer);
        check(DataVolumeProbe::defer(s.files, s.path(active)), "normal deferred save failed");
        if (c.additional) {
            s.stage(periodic, values.latest_periodic);
            check(DataVolumeProbe::defer(s.files, s.path(periodic)), "second normal deferred save failed");
            ++timed;
        }
        verify_values(s, values, c);
        const auto deferred = main_image(db, dir / "main-deferred.db", s);
        check(deferred == before, "deferred writes already reached the independent main image");
        if (c.inject) {
            io.refuse = 1;
            check(!s.save() && io.counts.refused == 1 && !io.refuse, "ordinary SQLite WAL flush error was not propagated");
            ++total_injected;
            verify_values(s, values, c);
            const auto failed = main_image(db, dir / "main-failed.db", s);
            check(failed == before, "failed WAL sync changed the previously checkpointed state");
        }
        const auto start = io.counts.succeeded;
        const bool accepted = s.save();
        const auto retry_sync = io.counts.succeeded - start;
        check(accepted, "ordinary checkpoint retry did not finish");
        const auto after = main_image(db, dir / "main-after.db", s);
        const auto pending = DataVolumeProbe::payload_tokens(s.files, {s.path(active), s.path(periodic), s.path(fixed)});
        check(after[2] == before[2] && pending[2] == before[2], "unchanged fixture payload reference moved");
        const bool wrote = after == pending;
        if (wrote) ++main_confirmed;
        if (!retry_sync) ++zero_sync_success;
        verify_values(s, values, c);
        std::cout << c.name << " injected=" << io.counts.refused << " retry_wal_sync=" << retry_sync
                  << " before_close_main_updated=" << wrote << " timed_update=" << c.additional << "\n";
    }
    std::cout << "owned-checkpoint cases=3 injected=" << total_injected << " timed_updates=" << timed
              << " success_without_wal_sync=" << zero_sync_success << " checkpointed_before_close=" << main_confirmed << "\n";
    return zero_sync_success || main_confirmed != 3 ? 2 : 0;
}
}
