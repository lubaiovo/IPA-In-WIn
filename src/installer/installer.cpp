// The installer of IPA Studio: one file with the release package behind it as a zip, made by scripts/build_installer.py.
// It asks for a folder, unpacks the package there and opens the Studio, which fetches the system files from Apple itself.
// An existing copy is updated in place: applications, saves, settings and system files are never touched, and a file
// that cannot be replaced puts everything back. Nothing is written outside the folder but the two shortcuts.
//
//   安装.exe                                          the window
//   安装.exe --quiet --to FOLDER [--no-shortcuts]     no window, for tests; the exit code says how it went
#include "miniz.h"
#include <windows.h>
#include <windowsx.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using std::wstring;
constexpr uint64_t GB = 1ull << 30;
constexpr uint64_t systemFiles = 30 * GB; // while the firmware is fetched and unpacked, see docs/RELEASE_README.txt
constexpr wchar_t studioFile[] = L"\\app\\IPAStudio\\IPAStudio.exe";
constexpr wchar_t systemReady[] = L"\\.build\\dyld-cache\\iPhone16,2-21D61\\dyld_shared_cache_arm64e";
constexpr size_t longestFolder = 100; // the package and the system files go more than a hundred characters deeper

struct Problem : std::runtime_error {
    wstring text;
    explicit Problem(wstring words) : std::runtime_error("install"), text(std::move(words)) {}
};
struct Cancelled {};

struct Handle {
    HANDLE value;
    explicit Handle(HANDLE h) : value(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(const Handle &) = delete;
    ~Handle() {
        if (value)
            CloseHandle(value);
    }
    explicit operator bool() const { return value != nullptr; }
};

wstring reason(DWORD code) {
    wchar_t *words = nullptr;
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                        code, 0, reinterpret_cast<wchar_t *>(&words), 0, nullptr);
    wstring out(words ? words : L"", length);
    LocalFree(words);
    while (!out.empty() && (out.back() == L'\n' || out.back() == L'\r' || out.back() == L' '))
        out.pop_back();
    return out + L"（" + std::to_wstring(code) + L"）";
}

// ---- The package behind the program.

#pragma pack(push, 1)
struct Trailer {
    char magic[16]; // "IPASTUDIO-PACK-1"
    uint64_t offset, size;
    uint8_t digest[32]; // SHA-256
};
#pragma pack(pop)

class Pack {
  public:
    Pack() {
        wchar_t own[32768];
        GetModuleFileNameW(nullptr, own, 32768);
        file = CreateFileW(own, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER size{};
        Trailer end{};
        DWORD got = 0;
        const LARGE_INTEGER back{.QuadPart = -LONGLONG(sizeof end)};
        if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || !SetFilePointerEx(file, back, nullptr, FILE_END) ||
            !ReadFile(file, &end, sizeof end, &got, nullptr) || got != sizeof end || memcmp(end.magic, "IPASTUDIO-PACK-1", 16) ||
            end.offset > uint64_t(size.QuadPart) || end.size != uint64_t(size.QuadPart) - end.offset - sizeof end)
            throw Problem(L"安装程序不完整，可能没有下载完。请重新下载。");
        section = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        view = section ? static_cast<const uint8_t *>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0)) : nullptr;
        if (!view)
            throw Problem(L"读不出安装程序：" + reason(GetLastError()));
        data = view + end.offset;
        bytes = size_t(end.size);
        memcpy(digest, end.digest, sizeof digest);
        if (!mz_zip_reader_init_mem(&zip, data, bytes, 0))
            throw Problem(L"安装程序不完整，可能没有下载完。请重新下载。");
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
            mz_zip_archive_file_stat entry;
            if (!mz_zip_reader_file_stat(&zip, i, &entry))
                throw Problem(L"安装程序不完整，可能没有下载完。请重新下载。");
            unpacked += entry.m_uncomp_size;
        }
    }
    ~Pack() {
        mz_zip_reader_end(&zip);
        if (view)
            UnmapViewOfFile(view);
        if (section)
            CloseHandle(section);
        if (file != INVALID_HANDLE_VALUE)
            CloseHandle(file);
    }
    Pack(const Pack &) = delete;

    void verify(const std::function<void(double)> &progress) const {
        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        uint8_t made[32]{};
        bool good = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
                    BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
        try {
            for (size_t at = 0; good && at < bytes; at += 1 << 20) {
                good = BCryptHashData(hash, const_cast<uint8_t *>(data + at), ULONG(std::min<size_t>(1 << 20, bytes - at)), 0) >= 0;
                progress(double(at) / double(bytes));
            }
            good = good && BCryptFinishHash(hash, made, sizeof made, 0) >= 0;
        } catch (...) {
            BCryptDestroyHash(hash);
            BCryptCloseAlgorithmProvider(algorithm, 0);
            throw;
        }
        if (hash)
            BCryptDestroyHash(hash);
        if (algorithm)
            BCryptCloseAlgorithmProvider(algorithm, 0);
        if (!good || memcmp(made, digest, sizeof made))
            throw Problem(L"安装程序的内容和发布时不一样，可能没有下载完，或者被改过。请重新下载。");
    }
    mz_zip_archive zip{};
    uint64_t unpacked = 0;

  private:
    HANDLE file = INVALID_HANDLE_VALUE, section = nullptr;
    const uint8_t *view = nullptr, *data = nullptr;
    size_t bytes = 0;
    uint8_t digest[32]{};
};

// ---- The folder.

bool exists(const wstring &path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }
bool isFolder(const wstring &path) {
    const DWORD kind = GetFileAttributesW(path.c_str());
    return kind != INVALID_FILE_ATTRIBUTES && (kind & FILE_ATTRIBUTE_DIRECTORY);
}
bool holdsSomething(const wstring &folder) {
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW((folder + L"\\*").c_str(), &found);
    if (search == INVALID_HANDLE_VALUE)
        return false;
    bool any = false;
    do
        any = wcscmp(found.cFileName, L".") && wcscmp(found.cFileName, L"..");
    while (!any && FindNextFileW(search, &found));
    FindClose(search);
    return any;
}
bool within(const wstring &path, const wstring &folder) {
    return !folder.empty() && path.size() >= folder.size() && !_wcsnicmp(path.c_str(), folder.c_str(), folder.size()) &&
           (path.size() == folder.size() || path[folder.size()] == L'\\' || folder.back() == L'\\');
}
wstring known(const KNOWNFOLDERID &id) {
    wchar_t *path = nullptr;
    wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path)))
        out = path;
    CoTaskMemFree(path);
    return out;
}
struct Room {
    uint64_t free = 0;
    bool ntfs = false, ready = false;
};
Room roomOn(const wstring &path) {
    Room out;
    const wstring root = path.substr(0, 3);
    wchar_t kind[MAX_PATH]{};
    ULARGE_INTEGER free{};
    out.ready = GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, kind, MAX_PATH) &&
                GetDiskFreeSpaceExW(root.c_str(), &free, nullptr, nullptr);
    out.free = free.QuadPart;
    out.ntfs = !_wcsicmp(kind, L"NTFS");
    return out;
}
wstring usualFolder() { // on the built-in disk with the most room
    wstring best;
    uint64_t most = 0;
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        const wstring root{letter, L':', L'\\'};
        if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED)
            continue;
        if (exists(root + L"IPA Studio" + studioFile)) // the copy that is there already
            return root + L"IPA Studio";
        const Room room = roomOn(root);
        if (room.ntfs && room.free > most) {
            most = room.free;
            best = root + L"IPA Studio";
        }
    }
    return best.empty() ? known(FOLDERID_LocalAppData) + L"\\IPA Studio" : best;
}

struct Place {
    wstring folder, refusal; // where it really goes, and why it cannot
    bool update = false, prepared = false;
    uint64_t free = 0;
};
Place examine(wstring chosen, uint64_t unpacked) {
    Place out;
    while (!chosen.empty() && (chosen.back() == L' ' || chosen.back() == L'"'))
        chosen.pop_back();
    while (!chosen.empty() && (chosen.front() == L' ' || chosen.front() == L'"'))
        chosen.erase(chosen.begin());
    if (chosen.size() < 3 || !iswalpha(chosen[0]) || chosen[1] != L':' || (chosen[2] != L'\\' && chosen[2] != L'/')) {
        out.refusal = L"请选一个本机磁盘上的文件夹，例如 D:\\IPA Studio。";
        return out;
    }
    wchar_t full[32768];
    const DWORD length = GetFullPathNameW(chosen.c_str(), 32768, full, nullptr);
    out.folder.assign(full, length < 32768 ? length : 0);
    while (out.folder.size() > 3 && out.folder.back() == L'\\')
        out.folder.pop_back();
    out.update = exists(out.folder + studioFile);
    if (!out.update && (out.folder.size() == 3 || (isFolder(out.folder) && holdsSomething(out.folder)))) {
        out.folder += out.folder.back() == L'\\' ? L"IPA Studio" : L"\\IPA Studio"; // never among other files
        out.update = exists(out.folder + studioFile);
    }
    out.prepared = exists(out.folder + systemReady);
    const Room room = roomOn(out.folder);
    out.free = room.free;
    if (!room.ready)
        out.refusal = L"找不到 " + out.folder.substr(0, 2) + L" 盘，或者它还没有准备好。";
    else if (!room.ntfs)
        out.refusal = L"这个磁盘不是 NTFS 格式，应用的数据存不下来。请换一个磁盘，电脑自带的硬盘一般都可以。";
    else if (within(out.folder, known(FOLDERID_ProgramFiles)) || within(out.folder, known(FOLDERID_ProgramFilesX86)) || within(out.folder, known(FOLDERID_Windows)))
        out.refusal = L"这里需要管理员权限，IPA Studio 存不了数据。请换一个文件夹。";
    else if (out.folder.size() > longestFolder)
        out.refusal = L"文件夹的路径太长了，请换一个短一些的，例如 D:\\IPA Studio。";
    else if (!out.update && isFolder(out.folder) && holdsSomething(out.folder))
        out.refusal = L"“" + out.folder + L"”里已经有别的文件。请换一个文件夹。";
    else if (room.free < unpacked * 2 + (64 << 20))
        out.refusal = L"这个磁盘剩下的空间不够，请换一个磁盘。";
    return out;
}
bool inUse(const wstring &folder) { // the Studio or an application out of this copy is open
    const Handle list(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{.dwSize = sizeof entry};
    for (BOOL more = list && Process32FirstW(list.value, &entry); more; more = Process32NextW(list.value, &entry)) {
        const Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        wchar_t image[32768];
        DWORD length = 32768;
        if (process && QueryFullProcessImageNameW(process.value, 0, image, &length) && within(image, folder))
            return true;
    }
    return false;
}

// ---- Unpacking.

void makeFolder(const wstring &path) {
    if (isFolder(path))
        return;
    const size_t cut = path.find_last_of(L'\\');
    if (cut != wstring::npos && cut > 2)
        makeFolder(path.substr(0, cut));
    if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        throw Problem(L"建不了文件夹 " + path + L"：" + reason(GetLastError()));
}
void removeTree(const wstring &folder) { // only ever the installer's own temporary folder
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileW((folder + L"\\*").c_str(), &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L".."))
                continue;
            const wstring path = folder + L"\\" + found.cFileName;
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY && !(found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                removeTree(path);
            else
                DeleteFileW(path.c_str());
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    RemoveDirectoryW(folder.c_str());
}
wstring entryName(const char *utf8) {
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, nullptr, 0);
    wstring out(length > 0 ? length - 1 : 0, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out.data(), length);
    std::replace(out.begin(), out.end(), L'/', L'\\');
    if (out.empty() || out.front() == L'\\' || out.find(L':') != wstring::npos || (L"\\" + out + L"\\").find(L"\\..\\") != wstring::npos)
        throw Problem(L"安装程序里有不对的文件名，请重新下载。");
    return out;
}

// Everything is unpacked beside its place first; then each file is swapped in, and a failure swaps all of them back.
void install(Pack &pack, const Place &place, const std::function<void(double)> &progress) {
    pack.verify([&](double part) { progress(part * .1); });
    if (inUse(place.folder))
        throw Problem(L"这个文件夹里的 IPA Studio 或应用还开着。请先全部关掉，再点“重试”。");
    const bool fresh = !exists(place.folder);
    makeFolder(place.folder);
    const wstring work = place.folder + L"\\.install-" + std::to_wstring(GetCurrentProcessId()), incoming = work + L"\\new", old = work + L"\\old";
    std::vector<wstring> names, swapped, added;
    const auto undo = [&] {
        for (const auto &name : added)
            DeleteFileW((place.folder + L"\\" + name).c_str());
        for (const auto &name : swapped)
            MoveFileExW((old + L"\\" + name).c_str(), (place.folder + L"\\" + name).c_str(), MOVEFILE_REPLACE_EXISTING);
        removeTree(work);
        if (fresh) // only the empty folders of a new copy are left; whatever else is there stays
            for (auto name = names.rbegin(); name != names.rend(); ++name)
                for (size_t cut = name->find_last_of(L'\\'); cut != wstring::npos; cut = cut ? name->find_last_of(L'\\', cut - 1) : wstring::npos)
                    RemoveDirectoryW((place.folder + L"\\" + name->substr(0, cut)).c_str());
        if (fresh)
            RemoveDirectoryW(place.folder.c_str());
    };
    try {
        uint64_t done = 0;
        struct Out {
            HANDLE file;
            uint64_t *done;
        };
        const std::function<void()> step = [&] { progress(.1 + .8 * double(done) / double(pack.unpacked)); };
        for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&pack.zip); ++i) {
            mz_zip_archive_file_stat entry;
            if (!mz_zip_reader_file_stat(&pack.zip, i, &entry))
                throw Problem(L"安装程序的内容坏了，请重新下载。");
            if (entry.m_is_directory)
                continue;
            const wstring name = entryName(entry.m_filename), path = incoming + L"\\" + name;
            makeFolder(path.substr(0, path.find_last_of(L'\\')));
            const Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (!file)
                throw Problem(L"写不了 " + path + L"：" + reason(GetLastError()));
            Out out{file.value, &done};
            const bool good = mz_zip_reader_extract_to_callback( // it checks the CRC of what it unpacked
                &pack.zip, i,
                [](void *context, mz_uint64, const void *data, size_t size) -> size_t {
                    auto &to = *static_cast<Out *>(context);
                    DWORD wrote = 0;
                    if (!WriteFile(to.file, data, DWORD(size), &wrote, nullptr))
                        return 0;
                    *to.done += wrote;
                    return wrote;
                },
                &out, 0);
            if (!good) {
                const DWORD error = GetLastError();
                throw Problem(error == ERROR_DISK_FULL || error == ERROR_HANDLE_DISK_FULL ? wstring(L"磁盘满了。请腾出一些空间，或者换一个磁盘。")
                                                                                          : L"写不了 " + path + L"。安全软件可能拦下了它，请允许后再试。");
            }
            names.push_back(name);
            step();
        }
        for (size_t i = 0; i < names.size(); ++i) {
            const wstring &name = names[i], target = place.folder + L"\\" + name, kept = old + L"\\" + name;
            makeFolder(target.substr(0, target.find_last_of(L'\\')));
            if (exists(target)) {
                makeFolder(kept.substr(0, kept.find_last_of(L'\\')));
                SetFileAttributesW(target.c_str(), FILE_ATTRIBUTE_NORMAL);
                if (!MoveFileExW(target.c_str(), kept.c_str(), 0))
                    throw Problem(L"换不了 " + target + L"，可能有程序正在用它：" + reason(GetLastError()));
                swapped.push_back(name);
            }
            if (!MoveFileExW((incoming + L"\\" + name).c_str(), target.c_str(), 0))
                throw Problem(L"写不了 " + target + L"：" + reason(GetLastError()));
            if (swapped.empty() || swapped.back() != name)
                added.push_back(name);
            progress(.9 + .1 * double(i) / double(names.size()));
        }
    } catch (...) {
        undo();
        throw;
    }
    removeTree(work);
}

bool shortcut(const wstring &at, const wstring &folder) {
    IShellLinkW *link = nullptr;
    IPersistFile *file = nullptr;
    const wstring target = folder + studioFile;
    bool good = SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) &&
                SUCCEEDED(link->SetPath(target.c_str())) && SUCCEEDED(link->SetWorkingDirectory(target.substr(0, target.find_last_of(L'\\')).c_str())) &&
                SUCCEEDED(link->SetDescription(L"在 Windows 上打开 iPhone 应用")) && SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))) &&
                SUCCEEDED(file->Save(at.c_str(), TRUE));
    if (file)
        file->Release();
    if (link)
        link->Release();
    return good;
}
void addShortcuts(const wstring &folder) {
    for (const auto &place : {known(FOLDERID_Desktop), known(FOLDERID_Programs)})
        if (!place.empty())
            shortcut(place + L"\\IPA Studio.lnk", folder);
}

// ---- The window.

constexpr UINT stepped = WM_APP + 1, ended = WM_APP + 2;
enum Control : int { Path = 100, Browse, Links, Go, Quit, Bar, Heading, Lead, Detail, Terms };

class Window {
  public:
    explicit Window(Pack &p) : pack(p) {
        WNDCLASSEXW kind{.cbSize = sizeof kind, .lpfnWndProc = route, .hInstance = GetModuleHandleW(nullptr),
                         .hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1)), .hCursor = LoadCursorW(nullptr, IDC_ARROW),
                         .hbrBackground = GetSysColorBrush(COLOR_WINDOW), .lpszClassName = L"IPAStudioInstaller"};
        RegisterClassExW(&kind);
        window = CreateWindowExW(WS_EX_CONTROLPARENT, kind.lpszClassName, L"安装 IPA Studio", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                 CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, kind.hInstance, this);
        dpi = GetDpiForWindow(window);
        add(Heading, L"STATIC", L"安装 IPA Studio 预览版", SS_NOPREFIX);
        add(Lead, L"STATIC", L"在电脑上直接打开 iPhone 应用（IPA）。不需要管理员权限。", SS_NOPREFIX);
        add(Path, L"EDIT", usualFolder().c_str(), WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL);
        add(Browse, L"BUTTON", L"更改…", WS_TABSTOP);
        add(Detail, L"STATIC", L"", SS_NOPREFIX);
        add(Links, L"BUTTON", L"在桌面和开始菜单放快捷方式", WS_TABSTOP | BS_AUTOCHECKBOX);
        add(Bar, PROGRESS_CLASSW, L"", 0);
        add(Terms, L"STATIC", L"点“安装”表示同意 MIT 许可证和第三方组件的许可条款，装好后见 licenses。", SS_NOPREFIX);
        add(Go, L"BUTTON", L"安装", WS_TABSTOP | BS_DEFPUSHBUTTON);
        add(Quit, L"BUTTON", L"取消", WS_TABSTOP);
        Button_SetCheck(at(Links), BST_CHECKED);
        SendMessageW(at(Bar), PBM_SETRANGE32, 0, 1000);
        ShowWindow(at(Bar), SW_HIDE);
        layout();
        RECT screen;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &screen, 0);
        RECT own;
        GetWindowRect(window, &own);
        SetWindowPos(window, nullptr, screen.left + (screen.right - screen.left - own.right + own.left) / 2,
                     screen.top + (screen.bottom - screen.top - own.bottom + own.top) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        look();
        ShowWindow(window, SW_SHOW);
        SetFocus(at(Go));
    }
    int run() {
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0)
            if (!IsDialogMessageW(window, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        if (work.joinable())
            work.join();
        return 0;
    }

  private:
    Pack &pack;
    HWND window = nullptr;
    UINT dpi = 96;
    HFONT normal = nullptr, large = nullptr, fine = nullptr;
    enum { Asking, Working, Done } state = Asking;
    Place place;
    std::thread work;
    std::atomic<bool> stop{false};
    std::unique_ptr<wstring> failure;

    HWND at(int id) const { return GetDlgItem(window, id); }
    int px(int value) const { return MulDiv(value, dpi, 96); }
    void add(int id, const wchar_t *kind, const wchar_t *text, DWORD style) {
        CreateWindowExW(0, kind, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, window, reinterpret_cast<HMENU>(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    }
    void layout() {
        for (HFONT *font : {&normal, &large, &fine})
            if (*font)
                DeleteObject(*font);
        const auto font = [&](int size, int weight) {
            return CreateFontW(-px(size), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
        };
        normal = font(14, FW_NORMAL), large = font(24, FW_SEMIBOLD), fine = font(12, FW_NORMAL);
        const struct {
            int id, x, y, w, h;
            HFONT font;
        } places[]{{Heading, 28, 24, 464, 34, large}, {Lead, 28, 62, 464, 22, normal},  {Path, 28, 104, 372, 28, normal},  {Browse, 410, 103, 82, 30, normal},
                   {Detail, 28, 142, 464, 62, normal}, {Links, 28, 212, 464, 24, normal}, {Bar, 28, 218, 464, 8, normal}, {Terms, 28, 250, 464, 20, fine},
                   {Go, 296, 288, 116, 34, normal},   {Quit, 422, 288, 70, 34, normal}};
        for (const auto &p : places) {
            SetWindowPos(at(p.id), nullptr, px(p.x), px(p.y), px(p.w), px(p.h), SWP_NOZORDER | SWP_NOACTIVATE);
            SendMessageW(at(p.id), WM_SETFONT, WPARAM(p.font), TRUE);
        }
        SendMessageW(at(Path), EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(px(6), px(6)));
        RECT size{0, 0, px(520), px(342)};
        AdjustWindowRectExForDpi(&size, DWORD(GetWindowLongPtrW(window, GWL_STYLE)), FALSE, DWORD(GetWindowLongPtrW(window, GWL_EXSTYLE)), dpi);
        SetWindowPos(window, nullptr, 0, 0, size.right - size.left, size.bottom - size.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(window, nullptr, TRUE);
    }
    void say(int id, const wstring &text) {
        SetWindowTextW(at(id), text.c_str());
        InvalidateRect(at(id), nullptr, TRUE);
    }
    wstring chosen() const {
        wchar_t text[32768];
        GetWindowTextW(at(Path), text, 32768);
        return text;
    }
    void look() { // at the folder that is typed there
        place = examine(chosen(), pack.unpacked);
        const auto free = std::to_wstring(place.free / GB) + L" GB";
        if (!place.refusal.empty())
            say(Detail, place.refusal);
        else if (place.update)
            say(Detail, L"会更新“" + place.folder + L"”里的 IPA Studio。\n已装的应用、存档、设置和系统文件都会留着。");
        else
            say(Detail, L"会装到“" + place.folder + L"”。这个磁盘还剩 " + free + L"。\n" +
                            (!place.prepared && place.free < systemFiles ? L"第一次准备系统文件约需 30 GB，这里可能不够，建议换一个磁盘。"
                                                                         : L"装好后还要在“环境检查”里下载苹果的系统文件（8.13 GB），过程中约需 30 GB 空间。"));
        SetWindowTextW(at(Go), place.update ? L"更新" : L"安装");
        EnableWindow(at(Go), place.refusal.empty());
    }
    void browse() {
        IFileOpenDialog *dialog = nullptr;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
            return;
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dialog->SetTitle(L"选择安装到哪里");
        IShellItem *item = nullptr;
        if (dialog->Show(window) == S_OK && dialog->GetResult(&item) == S_OK) {
            wchar_t *path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
                SetWindowTextW(at(Path), path);
            CoTaskMemFree(path);
            item->Release();
        }
        dialog->Release();
    }
    void begin() {
        look();
        if (!place.refusal.empty())
            return;
        if (work.joinable())
            work.join();
        state = Working;
        stop = false;
        failure.reset();
        for (int id : {Path, Browse, Go})
            EnableWindow(at(id), FALSE);
        ShowWindow(at(Links), SW_HIDE);
        ShowWindow(at(Terms), SW_HIDE);
        ShowWindow(at(Bar), SW_SHOW);
        SendMessageW(at(Bar), PBM_SETPOS, 0, 0);
        say(Detail, place.update ? L"正在更新…" : L"正在安装…");
        SetFocus(at(Quit));
        const bool links = Button_GetCheck(at(Links)) == BST_CHECKED;
        work = std::thread([this, links] {
            const HRESULT ready = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            int shown = -1;
            bool cancelled = false;
            try {
                install(pack, place, [&](double part) {
                    if (stop)
                        throw Cancelled{};
                    if (const int now = int(part * 1000); now != shown)
                        PostMessageW(window, stepped, WPARAM(shown = now), 0);
                });
                if (links)
                    addShortcuts(place.folder);
            } catch (const Problem &problem) {
                failure = std::make_unique<wstring>(problem.text);
            } catch (const Cancelled &) {
                cancelled = true;
            } catch (const std::exception &) {
                failure = std::make_unique<wstring>(L"内存不够，或者出了意外的错误。请关掉一些程序再试。");
            }
            if (SUCCEEDED(ready))
                CoUninitialize();
            PostMessageW(window, ended, cancelled, 0);
        });
    }
    void finish(bool cancelled) {
        work.join();
        if (cancelled) {
            DestroyWindow(window);
            return;
        }
        if (failure) {
            state = Asking;
            for (int id : {Path, Browse, Go})
                EnableWindow(at(id), TRUE);
            ShowWindow(at(Bar), SW_HIDE);
            ShowWindow(at(Links), SW_SHOW);
            ShowWindow(at(Terms), SW_SHOW);
            say(Detail, *failure);
            SetWindowTextW(at(Go), L"重试");
            SetFocus(at(Go));
            MessageBeep(MB_ICONWARNING);
            return;
        }
        state = Done;
        for (int id : {Path, Browse, Bar})
            ShowWindow(at(id), SW_HIDE);
        const wstring heading = place.update ? L"已更新" : L"装好了";
        say(Heading, heading);
        say(Lead, L"在：" + place.folder);
        SetWindowPos(at(Detail), nullptr, px(28), px(104), px(464), px(150), SWP_NOZORDER);
        say(Detail, place.prepared ? L"打开后就能用。"
                                   : L"接下来：\n1. 打开 IPA Studio，点“去准备”。\n2. 在“环境检查”里点“下载并准备”。它会从苹果官网下载系统文件，可以随时停下，"
                                     L"下次接着下。\n3. 准备好以后，把解密过的 IPA 拖进窗口。\n\n不想用了，删掉这个文件夹和快捷方式就行。");
        EnableWindow(at(Go), TRUE);
        SetWindowTextW(at(Go), L"打开");
        SetWindowTextW(at(Quit), L"完成");
        SetFocus(at(Go));
    }
    void command(int id, int code) {
        if (id == Path && code == EN_CHANGE && state == Asking)
            look();
        else if (id == Browse)
            browse();
        else if (id == Go || id == IDOK) {
            if (state == Asking && IsWindowEnabled(at(Go)))
                begin();
            else if (state == Done) {
                const wstring exe = place.folder + studioFile;
                if (INT_PTR(ShellExecuteW(window, nullptr, exe.c_str(), nullptr, exe.substr(0, exe.find_last_of(L'\\')).c_str(), SW_SHOWNORMAL)) > 32)
                    DestroyWindow(window);
                else
                    say(Detail, L"打不开 " + exe + L"。安全软件可能删掉了它，请在安全软件里允许这个文件夹，再重新安装一次。");
            }
        } else if (id == Quit || id == IDCANCEL)
            close();
    }
    void close() {
        if (state == Working)
            stop = true; // it puts everything back first, then the window closes
        else
            DestroyWindow(window);
    }
    LRESULT handle(UINT message, WPARAM w, LPARAM l) {
        switch (message) {
        case WM_COMMAND:
            command(LOWORD(w), HIWORD(w));
            return 0;
        case stepped:
            SendMessageW(at(Bar), PBM_SETPOS, w, 0);
            return 0;
        case ended:
            finish(w != 0);
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            const int id = GetDlgCtrlID(reinterpret_cast<HWND>(l));
            SetBkColor(reinterpret_cast<HDC>(w), GetSysColor(COLOR_WINDOW));
            SetTextColor(reinterpret_cast<HDC>(w), id == Terms ? GetSysColor(COLOR_GRAYTEXT) : GetSysColor(COLOR_WINDOWTEXT));
            return LRESULT(GetSysColorBrush(COLOR_WINDOW));
        }
        case WM_DPICHANGED:
            dpi = HIWORD(w);
            layout();
            if (state == Done)
                SetWindowPos(at(Detail), nullptr, px(28), px(104), px(464), px(150), SWP_NOZORDER);
            return 0;
        case WM_CLOSE:
            close();
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(window, message, w, l);
    }
    static LRESULT CALLBACK route(HWND window, UINT message, WPARAM w, LPARAM l) {
        if (message == WM_NCCREATE) {
            auto *own = static_cast<Window *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
            own->window = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, LONG_PTR(own));
        }
        auto *own = reinterpret_cast<Window *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        return own ? own->handle(message, w, l) : DefWindowProcW(window, message, w, l);
    }
};
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, wchar_t *, int) {
    // Started out of the downloads folder: nothing beside the program may be loaded.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    int count = 0;
    wchar_t **words = CommandLineToArgvW(GetCommandLineW(), &count);
    bool quiet = false, links = true;
    wstring to;
    for (int i = 1; i < count; ++i) {
        const wstring word = words[i];
        if (word == L"--quiet")
            quiet = true;
        else if (word == L"--no-shortcuts")
            links = false;
        else if (word == L"--to" && i + 1 < count)
            to = words[++i];
        else
            return 2;
    }
    LocalFree(words);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const INITCOMMONCONTROLSEX controls{sizeof controls, ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    int result = 0;
    try {
        Pack pack;
        if (quiet) {
            const Place place = examine(to, pack.unpacked);
            if (!place.refusal.empty())
                throw Problem(place.refusal);
            install(pack, place, [](double) {});
            if (links)
                addShortcuts(place.folder);
        } else
            result = Window(pack).run();
    } catch (const Problem &problem) {
        result = 1;
        if (quiet) {
            const HANDLE out = GetStdHandle(STD_ERROR_HANDLE);
            char text[2048];
            const int length = WideCharToMultiByte(CP_UTF8, 0, problem.text.c_str(), int(problem.text.size()), text, sizeof text, nullptr, nullptr);
            DWORD wrote = 0;
            WriteFile(out, text, DWORD(std::max(length, 0)), &wrote, nullptr);
        } else
            MessageBoxW(nullptr, problem.text.c_str(), L"安装 IPA Studio", MB_ICONWARNING);
    }
    if (SUCCEEDED(com))
        CoUninitialize();
    return result;
}
