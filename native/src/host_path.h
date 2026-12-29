#pragma once

#include <filesystem>
#include <string>

namespace ipa {

// A short installation or system root can have descendants beyond MAX_PATH.
// Extend the host root before enumerating. Keep iOS paths and names unchanged.
// Win32 maximum-file-path-limitation: the extended namespace needs absolute
// paths, backslashes and no dot components. Do not resolve directory junctions.
inline std::filesystem::path host_tree_root(std::filesystem::path path) {
#ifdef _WIN32
    if (path.empty()) return path;
    path.make_preferred();
    if (path.native().starts_with(L"\\\\?\\") || path.native().starts_with(L"\\\\.\\")) return path;
    std::error_code ec;
    auto absolute = std::filesystem::absolute(path, ec);
    if (ec || !absolute.is_absolute()) return path;
    absolute = absolute.lexically_normal();
    const auto& name = absolute.make_preferred().native();
    if (name.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + name.substr(2);
    if (name.size() > 2 && name[1] == L':') return L"\\\\?\\" + name;
#endif
    return path;
}

} // namespace ipa
