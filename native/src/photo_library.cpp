#include "photo_library.h"
#include "alert.h"
#include "bundle.h"
#include "guest_process.h"
#include "host_names.h"
#include "../guest/shim/photo_bridge.h"
#define NOMINMAX
#include <windows.h>
#define BOOST_ALL_NO_LIB // its source is in display_settings.cpp
#include <boost/json.hpp>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <utility>

namespace ipa {
namespace fs = std::filesystem;
namespace json = boost::json;
using namespace std::chrono_literals;

std::wstring usage_description(const Process& app, const char* key) {
    if (!app.bundle) return {};
    std::vector<std::string> files;
    for (std::string language : app.opts.languages) { // zh-Hans-CN: zh-Hans-CN.lproj, zh-Hans.lproj, zh.lproj
        for (;; language.resize(language.rfind('-'))) {
            files.push_back(language + ".lproj/InfoPlist.strings");
            if (language == "zh-Hans") files.push_back("zh_CN.lproj/InfoPlist.strings");
            if (language.find('-') == language.npos) break;
        }
        break; // only the first one: the App may have no words in it, but then these are the ones of Info.plist
    }
    files.push_back("Info.plist");
    for (const auto& file : files) {
        try {
            if (const auto data = app.bundle->read(file)) {
                const auto values = read_info_plist(*data);
                if (const auto it = values.find(key); it != values.end() && !it->second.empty()) return wide(it->second);
            }
        } catch (const std::exception&) {} // old text files; the next one has it in another language
    }
    return {};
}

namespace {
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE h) : value(h) {}
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept { std::swap(value, other.value); return *this; }
    ~Handle() { if (open()) CloseHandle(value); }
    bool open() const { return value != INVALID_HANDLE_VALUE; }
};

constexpr int64_t k1601 = 116'444'736'000'000'000; // in units of 100 ns before 1970
int64_t nanoseconds(FILETIME time) {
    return (int64_t(uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime) - k1601) * 100;
}
FILETIME file_time(int64_t ns) {
    const uint64_t ticks = uint64_t(ns / 100 + k1601);
    return {DWORD(ticks), DWORD(ticks >> 32)};
}

// What the photo library of iOS takes, by the names that such files have on a PC. 0 for anything else.
uint32_t kind_of(const std::wstring& name) {
    const size_t dot = name.rfind(L'.');
    if (dot == name.npos) return 0;
    const wchar_t* extension = name.c_str() + dot + 1;
    const auto one_of = [&](std::initializer_list<const wchar_t*> all) {
        return std::any_of(all.begin(), all.end(), [&](const wchar_t* each) { return !_wcsicmp(each, extension); });
    };
    if (one_of({L"jpg", L"jpeg", L"jpe", L"jfif", L"png", L"heic", L"heif", L"hif", L"gif", L"webp", L"avif", L"tif", L"tiff", L"bmp",
                L"dng", L"arw", L"cr2", L"cr3", L"nef", L"nrw", L"orf", L"pef", L"raf", L"rw2", L"srw"})) return IPAPhotoPicture;
    return one_of({L"mov", L"mp4", L"m4v", L"3gp", L"3g2"}) ? IPAPhotoVideo : 0;
}

struct Found {
    std::string name;
    uint64_t size;
    int64_t modified;
    uint32_t kind;
};

void append(std::vector<uint8_t>& records, const Found& file) {
    const IPAPhotoFile head{file.size, file.modified, uint32_t(file.name.size()), file.kind};
    const auto* bytes = reinterpret_cast<const uint8_t*>(&head);
    records.insert(records.end(), bytes, bytes + sizeof head);
    records.insert(records.end(), file.name.begin(), file.name.end());
    records.resize((records.size() + 7) & ~size_t(7));
}

constexpr size_t kMostFiles = 20'000; // of one list; more of them are left out, the oldest ones
constexpr int kDeepest = 8;           // folders below the folder

// False when `folder` cannot be read to its end. One below it that cannot be read is left out.
bool collect(const std::wstring& folder, const std::wstring& below, int depth, const std::function<bool()>& stopping, std::vector<Found>& out) {
    WIN32_FIND_DATAW data;
    const HANDLE search = FindFirstFileExW((folder + L"\\" + below + L"*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr,
                                           FIND_FIRST_EX_LARGE_FETCH);
    if (search == INVALID_HANDLE_VALUE) return false;
    do {
        if (stopping()) break;
        const std::wstring name = data.cFileName;
        if (name == L"." || name == L".." || (data.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth < kDeepest && !(data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) collect(folder, below + name + L"\\", depth + 1, stopping, out);
            continue;
        }
        const uint32_t kind = kind_of(name);
        const uint64_t size = uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow;
        if (!kind || !size || (data.dwFileAttributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS))) continue; // still in a cloud
        std::string path = utf8(below + name);
        if (wide(path) != below + name) continue; // no way back from this name
        std::replace(path.begin(), path.end(), '\\', '/');
        out.push_back({std::move(path), size, nanoseconds(data.ftLastWriteTime), kind});
    } while (FindNextFileW(search, &data));
    const DWORD end = GetLastError();
    FindClose(search);
    SetLastError(end);
    return end == ERROR_NO_MORE_FILES && !stopping();
}

// What a run that was stopped has left behind. Another one may still write its own: then it is open.
void remove_leftovers(const fs::path& folder) {
    WIN32_FIND_DATAW data;
    const HANDLE search = FindFirstFileW((folder / L"~*-*.partial").c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = data.cFileName;
        if (name.find_first_not_of(L"0123456789-", 1) != name.size() - 8) continue;
        Handle(CreateFileW((folder / name).c_str(), DELETE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
    } while (FindNextFileW(search, &data));
    FindClose(search);
}

// Empty when the folder is not there.
std::vector<uint8_t> folder_identity(const fs::path& path) {
    const Handle folder(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    BY_HANDLE_FILE_INFORMATION about;
    if (!folder.open() || !GetFileInformationByHandle(folder.value, &about) || !(about.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return {};
    FILE_ID_INFO id{};
    static_assert(sizeof id == sizeof IPAPhotoList::folder);
    if (!GetFileInformationByHandleEx(folder.value, FileIdInfo, &id, sizeof id)) { // not every file system has it
        id.VolumeSerialNumber = about.dwVolumeSerialNumber;
        const uint64_t number = uint64_t(about.nFileIndexHigh) << 32 | about.nFileIndexLow;
        std::memcpy(id.FileId.Identifier, &number, sizeof number);
    }
    const auto* bytes = reinterpret_cast<const uint8_t*>(&id);
    return {bytes, bytes + sizeof id};
}

uint64_t place_of(const fs::path& folder) {
    std::wstring text = folder.wstring();
    CharLowerBuffW(text.data(), DWORD(text.size()));
    uint64_t hash = 14695981039346656037ull; // FNV-1a
    for (const wchar_t c : text) hash = (hash ^ c) * 1099511628211ull;
    return hash;
}

std::wstring in_quotes(const std::string& app) { return L"“" + wide(app) + L"”"; }

// What the App says it wants the library for.
std::wstring purpose(const Process& app, bool add_only) {
    return usage_description(app, add_only ? "NSPhotoLibraryAddUsageDescription" : "NSPhotoLibraryUsageDescription");
}
}

struct PhotoLibrary::Open {
    std::string name;
    Handle file;
};

struct PhotoLibrary::Saved {
    std::string name;
    fs::path partial;
    Handle file;
};

struct PhotoLibrary::Watch {
    std::thread thread;
    HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::mutex mutex;
    std::function<void()> changed;
    ~Watch() {
        SetEvent(stop);
        while (thread.joinable() && WaitForSingleObject(thread.native_handle(), 20) == WAIT_TIMEOUT) CancelSynchronousIo(thread.native_handle());
        if (thread.joinable()) thread.join();
        CloseHandle(stop);
    }
    void tell() {
        std::lock_guard lock(mutex);
        if (changed) changed();
    }
    void run(const std::wstring& folder) {
        // A drive that is taken out, or a folder that is moved away and back, ends a watch.
        for (bool again = false; again ? WaitForSingleObject(stop, 3000) == WAIT_TIMEOUT : true; again = true) {
            const HANDLE changes = FindFirstChangeNotificationW(folder.c_str(), TRUE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                                                FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
            if (changes == INVALID_HANDLE_VALUE) continue;
            if (again) tell();
            const HANDLE either[]{stop, changes};
            for (bool well = true; well && WaitForMultipleObjects(2, either, FALSE, INFINITE) == WAIT_OBJECT_0 + 1;) {
                // Files come over in many steps. Tell of them once it has been quiet for a moment, but not after a long time.
                const auto since = GetTickCount64();
                do well = FindNextChangeNotification(changes);
                while (well && GetTickCount64() - since < 5000 && WaitForMultipleObjects(2, either, FALSE, 700) == WAIT_OBJECT_0 + 1);
                tell();
            }
            FindCloseChangeNotification(changes);
        }
    }
};

// A call that may wait for a drive or for the network. When the App is gone Windows is told to give it up.
struct PhotoLibrary::Working {
    PhotoLibrary& photos;
    HANDLE thread = nullptr;
    explicit Working(PhotoLibrary& p) : photos(p) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
        std::lock_guard lock(photos.working_mutex_);
        photos.working_.push_back(thread);
    }
    ~Working() {
        {
            std::lock_guard lock(photos.working_mutex_);
            std::erase(photos.working_, thread);
        }
        CloseHandle(thread);
    }
    bool stopping() const {
        std::lock_guard lock(photos.working_mutex_);
        return photos.stopping_;
    }
};
constexpr int64_t kInterrupted = -4; // EINTR

void PhotoLibrary::stop() {
    // One cancels only what a thread waits for at that moment, and it may be about to ask the drive for something.
    for (int turn = 0; turn < 100; ++turn) {
        {
            std::lock_guard lock(working_mutex_);
            stopping_ = true;
            if (working_.empty()) return;
            for (const HANDLE thread : working_) CancelSynchronousIo(thread);
        }
        std::this_thread::sleep_for(20ms);
    }
}

PhotoLibrary::PhotoLibrary(Process& app, SystemAlerts& alerts, std::function<void(std::chrono::milliseconds)> start)
    : app_(app), alerts_(alerts), start_(std::move(start)), folder_(fs::path(app.opts.photo_folder).make_preferred()), store_(app.opts.device_state / "photo-access.json") {}
PhotoLibrary::~PhotoLibrary() = default;

// --- Whether the App may use it ----------------------------------------------------------------------------------
static std::string access_key(const Process& app, bool add_only) { return app.bundle_identifier + (add_only ? "/add" : ""); }

// None when the file is there but cannot be read now; then nothing is written either.
static std::optional<json::object> read_store(const fs::path& path) {
    const Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (!file.open()) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return json::object();
        return {};
    }
    std::string text(1 << 20, 0);
    DWORD got = 0;
    if (!ReadFile(file.value, text.data(), DWORD(text.size()), &got, nullptr)) return {};
    text.resize(got);
    boost::system::error_code failure;
    const auto value = json::parse(text, failure);
    return !failure && value.is_object() ? value.as_object() : json::object();
}

PhotoLibrary::State PhotoLibrary::stored(bool add_only) const {
    const auto all = read_store(store_);
    const auto* answer = all ? all->if_contains(access_key(app_, add_only)) : nullptr;
    if (answer && answer->is_string()) {
        if (answer->as_string() == "allow") return State::Allowed;
        if (answer->as_string() == "deny") return State::Denied;
    }
    return State::Unknown;
}

void PhotoLibrary::store(bool add_only, bool allowed) {
    // Another App may be asking at the same time.
    const Handle turn(CreateMutexW(nullptr, FALSE, (L"Local\\IPAWorkbench-photo-access-" + std::to_wstring(place_of(store_))).c_str()));
    if (turn.value) WaitForSingleObject(turn.value, 5000);
    struct Release {
        HANDLE mutex;
        ~Release() { if (mutex) ReleaseMutex(mutex); }
    } release{turn.value};
    auto all = read_store(store_);
    if (!all) {
        std::fprintf(stderr, "[photos] the answers of the user cannot be read: Windows error %lu\n", GetLastError());
        return;
    }
    (*all)[access_key(app_, add_only)] = allowed ? "allow" : "deny";
    const auto text = json::serialize(*all);
    auto partial = store_;
    partial += L"." + std::to_wstring(GetCurrentProcessId()) + L".new";
    bool written;
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        out << text;
        out.flush();
        written = out.good();
    }
    if (!written || !MoveFileExW(partial.c_str(), store_.c_str(), MOVEFILE_REPLACE_EXISTING))
        std::fprintf(stderr, "[photos] the answer of the user cannot be stored: Windows error %lu\n", GetLastError());
}

PhotoLibrary::State PhotoLibrary::access(bool add_only) {
    if (app_.opts.photo_access == PhotoAccess::Deny) return State::Denied;
    if (app_.opts.photo_access == PhotoAccess::Allow) return State::Allowed;
    std::lock_guard lock(mutex_);
    const auto one = [&](bool add) {
        if (!answers_[add]) answers_[add] = stored(add);
        return *answers_[add];
    };
    if (add_only && one(false) == State::Allowed) return State::Allowed;
    return one(add_only);
}

PhotoLibrary::State PhotoLibrary::ask(bool add_only, std::function<void()> answered) {
    const State state = access(add_only);
    bool waits = false, first = false;
    {
        std::lock_guard lock(mutex_);
        for (auto& question : questions_)
            if (question.add_only == add_only) {
                question.answered = std::move(answered);
                return State::Unknown;
            }
        if (state == State::Unknown) {
            questions_.push_back({add_only, std::move(answered)});
            waits = true;
            first = questions_.size() == 1;
        }
    }
    if (first) next_question();
    return waits ? State::Unknown : state;
}

void PhotoLibrary::next_question() {
    bool add_only;
    {
        std::lock_guard lock(mutex_);
        if (questions_.empty()) return;
        add_only = questions_.front().add_only;
    }
    const bool zh = chinese();
    const std::wstring app = in_quotes(app_.display_name.empty() ? app_.bundle_identifier : app_.display_name), reason = purpose(app_, add_only);
    Alert::Page page;
    page.heading = add_only ? (zh ? app + L"想把图片和视频存到照片库" : app + L" would like to add to your photos")
                            : (zh ? app + L"想访问你的照片" : app + L" would like to access your photos");
    if (!reason.empty()) page.message = reason + L"\n\n";
    page.message += add_only ? (zh ? L"应用保存的图片和视频会放在这台电脑的这个文件夹里：" : L"What it saves appears in this folder of the PC:")
                             : (zh ? L"它只能看到这个文件夹里的图片和视频，看不到这台电脑上的其他文件：" : L"It can see the pictures and videos of this folder, and no other files of the PC:");
    page.message += L"\n" + folder_.wstring();
    page.buttons = zh ? std::vector<std::wstring>{L"允许", L"不允许"} : std::vector<std::wstring>{L"Allow", L"Don’t allow"};
    page.escape = page.preferred = 1; // whoever is typing when it comes up has not allowed anything
    auto alert = alerts_.show(std::move(page), [this, add_only, zh](int button) -> std::optional<Alert::Page> {
        bool waiting;
        { std::lock_guard lock(mutex_); waiting = allowed_now_; }
        if (waiting) { // the second page: the App goes on, with the pictures that are there
            finish_question();
            return {};
        }
        if (button >= 0) {
            std::lock_guard lock(mutex_);
            store(add_only, button == 0);
        }
        // Without an answer it is not remembered: the window of the App was closed, or nobody can answer.
        { std::lock_guard lock(mutex_); answers_[add_only] = button == 0 ? State::Allowed : State::Denied; }
        std::fprintf(stderr, "[photos] %s: %s\n", add_only ? "adding" : "access", button == 0 ? "allowed" : button == 1 ? "not allowed" : "no answer");
        if (button) {
            finish_question();
            return {};
        }
        bool wait_for_them = false;
        {
            std::lock_guard lock(mutex_);
            if (!add_only) {
                restarts_ = 0;
                if (started_ && !imports_) ready_ = false; // it runs only for what the App saves
                allowed_now_ = wait_for_them = !ready_;
            }
        }
        start_folder(0ms);
        if (!wait_for_them) {
            finish_question();
            return {};
        }
        Alert::Page wait;
        wait.heading = zh ? L"正在准备照片库…" : L"Getting your photos ready…";
        wait.message = zh ? L"正在把文件夹里的图片和视频导入这个应用的照片库，第一次会比较慢。" : L"The pictures and videos of the folder go into the photo library of this App. The first time takes longer.";
        wait.buttons = {zh ? L"不等待，先继续" : L"Go on without waiting"};
        wait.escape = 0;
        wait.progress = true;
        return wait;
    });
    std::lock_guard lock(mutex_);
    if (alert) waiting_ = std::move(alert);
}

void PhotoLibrary::finish_question() {
    std::function<void()> answered;
    {
        std::lock_guard lock(mutex_);
        allowed_now_ = false;
        waiting_ = nullptr;
        if (questions_.empty()) return;
        answered = std::move(questions_.front().answered);
        questions_.pop_front();
    }
    answered();
    next_question();
}

// --- The job that carries the files over -------------------------------------------------------------------------
void PhotoLibrary::start_folder(std::chrono::milliseconds delay) {
    bool running;
    {
        std::lock_guard lock(mutex_);
        running = std::exchange(started_, true);
    }
    if (!running) return start_(delay);
    std::lock_guard lock(files_mutex_); // it asks again what the App may do
    if (watch_) watch_->tell();
}

void PhotoLibrary::library_started() {
    {
        std::lock_guard lock(mutex_);
        if (restarts_ > 3) return; // it does not work in this run
    }
    // An App that opens the library while it starts is not to share the processor with this.
    if (access(false) == State::Allowed || access(true) == State::Allowed) start_folder(2s);
}

void PhotoLibrary::folder_ended(bool failed) {
    {
        std::lock_guard lock(files_mutex_);
        if (watch_) { std::lock_guard each(watch_->mutex); watch_->changed = nullptr; }
        open_ = nullptr;
        saved_.clear();
    }
    bool again;
    {
        std::lock_guard lock(mutex_);
        carrying_ = false;
        carried_ = {};
        again = failed && ++restarts_ <= 3;
        if (!again) started_ = false; // the next one that asks for it starts it
    }
    got_ready(); // nothing more is coming for now
    if (again) start_(5s);
}

bool PhotoLibrary::carrying() {
    std::lock_guard lock(mutex_);
    // It makes small pictures of the last ones a moment later.
    return started_ && (carrying_ || std::chrono::steady_clock::now() - carried_ < 10s);
}

void PhotoLibrary::progress(size_t done, size_t wanted) {
    constexpr size_t kEnough = 30; // for the first look; the rest follows while the App runs
    std::shared_ptr<Alert> waiting;
    const size_t enough = std::min(wanted, kEnough);
    {
        std::lock_guard lock(mutex_);
        if (carrying_ && !wanted) carried_ = std::chrono::steady_clock::now();
        carrying_ = wanted != 0; // 0 of 0 comes when it has looked at everything
        if (!imports_) return; // it has looked for what the App saved, and does not know yet that it may do more
        if (done < enough) {
            if (!allowed_now_) return;
            waiting = waiting_;
        }
    }
    if (done >= enough) got_ready();
    else if (waiting) waiting->progress(int(done * 100 / enough));
}

void PhotoLibrary::got_ready() {
    std::shared_ptr<Alert> waiting;
    {
        std::lock_guard lock(mutex_);
        ready_ = true;
        if (!allowed_now_) return;
        waiting = waiting_;
    }
    if (waiting) waiting->close();
    else finish_question();
}

// --- The folder --------------------------------------------------------------------------------------------------
fs::path PhotoLibrary::inside(const std::string& name) const {
    std::wstring path = wide(name);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    for (size_t at = 0; at <= path.size();) {
        const size_t end = std::min(path.find(L'\\', at), path.size());
        const std::wstring part = path.substr(at, end - at);
        if (part.empty() || part == L"." || part == L".." || part.find_first_of(L":*?\"<>|") != part.npos ||
            std::any_of(part.begin(), part.end(), [](wchar_t c) { return c < 32; })) return {};
        at = end + 1;
    }
    return folder_.wstring() + L"\\" + path;
}

bool PhotoLibrary::files(std::vector<uint8_t>& records) {
    const Working working(*this);
    if (working.stopping()) return false;
    // Also when there is nothing to read: then the user waits for nothing.
    const bool import = access(false) == State::Allowed;
    {
        std::lock_guard lock(mutex_);
        imports_ = import;
    }
    std::error_code ec;
    // Only the folder itself: where the one above it is not there, a drive is missing.
    if (!fs::exists(folder_, ec) && !fs::create_directory(folder_, ec))
        std::fprintf(stderr, "[photos] the folder cannot be made: Windows error %d\n", ec.value());
    const auto identity = folder_identity(folder_);
    std::vector<Found> found;
    if (identity.empty() || !collect(folder_.wstring(), L"", 0, [&] { return working.stopping(); }, found)) {
        if (working.stopping()) return false;
        std::fprintf(stderr, "[photos] the folder cannot be read: Windows error %lu\n", GetLastError());
        return false;
    }
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
        return a.modified != b.modified ? a.modified > b.modified : a.name < b.name;
    });
    if (found.size() > kMostFiles) found.resize(kMostFiles);
    IPAPhotoList head{uint32_t(found.size()), import, {}, place_of(folder_)};
    std::copy(identity.begin(), identity.end(), head.folder);
    records.resize(sizeof head);
    std::memcpy(records.data(), &head, sizeof head);
    for (const auto& file : found) append(records, file);
    bool first;
    {
        std::lock_guard lock(files_mutex_);
        first = folder_id_.empty();
        folder_id_ = identity;
    }
    if (first) remove_leftovers(folder_);
    return true;
}

bool PhotoLibrary::gone(const std::string& name) {
    const Working working(*this);
    if (working.stopping()) return false;
    const auto path = inside(name);
    if (path.empty() || GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    // The folder is still the one of the list, so the name was looked up in it.
    const auto identity = folder_identity(folder_);
    if (working.stopping()) return false;
    std::lock_guard lock(files_mutex_);
    return !identity.empty() && identity == folder_id_;
}

void PhotoLibrary::watch(std::function<void()> changed) {
    std::lock_guard lock(files_mutex_);
    if (!watch_) {
        watch_ = std::make_unique<Watch>();
        watch_->changed = std::move(changed);
        watch_->thread = std::thread([watch = watch_.get(), folder = folder_.wstring()] { watch->run(folder); });
        return;
    }
    std::lock_guard each(watch_->mutex);
    watch_->changed = std::move(changed);
}

int64_t PhotoLibrary::read(const std::string& name, uint64_t size, int64_t modified, uint64_t offset, void* bytes, size_t count) {
    const Working working(*this);
    if (working.stopping()) return kInterrupted;
    std::lock_guard lock(files_mutex_);
    if (!open_ || open_->name != name) {
        open_ = nullptr;
        const auto path = inside(name);
        if (path.empty()) return -22; // EINVAL
        // Not while somebody still writes it.
        Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!file.open()) return darwin_error(GetLastError());
        open_ = std::make_unique<Open>(Open{name, std::move(file)});
    }
    const HANDLE file = open_->file.value;
    BY_HANDLE_FILE_INFORMATION now;
    OVERLAPPED at{};
    at.Offset = DWORD(offset);
    at.OffsetHigh = DWORD(offset >> 32);
    DWORD got = 0;
    int64_t result;
    if (!GetFileInformationByHandle(file, &now)) result = darwin_error(GetLastError());
    else if ((uint64_t(now.nFileSizeHigh) << 32 | now.nFileSizeLow) != size || nanoseconds(now.ftLastWriteTime) != modified) result = -70; // ESTALE
    else if (offset >= size) result = 0;
    else if (!ReadFile(file, bytes, DWORD(count), &got, &at)) result = darwin_error(GetLastError());
    else result = got;
    if (result <= 0 || offset + uint64_t(result) >= size) open_ = nullptr;
    return result;
}

int64_t PhotoLibrary::begin(const std::string& name) {
    const Working working(*this);
    if (working.stopping()) return kInterrupted;
    if (!kind_of(windows_name(name))) return -79; // EFTYPE. No program and no link gets into the folder of the user.
    std::lock_guard lock(files_mutex_);
    auto saved = std::make_unique<Saved>();
    saved->name = name;
    saved->partial = folder_ / (L"~" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(saved_.size()) + L".partial");
    // Without the handle Windows removes it, also when this process dies.
    saved->file = Handle(CreateFileW(saved->partial.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_HIDDEN, nullptr));
    if (!saved->file.open()) return darwin_error(GetLastError());
    FILE_DISPOSITION_INFO gone{TRUE};
    SetFileInformationByHandle(saved->file.value, FileDispositionInfo, &gone, sizeof gone);
    saved_.push_back(std::move(saved));
    return int64_t(saved_.size()) - 1;
}

int64_t PhotoLibrary::write(uint32_t file, const void* bytes, size_t size) {
    const Working working(*this);
    if (working.stopping()) return kInterrupted;
    std::lock_guard lock(files_mutex_);
    if (file >= saved_.size() || !saved_[file]) return -9; // EBADF
    DWORD put = 0;
    if (!WriteFile(saved_[file]->file.value, bytes, DWORD(size), &put, nullptr) || put != size) return darwin_error(GetLastError());
    return put;
}

int64_t PhotoLibrary::keep(uint32_t number, int64_t modified, std::vector<uint8_t>& record) {
    const Working working(*this);
    std::lock_guard lock(files_mutex_);
    if (number >= saved_.size() || !saved_[number]) return -9;
    const auto saved = std::move(saved_[number]);
    if (working.stopping()) return kInterrupted; // the next run brings it over
    const HANDLE file = saved->file.value;
    const FILETIME time = file_time(modified);
    LARGE_INTEGER size{};
    FILE_DISPOSITION_INFO stays{FALSE};
    FILE_BASIC_INFO basic{};
    basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (!GetFileSizeEx(file, &size) || !FlushFileBuffers(file) || !SetFileInformationByHandle(file, FileBasicInfo, &basic, sizeof basic) ||
        !SetFileInformationByHandle(file, FileDispositionInfo, &stays, sizeof stays))
        return darwin_error(GetLastError());
    SetFileTime(file, nullptr, nullptr, &time); // some file systems do not have every date
    FILETIME kept{};
    GetFileTime(file, nullptr, nullptr, &kept); // the file system may round it
    saved->file = {};
    const fs::path path = unused_name(folder_, windows_name(saved->name));
    if (!MoveFileExW(saved->partial.c_str(), path.c_str(), 0)) {
        const DWORD error = GetLastError();
        DeleteFileW(saved->partial.c_str());
        return darwin_error(error);
    }
    const std::wstring name = path.filename().wstring();
    append(record, {utf8(name), uint64_t(size.QuadPart), nanoseconds(kept), kind_of(name)});
    return int64_t(record.size());
}

int64_t PhotoLibrary::drop(uint32_t file) {
    std::lock_guard lock(files_mutex_);
    if (file >= saved_.size() || !saved_[file]) return -9;
    saved_[file] = nullptr;
    return 0;
}
}
