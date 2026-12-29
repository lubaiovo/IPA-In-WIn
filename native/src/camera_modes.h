#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <climits>
#include <filesystem>
#include <string>
#include <string_view>

namespace ipa::camera_modes {
// Only the opaque key and one of two fixed records go to disk. Require an
// exact record including EOF, so a short write can never publish a mode.
inline std::filesystem::path file(const std::filesystem::path& root, std::wstring_view link) {
    if (root.empty() || link.empty() || link.size() > ULONG_MAX / sizeof(wchar_t)) return {};
    unsigned char digest[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                   reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(link.data())),
                   ULONG(link.size() * sizeof(wchar_t)), digest, sizeof digest) < 0) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string key;
    for (unsigned char b : digest) {
        key += hex[b >> 4];
        key += hex[b & 15];
    }
    return root / "camera-modes" / (key + ".mode");
}

inline constexpr std::string_view hd = "v1:720p30", vga = "v1:VGA";

// Readers may finish on the old version while a worker replaces the file.
inline bool known_hd(const std::filesystem::path& path) {
    if (path.empty()) return false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char bytes[hd.size()+1];
    DWORD n = 0;
    const bool ok = ReadFile(h, bytes, sizeof bytes, &n, nullptr) && std::string_view(bytes, n) == hd;
    CloseHandle(h);
    return ok;
}

inline void save(const std::filesystem::path& path, bool supported) {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return;
    auto tmp = path;
    tmp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    const auto record = supported ? hd : vga;
    DWORD n = 0;
    const bool ok = WriteFile(h, record.data(), DWORD(record.size()), &n, nullptr) && n == record.size();
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
}
} // namespace ipa::camera_modes
