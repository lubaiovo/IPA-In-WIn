// Included by file_picker.cpp, in namespace ipa. The PC path comes only from the
// dialog or a validated bookmark. Guest names are single NT components relative
// to a directory handle. Never check a path and then reopen it by name.
struct PickedFolder {
    fs::path path;
    FILE_ID_INFO id{};
    FILETIME birth{};
    uint32_t users = 0;
};

namespace {
using PickHandle = std::shared_ptr<void>;
PickHandle own_pick(HANDLE h) {
    return PickHandle(h, [](void* handle) { CloseHandle(handle); });
}

int pick_error(DWORD error) {
    if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) return 17;
    if (error == ERROR_DIR_NOT_EMPTY) return 66;
    if (error == ERROR_FILENAME_EXCED_RANGE) return 63;
    if (error == ERROR_INVALID_NAME) return 22;
    if (error == ERROR_DIRECTORY) return 20;
    return int(-darwin_error(error));
}

// Keep the spelling seen on the PC. A lossy substitution can alias an existing file.
int component_error(const std::wstring& name) {
    if (name.size() > 255) return 63;
    if (name.empty() || name.back() == L'.' || name.back() == L' ' || wide(utf8(name)) != name) return 22;
    for (auto c : name) if (c < 32 || std::wcschr(L"<>:\"/\\|?*", c)) return 22;
    auto stem = name.substr(0, name.find(L'.'));
    while (!stem.empty() && stem.back() == L' ') stem.pop_back();
    for (auto device : {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"})
        if (!_wcsicmp(stem.c_str(), device)) return 22;
    if (stem.size() == 4 && (!_wcsnicmp(stem.c_str(), L"COM", 3) || !_wcsnicmp(stem.c_str(), L"LPT", 3)) &&
        std::wcschr(L"0123456789\u00b9\u00b2\u00b3", stem[3])) return 22;
    return 0;
}

int relative_pick(HANDLE parent, const std::wstring& name, DWORD access, ULONG type, bool create,
                  PickHandle& out, BY_HANDLE_FILE_INFORMATION& info) {
    if (int error = component_error(name)) return error;
    UNICODE_STRING part{};
    part.Buffer = const_cast<wchar_t*>(name.data());
    part.MaximumLength = part.Length = USHORT(name.size() * sizeof(wchar_t));
    OBJECT_ATTRIBUTES object{};
    object.Length = sizeof object;
    object.RootDirectory = parent;
    object.ObjectName = &part;
    object.Attributes = OBJ_CASE_INSENSITIVE | 0x1000; // OBJ_DONT_REPARSE
    IO_STATUS_BLOCK io{};
    HANDLE h = nullptr;
    // No FILE_SHARE_DELETE: ancestors cannot be moved out from under a lookup.
    const ULONG share = !access ? FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE :
                        FILE_SHARE_READ | (type == FILE_DIRECTORY_FILE ? FILE_SHARE_WRITE : 0);
    const NTSTATUS status = NtCreateFile(&h, access | SYNCHRONIZE | FILE_READ_ATTRIBUTES, &object, &io, nullptr,
        FILE_ATTRIBUTE_NORMAL, share,
        create ? FILE_CREATE : FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT | type, nullptr, 0);
    if (status < 0) return pick_error(RtlNtStatusToDosError(status));
    auto handle = own_pick(h);
    if (!GetFileInformationByHandle(h, &info)) return pick_error(GetLastError());
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) ||
        (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && info.nNumberOfLinks != 1)) return 13;
    out = std::move(handle);
    return 0;
}

// For spelling only. No operation uses the returned path to open an object.
int check_spelling(HANDLE handle, const std::wstring& name) {
    std::wstring full(32768, L'\0');
    const DWORD count = GetFinalPathNameByHandleW(handle, full.data(), DWORD(full.size()), VOLUME_NAME_NONE | FILE_NAME_NORMALIZED);
    if (!count || count >= full.size()) return 13;
    full.resize(count);
    return full.substr(full.rfind(L'\\') + 1) == name ? 0 : 2;
}

int pick_root(const fs::path& path, PickHandle& handle, PickedFolder& result) {
    const auto root = path.root_path().native();
    if (root.size() != 3 || root[1] != L':' || root[2] != L'\\' || !path.has_filename() ||
        GetDriveTypeW(root.c_str()) != DRIVE_FIXED) return 13;
    HANDLE drive = CreateFileW(root.c_str(), FILE_TRAVERSE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (drive == INVALID_HANDLE_VALUE) return pick_error(GetLastError());
    handle = own_pick(drive);
    BY_HANDLE_FILE_INFORMATION info{};
    auto relative = path.relative_path();
    for (auto it = relative.begin(); it != relative.end(); ++it) {
        const auto access = FILE_TRAVERSE | (std::next(it) == relative.end() ? FILE_LIST_DIRECTORY : 0);
        if (int error = relative_pick(handle.get(), it->native(), access, FILE_DIRECTORY_FILE, false, handle, info))
            return error;
    }
    if (int error = check_spelling(handle.get(), path.filename().native())) return error;
    if (!GetFileInformationByHandleEx(handle.get(), FileIdInfo, &result.id, sizeof result.id)) return 13;
    const FILE_ID_128 empty{};
    if (!std::memcmp(&result.id.FileId, &empty, sizeof empty)) return 13;
    result.birth = info.ftCreationTime;
    result.path = path;
    return 0;
}

bool same_pick(const PickedFolder& a, const PickedFolder& b) {
    return a.path == b.path && !std::memcmp(&a.id, &b.id, sizeof a.id) && !CompareFileTime(&a.birth, &b.birth);
}

std::string pick_url(const Process& p, const PickedFolder& folder) {
    // Repeated selections have the same URL. Keep the volume serial private.
    std::string identity = p.bundle_identifier;
    identity.append(reinterpret_cast<const char*>(&folder.id), sizeof folder.id);
    identity.append(reinterpret_cast<const char*>(&folder.birth), sizeof folder.birth);
    const auto id = sha256({reinterpret_cast<const uint8_t*>(identity.data()), identity.size()});
    std::string url = IPA_SCOPE_PREFIX;
    for (size_t i = 0; i < 16; ++i) {
        url += "0123456789abcdef"[id[i] >> 4];
        url += "0123456789abcdef"[id[i] & 15];
    }
    return url + "/" + utf8(folder.path.filename().native());
}

// Even a volume copied to another Windows account does not convey the grant.
std::string pick_owner(const Process& p) {
    alignas(TOKEN_USER) BYTE data[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    if (!GetTokenInformation(GetCurrentProcessToken(), TokenUser, data, sizeof data, &size)) return {};
    auto sid = reinterpret_cast<TOKEN_USER*>(data)->User.Sid;
    return std::string(static_cast<const char*>(sid), GetLengthSid(sid)) + p.bundle_identifier;
}

// The host's device database is an authority for bookmarks, never a
// document. Reject a selection inside it or containing it, including drive
// aliases. Compare normalized volume GUID names, never guest path strings.
bool separate_state(const Process& p, HANDLE root) {
    if (p.opts.device_state.empty()) return true;
    HANDLE state = CreateFileW(p.opts.device_state.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (state == INVALID_HANDLE_VALUE) return false;
    auto held = own_pick(state);
    const auto canonical = [](HANDLE h) {
        std::wstring name(32768, L'\0');
        auto size = GetFinalPathNameByHandleW(h, name.data(), DWORD(name.size()), VOLUME_NAME_GUID | FILE_NAME_NORMALIZED);
        if (!size || size >= name.size()) return std::wstring{};
        name.resize(size);
        if (name.back() != L'\\') name += L'\\';
        return name;
    };
    const auto a = canonical(root), b = canonical(state);
    const int count = int(std::min(a.size(), b.size()));
    if (!count) return false;
    const auto compare = CompareStringOrdinal(a.data(), count, b.data(), count, TRUE);
    return compare && compare != CSTR_EQUAL;
}
}

std::string KernelFiles::pick_folder(Process& p, std::shared_ptr<PickedFolder> folder) {
    if (p.bundle_identifier.empty()) return {};
    const auto url = pick_url(p, *folder);
    std::lock_guard lock(mutex_);
    auto [it, inserted] = folders_.try_emplace(url, folder);
    return inserted || same_pick(*it->second, *folder) ? url : std::string{};
}

int KernelFiles::folder_scope(Process& p, uint64_t operation, const std::string& input, std::string& output) {
    if (p.bundle_identifier.empty()) return 13;
    if (operation == IPAScopeResolve) {
        std::string token = input, plain;
        if (int error = folder_record(pick_owner(p), false, token, plain)) return error;
        PickedFolder saved;
        constexpr auto header = sizeof saved.id + sizeof saved.birth;
        if (plain.size() <= header) return 22;
        std::memcpy(&saved.id, plain.data(), sizeof saved.id);
        std::memcpy(&saved.birth, plain.data() + sizeof saved.id, sizeof saved.birth);
        saved.path = wide(plain.substr(header));
        auto folder = std::make_shared<PickedFolder>();
        PickHandle handle;
        if (int error = pick_root(saved.path, handle, *folder)) return error;
        if (!same_pick(saved, *folder)) return 2;
        if (!separate_state(p, handle.get())) return 13;
        output = pick_url(p, saved);
        std::lock_guard lock(mutex_);
        auto [it, inserted] = folders_.try_emplace(output, folder);
        return inserted || same_pick(saved, *it->second) ? 0 : 2;
    }
    std::unique_lock lock(mutex_);
    auto it = folders_.find(input);
    if (it == folders_.end()) return 13;
    auto& grant = *it->second;
    if (operation == IPAScopeBookmark) {
        if (!grant.users) return 13;
        std::string plain(reinterpret_cast<const char*>(&grant.id), sizeof grant.id);
        plain.append(reinterpret_cast<const char*>(&grant.birth), sizeof grant.birth);
        plain += utf8(grant.path.native());
        lock.unlock();
        output.resize(32);
        if (BCryptGenRandom(nullptr, reinterpret_cast<BYTE*>(output.data()), 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return 5;
        return folder_record(pick_owner(p), true, output, plain);
    }
    if (operation == IPAScopeStart) {
        if (grant.users == UINT32_MAX) return 24;
        if (!grant.users) {
            PickedFolder current;
            PickHandle handle;
            if (int error = pick_root(grant.path, handle, current)) return error;
            if (!same_pick(grant, current)) return 2;
            if (!separate_state(p, handle.get())) return 13;
            const auto parent = input.substr(0, input.rfind('/'));
            if (nodes_.contains(input) || nodes_.contains(parent)) return 16;
            add_node(parent, {}); // read-only, for realpath and ATTR_CMN_PARENTID
            nodes_.at(parent)->directory = true;
            add_node(input, {});
            auto& node = *nodes_.at(input);
            node.picked = it->second;
            node.picked_handle = std::move(handle);
            node.directory = node.data_volume = true;
            node.device = 2;
            node.mode = 0755;
            node.uid = p.euid();
            node.gid = p.egid();
        }
        ++grant.users;
        return 0;
    }
    if (operation != IPAScopeStop || !grant.users) return 22;
    if (--grant.users) return 0;
    const auto parent = input.substr(0, input.rfind('/'));
    nodes_.erase(parent);
    namespace_paths_.erase(parent);
    // As after unlink, open file descriptions keep their vnodes. Future
    // name lookups require a fresh scope, including relative openat calls.
    for (auto pos = nodes_.lower_bound(input); pos != nodes_.end() && pos->first.starts_with(input);) {
        if (pos->second->picked != it->second) { ++pos; continue; }
        if (pos->second->picked_write_mapping) namespace_->detached_picks.push_back(pos->second);
        namespace_paths_.erase(pos->first);
        pos = nodes_.erase(pos);
    }
    resolved_parent_ = {};
    return 0;
}

// xnu-10002.81.5 bsd/vfs/vfs_lookup.c lookup: walk and authorize each
// intermediate directory; only the final name may be missing for creation.
int KernelFiles::walk_picked(Process& p, const std::string& path) {
    if (path.size() >= 1024) return 63;
    const auto end = path.find('/', sizeof(IPA_SCOPE_PREFIX) - 1);
    if (end == path.npos) {
        const auto grant = folders_.lower_bound(path + "/");
        return grant != folders_.end() && grant->first.starts_with(path + "/") && grant->second->users ? 0 : 13;
    }
    auto slash = path.find('/', end + 1);
    const auto root = path.substr(0, slash);
    const auto it = folders_.find(root);
    if (it == folders_.end() || !it->second->users) return 13;
    const auto mounted = nodes_.find(root);
    if (mounted == nodes_.end() || mounted->second->picked != it->second) return 13;
    auto node = mounted->second;
    while (slash != path.npos) {
        if (!node->directory) return 20;
        if (!(access_bits(p, *node) & 1)) return 13;
        slash = path.find('/', slash + 1);
        auto full = path.substr(0, slash);
        if (!nodes_.contains(full)) {
            int error = open_picked(p, *node, full, false, false);
            if (error) return error == 2 && slash == path.npos ? 0 : error;
        }
        node = nodes_.at(full);
        if (node->picked != it->second) return 13;
    }
    return 0;
}

int KernelFiles::open_picked(Process& p, Node& parent, const std::string& path, bool create, bool directory) {
    const auto leaf = path.substr(path.rfind('/') + 1);
    const auto name = wide(leaf);
    if (utf8(name) != leaf) return 22;
    const ULONG type = !create ? 0 : directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE;
    PickHandle handle;
    BY_HANDLE_FILE_INFORMATION info{};
    DWORD access = GENERIC_READ | GENERIC_WRITE | DELETE;
    auto attempt = [&] { return relative_pick(parent.picked_handle.get(), name, access, type, create, handle, info); };
    int error = attempt();
    if (!create && error == 13) {
        access = GENERIC_READ | DELETE;
        if ((error = attempt()) == 13) {
            access = GENERIC_READ;
            error = attempt();
        }
    }
    if (error) return error;
    if (!create) {
        // Reject case folds and DOS short aliases. FILE_CREATE still refuses
        // a second spelling on a case-insensitive Windows volume.
        if (int e = check_spelling(handle.get(), name)) return e;
    }
    add_node(path, {});
    auto& child = *nodes_.at(path);
    child.picked = parent.picked;
    child.picked_handle = handle;
    child.device = parent.device;
    child.directory = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    child.data_volume = true;
    child.mode = child.directory ? 0755 : (access & GENERIC_WRITE) ? 0644 : 0444;
    child.uid = p.euid();
    child.gid = p.egid();
    const auto ticks = uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32 | info.ftLastWriteTime.dwLowDateTime;
    child.modification_time = std::array<int64_t, 2>{int64_t(ticks / 10000000) - 11644473600, int64_t(ticks % 10000000) * 100};
    if (!child.directory)
        child.storage = std::make_shared<DataFile>(handle, uint64_t(info.nFileSizeHigh) << 32 | info.nFileSizeLow);
    return 0;
}

std::map<std::string, KernelFiles::DirectoryEntry> KernelFiles::picked_children(const Node& dir) {
    std::map<std::string, DirectoryEntry> result;
    std::vector<uint8_t> data(65536);
    auto kind = FileIdBothDirectoryRestartInfo;
    while (GetFileInformationByHandleEx(dir.picked_handle.get(), kind, data.data(), DWORD(data.size()))) {
        kind = FileIdBothDirectoryInfo;
        for (size_t offset = 0;;) {
            const auto* entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(data.data() + offset);
            std::wstring leaf(entry->FileName, entry->FileNameLength / sizeof(wchar_t));
            if (!(entry->FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) && !component_error(leaf)) {
                auto name = utf8(leaf);
                const auto full = dir.path + "/" + name;
                const bool directory = (entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                // FILE_ID_BOTH_DIR_INFO lacks the hard-link count. Inspect an
                // uncached file without ever opening its contents for reading.
                PickHandle probe;
                BY_HANDLE_FILE_INFORMATION info{};
                if (full.size() < 1024 && (directory || nodes_.contains(full) ||
                    !relative_pick(dir.picked_handle.get(), leaf, 0, FILE_NON_DIRECTORY_FILE, false, probe, info)))
                    result.emplace(name, DirectoryEntry{name, inode_for(full), directory});
            }
            if (!entry->NextEntryOffset) break;
            offset += entry->NextEntryOffset;
        }
    }
    const auto error = GetLastError();
    if (error != ERROR_NO_MORE_FILES && error != ERROR_FILE_NOT_FOUND) throw DataFile::PickError(pick_error(error));
    return result;
}

int KernelFiles::remove_picked(Node& node) {
    FILE_DISPOSITION_INFO_EX info{FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS};
    if (!SetFileInformationByHandle(node.picked_handle.get(), FileDispositionInfoEx, &info, sizeof info))
        return pick_error(GetLastError());
    return 0;
}

extern "C" NTSYSAPI NTSTATUS NTAPI NtSetInformationFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);

int KernelFiles::rename_picked(Node& node, Node& parent, const std::string& path, Node* target) {
    const auto leaf = path.substr(path.rfind('/') + 1);
    const auto name = wide(leaf);
    if (utf8(name) != leaf) return 22;
    if (int error = component_error(name)) return error;
    std::vector<uint8_t> bytes(sizeof(FILE_RENAME_INFO) + name.size() * sizeof(wchar_t));
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(bytes.data());
    info->RootDirectory = parent.picked_handle.get();
    info->ReplaceIfExists = target != nullptr;
    info->FileNameLength = DWORD(name.size() * sizeof(wchar_t));
    std::memcpy(info->FileName, name.data(), info->FileNameLength);
    if (target) {
        // Drop only our cache reference to a closed destination. A live fd
        // must keep the old handle. Never remove the target before rename.
        if (nodes_.at(path).use_count() > 2 || !target->shared_pages.empty()) return 16;
        target->storage.reset();
        target->picked_handle.reset();
    }
    IO_STATUS_BLOCK io{};
    const NTSTATUS status = NtSetInformationFile(node.picked_handle.get(), &io, info, ULONG(bytes.size()),
                                                FILE_INFORMATION_CLASS(10)); // FileRenameInformation
    if (status >= 0) return 0;
    if (target) {
        nodes_.erase(path); // look up its current identity on the next walk
        namespace_paths_.erase(path);
        resolved_parent_ = {};
    }
    return pick_error(RtlNtStatusToDosError(status));
}
