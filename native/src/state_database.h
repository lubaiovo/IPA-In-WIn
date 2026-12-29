#pragma once

#include <filesystem>
#ifdef _WIN32
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif

namespace ipa {
// The device root is normalized by host_tree_root before any directory
// creation. SQLite's Win32 VFS also limits the UTF-8 name, including
// space for journals. Use the system long-path VFS when available.
inline int open_state_database(const std::filesystem::path& path, sqlite3** db) {
    const auto utf8 = path.u8string();
    const char* vfs = nullptr;
#ifdef _WIN32
    if (utf8.size() >= 248 && sqlite3_vfs_find("win32-longpath")) vfs = "win32-longpath";
#endif
    return sqlite3_open_v2(reinterpret_cast<const char*>(utf8.c_str()), db,
                           SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, vfs);
}
} // namespace ipa
