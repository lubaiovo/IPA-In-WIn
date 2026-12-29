#include "host_names.h"
#define NOMINMAX
#include <windows.h>
#include <cwchar>
#pragma comment(lib, "user32.lib")

namespace ipa {
namespace fs = std::filesystem;

// Half of a surrogate pair is allowed in a name of Windows, and an App may hand over any bytes. The conversions of
// std::filesystem throw for both; these put U+FFFD in their place.
std::string utf8(const std::wstring& text) {
    std::string out(size_t(WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr)), 0);
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), int(out.size()), nullptr, nullptr);
    return out;
}
std::wstring wide(const std::string& text) {
    std::wstring out(size_t(MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0)), 0);
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), int(out.size()));
    return out;
}

bool chinese() { return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE; }

// sys/errno.h
int64_t darwin_error(unsigned long error) {
    switch (error) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return -2;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return -13;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return -28;
    default: return -5;
    }
}

// A name of a file on a device may hold what Windows does not allow (Naming Files, Paths, and Namespaces).
std::wstring windows_name(const std::string& text) {
    std::wstring name = wide(text);
    for (wchar_t& c : name)
        if (c < 32 || std::wcschr(L"<>:\"/\\|?*", c)) c = L'_';
    while (!name.empty() && (name.back() == L'.' || name.back() == L' ')) name.pop_back();
    if (name.size() > 200) { // its start and its extension stay
        size_t from = 100, to = name.size() - 100;
        if (IS_HIGH_SURROGATE(name[from - 1])) --from;
        if (IS_LOW_SURROGATE(name[to])) ++to;
        name.erase(from, to - from);
    }
    std::wstring stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back(); // "CON .jpg" is one of them too
    for (const wchar_t* device : {L"CON", L"PRN", L"AUX", L"NUL"})
        if (!_wcsicmp(stem.c_str(), device)) return L"_" + name;
    if (stem.size() == 4 && (!_wcsnicmp(stem.c_str(), L"COM", 3) || !_wcsnicmp(stem.c_str(), L"LPT", 3))) return L"_" + name;
    return name.empty() ? L"_" : name;
}

fs::path unused_name(const fs::path& folder, const std::wstring& name) {
    std::error_code ec;
    fs::path path = folder / name;
    for (unsigned n = 2; fs::exists(path, ec); ++n)
        path = folder / (fs::path(name).stem().wstring() + L" (" + std::to_wstring(n) + L")" + fs::path(name).extension().wstring());
    return path;
}
}
