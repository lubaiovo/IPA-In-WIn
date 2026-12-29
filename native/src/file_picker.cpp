#include "file_picker.h"
#include "guest_process.h"
#include "host_names.h"
#include "../guest/shim/picker_bridge.h"
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <winternl.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <thread>
#include <utility>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ntdll.lib")

namespace ipa {
namespace fs = std::filesystem;

#include "picked_folder.inc"

// A drop is a copy, never the write grant offered by the folder dialog: other programs may go on using the files, and
// it does not matter which drive they are on, or that a Desktop folder has been moved to another one with a link. But
// what the user dropped is the file or folder itself. A link in its place, or inside a dropped folder, would give the
// App something that is somewhere else.
constexpr DWORD kDropAccess = FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
constexpr DWORD kDropShare = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr size_t kMostDropped = 4096;

std::wstring DropProblem::text() const {
    const bool zh = chinese();
    std::wstring reason;
    switch (why) {
    case Content: reason = zh ? L"拖入的内容读不出来。请确认它还在、没有被其他程序占用，然后重试。" : L"What was dropped cannot be read."; break;
    case Changed: reason = zh ? L"拖动的时候文件或文件夹换过了，请重新拖一次。" : L"The file or folder changed. Please drag it again."; break;
    case Place: reason = zh ? L"只能拖入这台电脑磁盘上的文件和文件夹，不能拖入整个磁盘或网络位置。"
                            : L"Only files and folders on a drive of this PC can be dropped, not a whole drive or a network path."; break;
    case Link: reason = zh ? L"它是指向另一个位置的链接（类似快捷方式），请改拖原文件或文件夹本身。"
                           : L"It is a link to something in another place."; break;
    case Name: reason = zh ? L"这个名字太长，或含有应用不支持的字符，请改名后再拖入。"
                           : L"Its name cannot be used in the App."; break;
    case Count: reason = zh ? L"文件和文件夹太多，一次最多只能拖入 4096 个。" : L"There is too much in it: at most 4096 files and folders at a time."; break;
    case Read: {
        wchar_t words[512]{};
        FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, words, 512, nullptr);
        reason = words;
        break;
    }
    }
    return name.empty() ? reason : name + L"\n\n" + reason;
}

// `opened` with FILE_FLAG_OPEN_REPARSE_POINT, or INVALID_HANDLE_VALUE and why.
static bool drop_item(HANDLE opened, DWORD error, const std::wstring& name, uint32_t owner,
                      std::vector<DroppedFile>& files, DropProblem& problem) {
    problem = {DropProblem::Read, name, error};
    if (opened == INVALID_HANDLE_VALUE) return false;
    auto handle = own_pick(opened);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(opened, &info)) {
        problem.error = GetLastError();
        return false;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!GetFileInformationByHandleEx(opened, FileAttributeTagInfo, &tag, sizeof tag) || IsReparseTagNameSurrogate(tag.ReparseTag)) {
            problem.why = DropProblem::Link;
            return false;
        }
        // A file of a cloud drive that is not on the PC yet, or one that Windows keeps compressed. The same file again,
        // without FILE_FLAG_OPEN_REPARSE_POINT: its data then comes when it is read.
        const HANDLE whole = ReOpenFile(opened, kDropAccess, kDropShare, FILE_FLAG_BACKUP_SEMANTICS);
        if (whole == INVALID_HANDLE_VALUE) {
            problem.error = GetLastError();
            return false;
        }
        handle = own_pick(whole);
    }
    if (files.size() >= kMostDropped) {
        problem = {DropProblem::Count};
        return false;
    }
    if (component_error(name)) {
        problem.why = DropProblem::Name;
        return false;
    }
    // sys/syslimits.h NAME_MAX counts bytes, Windows counts UTF-16 units: 86 Chinese characters are too many there.
    auto text = utf8(name);
    if (constexpr size_t most = 255; text.size() > most) {
        const auto dot = text.rfind('.');
        const auto ending = dot == text.npos || !dot || text.size() - dot > 32 ? std::string{} : text.substr(dot);
        size_t keep = most - ending.size();
        while (keep && (uint8_t(text[keep]) & 0xc0) == 0x80) --keep; // not inside of a character
        text = text.substr(0, keep) + ending;
    }
    const auto time = info.ftLastWriteTime;
    const auto ticks = int64_t(uint64_t(time.dwHighDateTime) << 32 | time.dwLowDateTime);
    files.push_back({std::move(handle), std::move(text), uint64_t(info.nFileSizeHigh) << 32 | info.nFileSizeLow,
                     ticks / 10'000'000 - 11'644'473'600, owner, !!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)});
    return true;
}

bool open_dropped(Process& p, const fs::path& path, std::vector<DroppedFile>& files, DropProblem& problem) {
    const auto root = path.root_path().native();
    problem = {DropProblem::Place, path.native()};
    if (root.size() != 3 || root[1] != L':' || root[2] != L'\\' || !path.has_filename()) return false;
    for (const auto& part : path.relative_path()) {
        if (component_error(part.native())) {
            problem = {DropProblem::Name, part.native()};
            return false;
        }
    }
    const auto drive = GetDriveTypeW(root.c_str());
    if (drive <= DRIVE_NO_ROOT_DIR) return false;
    // The prefix takes the path as it is, whatever its length.
    const HANDLE opened = CreateFileW((L"\\\\?\\" + path.native()).c_str(), kDropAccess, kDropShare, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    const DWORD error = GetLastError();
    // As it is spelled on the drive, not as an older program shortened it.
    auto name = path.filename().native();
    if (opened != INVALID_HANDLE_VALUE) {
        std::wstring full(32768, L'\0');
        const DWORD count = GetFinalPathNameByHandleW(opened, full.data(), DWORD(full.size()), VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
        if (count && count < full.size()) {
            full.resize(count);
            if (const auto leaf = full.substr(full.rfind(L'\\') + 1); !leaf.empty()) name = leaf;
        }
    }
    if (!drop_item(opened, error, name, 0, files, problem)) return false;
    // The volume of the device has what other Apps keep. A path of the network has no volume name to compare.
    if (drive != DRIVE_REMOTE && !separate_state(p, files.back().handle.get())) {
        files.pop_back();
        problem = {DropProblem::Place, name};
        return false;
    }
    return true;
}

// A Save operation can replace a document under the same name during a
// drag. Compare the open objects while both handles are live. Refresh
// length and modification time at release for edits to the same document.
bool confirm_dropped(Process& p, const std::vector<std::wstring>& paths, std::vector<DroppedFile>& files, DropProblem& problem) {
    if (paths.size() != files.size()) return false;
    for (size_t i = 0; i < files.size(); ++i) {
        std::vector<DroppedFile> current;
        if (p.exiting || !open_dropped(p, paths[i], current, problem)) return false;
        const auto before = files[i].handle.get(), now = current.front().handle.get();
        FILE_ID_INFO a{}, b{};
        bool same;
        if (GetFileInformationByHandleEx(before, FileIdInfo, &a, sizeof a) &&
            GetFileInformationByHandleEx(now, FileIdInfo, &b, sizeof b)) {
            same = !std::memcmp(&a, &b, sizeof a);
        } else {
            // FAT volumes need the older volume and file index pair.
            BY_HANDLE_FILE_INFORMATION x{}, y{};
            same = GetFileInformationByHandle(before, &x) && GetFileInformationByHandle(now, &y) &&
                   x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
                   x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
        }
        if (!same || files[i].directory != current.front().directory || files[i].name != current.front().name) {
            problem = {DropProblem::Changed, wide(files[i].name)};
            return false;
        }
        files[i].size = current.front().size;
        files[i].modified = current.front().modified;
    }
    return true;
}

bool expand_dropped(Process& p, std::vector<DroppedFile>& files, DropProblem& problem) {
    std::vector<uint8_t> data(65536);
    for (size_t i = 0; i < files.size(); ++i) {
        if (!files[i].directory) continue;
        // Children append to the vector, so don't keep references across drop_item.
        const HANDLE folder = files[i].handle.get();
        auto kind = FileIdBothDirectoryRestartInfo;
        while (GetFileInformationByHandleEx(folder, kind, data.data(), DWORD(data.size()))) {
            kind = FileIdBothDirectoryInfo;
            for (size_t offset = 0;;) {
                const auto* entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(data.data() + offset);
                std::wstring leaf(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
                if (leaf != L"." && leaf != L"..") {
                    if (p.exiting) return false;
                    // Below the folder that is open, whatever has become of its path.
                    UNICODE_STRING part{USHORT(leaf.size() * sizeof(wchar_t)), USHORT(leaf.size() * sizeof(wchar_t)), leaf.data()};
                    OBJECT_ATTRIBUTES object{sizeof object, folder, &part, 0}; // exactly this name
                    IO_STATUS_BLOCK io{};
                    HANDLE child = INVALID_HANDLE_VALUE;
                    const NTSTATUS status = NtCreateFile(&child, kDropAccess, &object, &io, nullptr, 0, kDropShare, FILE_OPEN,
                        FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT | FILE_OPEN_FOR_BACKUP_INTENT, nullptr, 0);
                    if (!drop_item(status < 0 ? INVALID_HANDLE_VALUE : child, status < 0 ? RtlNtStatusToDosError(status) : 0,
                                   leaf, uint32_t(i + 1), files, problem)) return false;
                }
                if (!entry->NextEntryOffset) break;
                offset += entry->NextEntryOffset;
            }
        }
        const auto error = GetLastError();
        if (error != ERROR_NO_MORE_FILES && error != ERROR_FILE_NOT_FOUND) {
            problem = {DropProblem::Read, wide(files[i].name), error};
            return false;
        }
    }
    return true;
}

// --- Kernel: from the thread of the dialog to the main run loop of the App --------------------------------------
bool Kernel::subscribe_picker(uint32_t name) {
    std::lock_guard lock(mutex_);
    auto* e = entry(name);
    if (!e || !e->receive || !e->port || e->port->receiver != this) return false;
    picker_port_ = e->port;
    return true;
}

void Kernel::wake_picker() {
    std::lock_guard lock(mutex_);
    const auto port = picker_port_.lock();
    if (port && port->active && port->receiver == this && !process_.exiting) wake_input_port(*port, "file picker");
}

namespace {
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { close(); }
    bool open() const { return value != INVALID_HANDLE_VALUE; }
    void close() {
        if (open()) CloseHandle(value);
        value = INVALID_HANDLE_VALUE;
    }
};

struct File {
    fs::path path;      // what the user chose
    std::shared_ptr<PickedFolder> folder;
    bool fresh = false; // nothing had this name
    std::string name;
    uint64_t size = 0;
    int64_t modified = 0;
    std::atomic<DWORD> error = 0;
    std::atomic_bool withdrawn = false; // the App has gone on, perhaps while Windows still reads or writes
    std::mutex mutex; // the members below
    fs::path partial; // written until the App has given all of it
    Handle handle;
    bool ended = false;

    ~File() {
        handle.close();
        if (!partial.empty()) DeleteFileW(partial.c_str());
    }
    // Without a handle Windows removes the file, also when this process dies.
    void temporary(bool yes) {
        FILE_DISPOSITION_INFO info{yes};
        SetFileInformationByHandle(handle.value, FileDispositionInfo, &info, sizeof info);
    }
    bool place() {
        std::lock_guard lock(mutex);
        if (!handle.open() || partial.empty()) return false; // the App gave nothing for it
        temporary(false);
        handle.close();
        if (!MoveFileExW(partial.c_str(), path.c_str(), fresh ? 0 : MOVEFILE_REPLACE_EXISTING)) {
            error = GetLastError();
            return false;
        }
        partial.clear();
        return true;
    }
};

// "heic", also "tar.gz". An App may declare anything as the extension of its own type.
bool plain_extension(const std::string& text) {
    return !text.empty() && text.size() <= 32 && text.front() != '.' && std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return c >= 0x80 || std::isalnum(c) || std::strchr("._-+", c);
    });
}

// The user can type a name that the list of the dialog does not show.
bool acceptable(const fs::path& path, const std::vector<std::string>& extensions) {
    if (extensions.empty()) return true;
    const std::wstring name = path.filename().wstring();
    return std::any_of(extensions.begin(), extensions.end(), [&](const std::string& extension) {
        const std::wstring end = L"." + wide(extension);
        return name.size() > end.size() &&
               CompareStringOrdinal(name.c_str() + name.size() - end.size(), int(end.size()), end.c_str(), int(end.size()), TRUE) == CSTR_EQUAL;
    });
}

const wchar_t* content_name(uint32_t content) {
    const bool zh = chinese();
    switch (content) {
    case IPAPickPictures: return zh ? L"图片" : L"Pictures";
    case IPAPickVideos: return zh ? L"视频" : L"Videos";
    case IPAPickPicturesAndVideos: return zh ? L"图片和视频" : L"Pictures and videos";
    default: return zh ? L"可选文件" : L"Files that can be chosen";
    }
}

// The App can only be told that the user cancelled. Why nothing was saved, or a file is missing, is for the user.
void tell_failure(HWND owner, bool save, const std::vector<std::shared_ptr<File>>& files) {
    std::wstring names;
    DWORD error = 0;
    for (const auto& file : files)
        if (const DWORD e = file->error) {
            if (!error) error = e;
            names += L"\n" + file->path.filename().wstring();
        }
    if (!error) return;
    wchar_t why[512]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, why, 512, nullptr);
    std::wstring text = save ? (chinese() ? L"文件没有保存到这台电脑：" : L"This was not saved on the PC:")
                             : (chinese() ? L"应用没能读取这些文件：" : L"These files cannot be read. The App did not get them:");
    text += names + L"\n\n" + why;
    if (chinese())
        text += save ? L"\n\n请换一个位置或文件名后重试。" : L"\n\n请确认文件还在、没有被其他程序占用，再重新选择。";
    std::thread([owner, save, text = std::move(text)] {
        MessageBoxW(owner, text.c_str(), save ? (chinese() ? L"保存文件" : L"Save") : (chinese() ? L"选择文件" : L"Open"), MB_OK | MB_ICONWARNING);
    }).detach();
}
}

struct FilePicker::Dialog {
    uint32_t number = 0;
    Request request;
    std::mutex mutex;
    std::condition_variable changed;
    Process* process = nullptr; // none once nobody waits for the answer
    bool answered = false, closing = false;
    bool done = true;  // no dialog is on the screen
    DWORD thread = 0;
    std::vector<std::shared_ptr<File>> files;

    void add_folder(const fs::path& path) {
        if (request.limit && files.size() >= request.limit) return;
        auto file = std::make_shared<File>();
        file->folder = std::make_shared<PickedFolder>();
        PickHandle handle;
        if (pick_root(path, handle, *file->folder)) return;
        file->path = path;
        files.push_back(std::move(file));
    }

    void add_chosen(const fs::path& path) {
        auto file = std::make_shared<File>();
        file->path = path;
        file->name = utf8(path.filename().wstring());
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
            file->size = uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow;
            const int64_t ticks = int64_t(uint64_t(data.ftLastWriteTime.dwHighDateTime) << 32 | data.ftLastWriteTime.dwLowDateTime);
            file->modified = ticks / 10'000'000 - 11'644'473'600; // from 1601 to 1970
        }
        files.push_back(std::move(file));
    }

    void add_target(const fs::path& path, bool fresh = false) {
        auto file = std::make_shared<File>();
        file->path = path;
        file->fresh = fresh;
        file->name = utf8(path.filename().wstring());
        files.push_back(std::move(file));
    }

    void add_targets(const fs::path& folder) {
        for (const auto& name : request.text) {
            fs::path path = unused_name(folder, windows_name(name));
            const auto taken = [&] { return std::any_of(files.begin(), files.end(), [&](const auto& f) { return f->path == path; }); };
            for (unsigned n = 2; taken(); ++n) path = unused_name(folder, L"(" + std::to_wstring(n) + L") " + windows_name(name));
            add_target(path, true);
        }
    }

    // `process` is only used under the mutex: ~FilePicker takes it away there.
    void finish() {
        std::lock_guard lock(mutex);
        answered = true;
        if (process && !files.empty()) std::fprintf(stderr, "[picker] %zu %s chosen\n", files.size(), files.size() == 1 ? "file" : "files");
        else if (process) std::fprintf(stderr, "[picker] cancelled\n");
        if (process) process->kernel.wake_picker();
    }

    // A dialog can only be closed from its own thread, or like a user does it. A message of ours may be in front of it.
    static void close(const std::shared_ptr<Dialog>& dialog) {
        std::thread([dialog] {
            for (int tries = 0;; ++tries) { // it may take long to come up, over a network drive that is gone
                std::unique_lock lock(dialog->mutex);
                if (dialog->changed.wait_for(lock, std::chrono::milliseconds(!tries ? 0 : tries < 200 ? 50 : 500), [&] { return dialog->done; })) return;
                if (!dialog->thread) continue;
                EnumThreadWindows(dialog->thread, [](HWND window, LPARAM) -> BOOL {
                    wchar_t name[16];
                    if ((GetWindowLongW(window, GWL_STYLE) & WS_VISIBLE) && GetClassNameW(window, name, 16) && !std::wcscmp(name, L"#32770"))
                        PostMessageW(window, WM_CLOSE, 0, 0);
                    return TRUE;
                }, 0);
            }
        }).detach();
    }

    void show(HWND owner);
};

namespace {
template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T** operator&() { return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p; }
};

std::vector<fs::path> chosen_paths(IFileDialog* box) {
    std::vector<fs::path> paths;
    const auto add = [&](IShellItem* item) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) paths.emplace_back(path);
        CoTaskMemFree(path);
    };
    Com<IFileOpenDialog> open;
    Com<IShellItemArray> items;
    if (SUCCEEDED(box->QueryInterface(IID_PPV_ARGS(&open))) && SUCCEEDED(open->GetResults(&items))) {
        DWORD count = 0;
        items->GetCount(&count);
        for (DWORD i = 0; i < count; ++i) {
            Com<IShellItem> item;
            if (SUCCEEDED(items->GetItemAt(i, &item))) add(item.p);
        }
    } else {
        Com<IShellItem> item;
        if (SUCCEEDED(box->GetResult(&item))) add(item.p);
    }
    return paths;
}

struct Events final : IFileDialogEvents {
    const FilePicker::Request& request;
    explicit Events(const FilePicker::Request& r) : request(r) {}
    // On the stack of the thread that shows the dialog, for longer than the dialog is told of it.
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        *out = id == IID_IUnknown || id == __uuidof(IFileDialogEvents) ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    STDMETHODIMP OnFileOk(IFileDialog* box) override {
        if (request.kind != IPAPickOpen && request.kind != IPAPickFolder) return S_OK;
        const auto paths = chosen_paths(box);
        std::wstring why;
        if (request.limit && paths.size() > request.limit) {
            const auto limit = std::to_wstring(request.limit);
            if (request.kind == IPAPickFolder)
                why = chinese() ? L"最多可以选择 " + limit + L" 个文件夹。" : L"You can choose up to " + limit + L" folders.";
            else
                why = chinese() ? L"最多可以选择 " + limit + L" 个文件。" : L"You can choose up to " + limit + L" files.";
        } else if (request.kind == IPAPickFolder) {
            for (const auto& path : paths) {
                PickedFolder selected;
                PickHandle handle;
                if (pick_root(path, handle, selected)) {
                    why = chinese() ? L"请选择一个本地磁盘上的文件夹，不能是快捷方式或链接，路径中也不能包含这类文件夹。"
                                    : L"Choose an accessible folder on a local disk, without links in the path.";
                    break;
                }
            }
        } else if (const auto bad = std::find_if(paths.begin(), paths.end(), [&](const auto& path) { return !acceptable(path, request.text); });
                   bad != paths.end()) {
            const auto name = bad->filename().wstring();
            why = chinese() ? L"应用不接受这种文件：" + name + L"。请选择其他文件。" : L"The App does not accept this kind of file: " + name;
        }
        if (why.empty()) return S_OK;
        HWND window = nullptr;
        Com<IOleWindow> place;
        if (SUCCEEDED(box->QueryInterface(IID_PPV_ARGS(&place)))) place->GetWindow(&window);
        MessageBoxW(window, why.c_str(), content_name(request.content), MB_OK | MB_ICONINFORMATION);
        return S_FALSE; // the dialog stays
    }
    STDMETHODIMP OnFolderChanging(IFileDialog*, IShellItem*) override { return S_OK; }
    STDMETHODIMP OnFolderChange(IFileDialog*) override { return S_OK; }
    STDMETHODIMP OnSelectionChange(IFileDialog*) override { return S_OK; }
    STDMETHODIMP OnShareViolation(IFileDialog*, IShellItem*, FDE_SHAREVIOLATION_RESPONSE*) override { return E_NOTIMPL; }
    STDMETHODIMP OnTypeChange(IFileDialog*) override { return S_OK; }
    STDMETHODIMP OnOverwrite(IFileDialog*, IShellItem*, FDE_OVERWRITE_RESPONSE*) override { return E_NOTIMPL; }
};
}

void FilePicker::Dialog::show(HWND owner) {
    const bool save = request.kind == IPAPickSave, folder = request.kind == IPAPickFolder || (save && request.text.size() != 1);
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    HRESULT result = apartment;
    std::vector<fs::path> paths;
    {
        Com<IFileDialog> box;
        if (SUCCEEDED(result))
            result = CoCreateInstance(save && !folder ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&box));
        if (SUCCEEDED(result)) {
            DWORD options = 0;
            box->GetOptions(&options);
            options |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT;
            if (folder) options |= FOS_PICKFOLDERS;
            else if (save) options |= FOS_OVERWRITEPROMPT | FOS_NOREADONLYRETURN;
            else options |= FOS_FILEMUSTEXIST | (request.limit == 1 ? 0 : FOS_ALLOWMULTISELECT);
            if (request.kind == IPAPickFolder) {
                options |= FOS_NODEREFERENCELINKS | (request.limit != 1 ? FOS_ALLOWMULTISELECT : 0);
                box->SetTitle(chinese() ? L"允许应用读取、修改和删除文件夹中的文件" : L"Allow the App to read, change and delete files in this folder");
            }
            result = box->SetOptions(options);
            // Windows keeps the last folder for each of these.
            const GUID remembered{0x5b1f3a60 + request.content + (save ? 8u : folder ? 16u : 0u), 0x7c1d, 0x4e52, {0x9a, 0x0e, 0x4b, 0x7d, 0x21, 0xc6, 0x58, 0x3f}};
            box->SetClientGuid(remembered);
            Com<IShellItem> start;
            const auto& place = request.content == IPAPickVideos ? FOLDERID_Videos : request.content ? FOLDERID_Pictures : FOLDERID_Documents;
            if (SUCCEEDED(SHGetKnownFolderItem(place, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&start)))) box->SetDefaultFolder(start.p);
            std::wstring pattern, extension, label;
            const wchar_t* every = chinese() ? L"所有文件" : L"All files";
            if (save && !folder) {
                const std::wstring name = windows_name(request.text.front());
                box->SetFileName(name.c_str());
                extension = fs::path(name).extension().wstring();
                if (extension.size() > 1) {
                    extension.erase(0, 1);
                    pattern = L"*." + extension;
                    label = extension;
                    CharUpperW(label.data());
                    const COMDLG_FILTERSPEC types[]{{label.c_str(), pattern.c_str()}, {every, L"*.*"}};
                    box->SetFileTypes(2, types);
                    box->SetDefaultExtension(extension.c_str());
                }
            } else if (!folder) {
                for (const auto& text : request.text) pattern += (pattern.empty() ? L"*." : L";*.") + wide(text);
                const COMDLG_FILTERSPEC types[]{{pattern.empty() ? every : content_name(request.content), pattern.empty() ? L"*.*" : pattern.c_str()}};
                box->SetFileTypes(1, types);
            }
            Events events(request);
            DWORD cookie = 0;
            box->Advise(&events, &cookie);
            bool closed;
            { std::lock_guard lock(mutex); closed = closing; }
            if (SUCCEEDED(result)) result = closed ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : box->Show(owner);
            if (SUCCEEDED(result)) paths = chosen_paths(box.p);
            box->Unadvise(cookie);
        }
    }
    if (FAILED(result) && result != HRESULT_FROM_WIN32(ERROR_CANCELLED))
        std::fprintf(stderr, "[picker] Windows did not show its dialog: 0x%08lx\n", static_cast<unsigned long>(result));
    {
        std::lock_guard lock(mutex);
        if (!closing && !paths.empty()) {
            if (request.kind == IPAPickFolder) {
                for (const auto& path : paths) add_folder(path);
            } else if (folder) add_targets(paths.front());
            else if (save) add_target(paths.front());
            else for (const auto& path : paths) add_chosen(path);
        }
        done = true;
        thread = 0;
        changed.notify_all();
    }
    if (SUCCEEDED(apartment)) CoUninitialize();
}

FilePicker::FilePicker(Process& process) : process_(process) {}
FilePicker::~FilePicker() {
    uint32_t last;
    { std::lock_guard lock(mutex_); closed_ = true; last = number_; }
    end(last, false);
}

std::shared_ptr<FilePicker::Dialog> FilePicker::current(uint32_t request) {
    std::lock_guard lock(mutex_);
    return dialog_ && dialog_->number == request ? dialog_ : nullptr;
}

uint32_t FilePicker::begin(Request request) {
    auto dialog = std::make_shared<Dialog>();
    dialog->process = &process_;
    std::shared_ptr<Dialog> previous;
    size_t number;
    {
        std::lock_guard lock(mutex_);
        if (dialog_ || closed_) return 0;
        dialog->number = ++number_;
        dialog_ = dialog;
        previous = std::exchange(last_, dialog);
        number = asked_;
        if (request.kind != IPAPickUnsupported) ++asked_;
    }
    if (request.kind == IPAPickOpen) std::erase_if(request.text, [](const auto& text) { return !plain_extension(text); });
    dialog->request = std::move(request);
    const auto& asked = dialog->request;
    const char* content = asked.kind == IPAPickFolder ? "folders" : asked.content == IPAPickPictures ? "pictures" : asked.content == IPAPickVideos ? "videos" :
                          asked.content == IPAPickPicturesAndVideos ? "pictures or videos" : "files";
    if (asked.kind == IPAPickUnsupported) {
        std::fprintf(stderr, "[picker] unsupported, answered as cancelled: %s\n", asked.text.empty() ? "" : asked.text.front().c_str());
        dialog->finish();
        return dialog->number;
    }
    if (asked.kind == IPAPickSave) std::fprintf(stderr, "[picker] the App saves %zu files\n", asked.text.size());
    else {
        std::string kinds;
        for (size_t i = 0; i < std::min<size_t>(asked.text.size(), 60); ++i) kinds += " " + asked.text[i];
        std::fprintf(stderr, "[picker] the App asks for %s, limit %u, %zu extensions%s%s\n", content, asked.limit, asked.text.size(),
                     kinds.empty() ? "" : ":", kinds.c_str());
    }

    const auto& options = process_.opts;
    if (asks_user()) {
        const HWND owner = static_cast<HWND>(process_.kernel.text_window.load());
        dialog->done = false;
        std::thread([dialog, owner, previous] {
            if (previous) { // the App went on while its dialog closes
                std::unique_lock lock(previous->mutex);
                previous->changed.wait_for(lock, std::chrono::seconds(10), [&] { return previous->done; });
            }
            { std::lock_guard lock(dialog->mutex); dialog->thread = GetCurrentThreadId(); }
            try {
                dialog->show(owner);
            } catch (const std::exception& failure) {
                std::fprintf(stderr, "[picker] the dialog failed: %s\n", failure.what());
                std::lock_guard lock(dialog->mutex);
                dialog->files.clear();
                dialog->done = true;
                dialog->thread = 0;
                dialog->changed.notify_all();
            }
            dialog->finish();
        }).detach();
        return dialog->number;
    }
    // Tests have no user: --picker-files answers, one after the other.
    std::vector<fs::path> given;
    if (number < options.picker_files.size()) {
        const std::string& list = options.picker_files[number];
        for (size_t at = 0; at <= list.size();) {
            const size_t end = std::min(list.find(';', at), list.size());
            if (end > at) given.push_back(fs::u8path(list.substr(at, end - at)));
            at = end + 1;
        }
    }
    std::error_code ec;
    if (asked.kind == IPAPickSave && !given.empty()) {
        if (fs::is_directory(given.front(), ec)) dialog->add_targets(given.front());
        else if (asked.text.size() == 1) dialog->add_target(given.front());
    } else if (asked.kind == IPAPickFolder) {
        for (const auto& path : given) dialog->add_folder(path);
    } else if (asked.kind == IPAPickOpen) {
        for (const auto& path : given) {
            const char* refused = !fs::is_regular_file(path, ec) ? "not a file" : !acceptable(path, asked.text) ? "not of a kind that the App accepts" :
                                  asked.limit && dialog->files.size() >= asked.limit ? "over the limit" : nullptr;
            if (refused) std::fprintf(stderr, "[picker] refused, %s: %s\n", refused, utf8(path.filename().wstring()).c_str());
            else dialog->add_chosen(path);
        }
    }
    dialog->finish();
    return dialog->number;
}

bool FilePicker::asks_user() const {
    const auto& options = process_.opts;
    return options.show_window && !options.hide_window && options.picker_files.empty();
}

bool FilePicker::answer(uint32_t request, std::vector<uint8_t>& records) {
    const auto dialog = current(request);
    if (!dialog) return true;
    std::lock_guard lock(dialog->mutex);
    if (!dialog->answered) return false;
    for (const auto& file : dialog->files) {
        if (dialog->request.kind == IPAPickFolder) {
            if (file->name.empty()) file->name = process_.files.pick_folder(process_, file->folder);
            if (file->name.empty()) continue;
        }
        const IPAPickFile head{file->size, file->modified, uint32_t(file->name.size()), 0};
        const auto* bytes = reinterpret_cast<const uint8_t*>(&head);
        records.insert(records.end(), bytes, bytes + sizeof head);
        records.insert(records.end(), file->name.begin(), file->name.end());
        records.resize((records.size() + 7) & ~size_t(7));
    }
    return true;
}

bool FilePicker::writes(uint32_t request) {
    const auto dialog = current(request);
    return dialog && dialog->request.kind == IPAPickSave;
}

static std::shared_ptr<File> chosen(const std::shared_ptr<FilePicker::Dialog>& dialog, uint32_t kind, uint32_t number) {
    if (!dialog || dialog->request.kind != kind) return nullptr;
    std::lock_guard lock(dialog->mutex);
    return dialog->answered && number < dialog->files.size() ? dialog->files[number] : nullptr;
}

int64_t FilePicker::read(uint32_t request, uint32_t number, void* bytes, size_t size) {
    const auto file = chosen(current(request), IPAPickOpen, number);
    if (!file) return -9; // EBADF
    std::lock_guard lock(file->mutex);
    if (file->withdrawn) return -9;
    if (file->ended) return 0;
    if (!file->handle.open())
        file->handle.value = CreateFileW(file->path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    DWORD got = 0;
    if (!file->handle.open() || !ReadFile(file->handle.value, bytes, DWORD(std::min<size_t>(size, 1u << 30)), &got, nullptr)) {
        const DWORD error = GetLastError();
        file->error = error;
        std::fprintf(stderr, "[picker] a chosen file cannot be read: Windows error %lu\n", error);
        return darwin_error(error);
    }
    if (!got) {
        file->ended = true;
        file->handle.close();
    }
    return got;
}

int64_t FilePicker::write(uint32_t request, uint32_t number, const void* bytes, size_t size) {
    const auto file = chosen(current(request), IPAPickSave, number);
    if (!file) return -9;
    std::lock_guard lock(file->mutex);
    if (file->withdrawn) return -9;
    if (!file->handle.open()) {
        const std::wstring end = L".ipa-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(number);
        const fs::path partial = file->path.wstring() + end;
        file->handle.value = CreateFileW(partial.c_str(), GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                                         FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file->handle.open()) {
            file->partial = partial;
            file->temporary(true);
        }
    }
    DWORD put = 0;
    // The last call brings nothing: what Windows still holds goes to the disk while the App can be told that it does not fit.
    if (!file->handle.open() || !WriteFile(file->handle.value, bytes, DWORD(size), &put, nullptr) || put != size ||
        (!size && !FlushFileBuffers(file->handle.value))) {
        const DWORD error = GetLastError();
        file->error = error;
        std::fprintf(stderr, "[picker] a file cannot be written: Windows error %lu\n", error);
        return darwin_error(error);
    }
    return put;
}

bool FilePicker::end(uint32_t request, bool keep) {
    std::shared_ptr<Dialog> dialog;
    {
        std::lock_guard lock(mutex_);
        if (!dialog_ || dialog_->number != request) return false;
        dialog = std::move(dialog_);
        dialog_ = nullptr;
    }
    std::vector<std::shared_ptr<File>> files;
    {
        std::lock_guard lock(dialog->mutex);
        dialog->process = nullptr;
        dialog->closing = true;
        files = std::move(dialog->files);
        if (!dialog->done) Dialog::close(dialog);
    }
    const bool save = dialog->request.kind == IPAPickSave;
    size_t placed = 0;
    while (save && keep && placed < files.size() && files[placed]->place()) ++placed;
    if (placed < files.size()) { // all of them or none
        if (save && keep) std::fprintf(stderr, "[picker] a file cannot be saved: Windows error %lu\n", files[placed]->error.load());
        while (placed)
            if (const auto& file = files[--placed]; file->fresh) DeleteFileW(file->path.c_str());
        keep = keep && !save;
    }
    // Not waited for: a read from a network drive that is gone may take minutes, and this is the main thread of the App.
    // The last one to use a file closes it, and removes what was not saved.
    for (const auto& file : files) file->withdrawn = true;
    if (asks_user()) tell_failure(static_cast<HWND>(process_.kernel.text_window.load()), save, files);
    return keep;
}

void FilePicker::dismiss() {
    std::shared_ptr<Dialog> dialog;
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
        dialog = dialog_;
    }
    if (!dialog) return;
    std::lock_guard lock(dialog->mutex);
    dialog->closing = true;
    if (!dialog->done) Dialog::close(dialog);
}
}
