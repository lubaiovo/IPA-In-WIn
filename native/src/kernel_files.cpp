#include "kernel_files.h"
#include "../guest/shim/picker_bridge.h"
#include "photo_library.h"
#include "multipath.h"
#include "file_page.h"
#include "guest_process.h"
#include "layout.h"
#include "interface_ioctl.h"
#include "network_interfaces.h"
#include "socket_options.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <climits>
#include <cstring>
#include <sstream>
#include <set>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#else
#include <unistd.h>
#endif

namespace ipa {
namespace {
// xnu-10002.81.5 bsd/sys/fcntl.h (FMASK, FCNTLFLAGS) and
// sys/_types/_o_{sync,dsync}.h. vn_write maps both bits to IO_SYNC.
constexpr uint32_t vnode_sync_flags = 0x80u | 0x400000u;
constexpr uint32_t vnode_status_flags = 0x4000804fu | vnode_sync_flags;
// Diagnostics only: IPA_FILE_LOCK_STATS prints, when the runner exits, how long
// file calls waited for the namespace lock and how long they ran after taking
// it (calls that block release it, so their time includes the wait).
struct FileLockStats {
    const bool enabled = std::getenv("IPA_FILE_LOCK_STATS") != nullptr;
    std::array<std::atomic<uint64_t>, 1024> wait_ns{}, run_ns{}, calls{}, longest_ns{};
    void report() {
        if (!enabled) return;
        std::vector<size_t> order;
        for (size_t i = 0; i < calls.size(); ++i) if (calls[i]) order.push_back(i);
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return run_ns[a] + wait_ns[a] > run_ns[b] + wait_ns[b]; });
        for (size_t i = 0; i < order.size() && i < 30; ++i) {
            const size_t n = order[i];
            std::fprintf(stderr, "[file-lock] syscall %zu: %llu calls, waited %.1f ms, ran %.1f ms, longest %.1f ms\n", n,
                         (unsigned long long)calls[n].load(), wait_ns[n] / 1e6, run_ns[n] / 1e6, longest_ns[n] / 1e6);
        }
        std::fflush(stderr);
    }
} file_lock_stats;
} // namespace

void KernelFiles::report_lock_statistics() { file_lock_stats.report(); }

namespace {
struct FileLockTimer {
    size_t call;
    std::chrono::steady_clock::time_point requested = std::chrono::steady_clock::now(), locked{};
    void took_lock() {
        locked = std::chrono::steady_clock::now();
        file_lock_stats.wait_ns[call] += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(locked - requested).count());
    }
    ~FileLockTimer() {
        if (locked == std::chrono::steady_clock::time_point{}) return;
        const auto ran = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - locked).count());
        file_lock_stats.run_ns[call] += ran;
        ++file_lock_stats.calls[call];
        auto longest = file_lock_stats.longest_ns[call].load();
        while (ran > longest && !file_lock_stats.longest_ns[call].compare_exchange_weak(longest, ran)) {}
    }
};

// All ABI constants below: xnu-10002.81.5 bsd/sys/{errno,fcntl,stat,mman}.h.
void result(Cpu& c, uint64_t value, bool error = false) {
    c.set_x(0, value);
    c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
}
// Consume a component, leaving the input positioned at the next component.
std::string_view next_component(std::string_view& path) {
    const size_t slash = path.find('/');
    const auto component = path.substr(0, slash);
    const auto next = path.find_first_not_of('/', slash);
    path = next == path.npos ? std::string_view{} : path.substr(next);
    return component;
}

std::string normalize(std::string_view path) {
    std::string out;
    out.reserve(path.size());
    while (!path.empty()) {
        const auto part = next_component(path);
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (!out.empty()) out.resize(out.rfind('/'));
        } else {
            out.push_back('/');
            out.append(part);
        }
    }
    if (out.empty()) out.push_back('/');
    return out;
}

bool below_path(std::string_view path, std::string_view parent) {
    return path.size() > parent.size() && path.starts_with(parent) && path[parent.size()] == '/';
}
constexpr std::string_view cache_directory = "/System/Library/Caches/com.apple.dyld/";
// 21D61 APFS apfs_vnop_setattr, access/modify blocks at 0xfffffff02a1e9488
// and 0xfffffff02a1e9558: reduce nanoseconds, checked add/multiply/add, and
// saturate to a signed 64-bit nanosecond timestamp on overflow. The getattr
// helper at 0xfffffff02a27ce9c splits it with signed division/remainder.
// See docs/analysis/filesystem-time-plan.md for the matching binary evidence.
std::array<int64_t, 2> apfs_file_time(int64_t seconds, int64_t nanoseconds) {
    constexpr int64_t scale = 1000000000;
    constexpr auto lo = INT64_MIN, hi = INT64_MAX;
    const int64_t quotient = nanoseconds / scale, remainder = nanoseconds % scale;
    const int64_t limit = seconds <= 0 ? lo : hi;
    int64_t total = limit;
    if (!((quotient > 0 && seconds > hi - quotient) ||
          (quotient < 0 && seconds < lo - quotient))) {
        const int64_t adjusted = seconds + quotient;
        if (adjusted >= lo / scale && adjusted <= hi / scale) {
            const int64_t base = adjusted * scale;
            if (!((remainder > 0 && base > hi - remainder) ||
                  (remainder < 0 && base < lo - remainder)))
                total = base + remainder;
        }
    }
    return {total / scale, total % scale};
}

std::string cache_path(const DyldCache::File& file) {
    const auto name = file.path.filename().u8string();
    return std::string(cache_directory).append(reinterpret_cast<const char*>(name.data()), name.size());
}

uint32_t mount_flags(bool root, bool writable) {
    // xnu-10002.81.5 bsd/sys/mount.h: MNT_LOCAL, MNT_ROOTFS and MNT_RDONLY.
    return 0x1000u | (root ? 0x4000u : 0u) | (writable ? 0u : 1u);
}

// xnu-10002.81.5 bsd/vfs/vfs_xattr.c::xattr_validatename and
// vfs_utfconv.c::utf8_validatestr. BMP FFFE/FFFF and surrogates are invalid.
bool valid_xattr_name(const std::string& name) {
    for (size_t i = 0; i < name.size();) {
        uint8_t lead = name[i++];
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        unsigned tails = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (name.size() - i < tails) return false;
        uint32_t point = lead & (0x3f >> tails);
        for (unsigned n = 0; n < tails; ++n) {
            uint8_t next = name[i++];
            if ((next & 0xc0) != 0x80) return false;
            point = (point << 6) | (next & 0x3f);
        }
        if ((tails == 2 && point < 0x800) || (tails == 3 && point < 0x10000) ||
            (point >= 0xd800 && point <= 0xdfff) || point == 0xfffe || point == 0xffff ||
            point > 0x10ffff) return false;
    }
    return !name.empty();
}

// xnu-10002.81.5 bsd/vfs/vfs_attrlist.c getvolattrlist and
// getvolattrlist_fixupattrs; field widths and capabilities from bsd/sys/attr.h.
// These mounts do not store a volume label, birth time or persistent UUID.
// The space of the host volume that keeps the data volume. Without saved state
// the contents are in committed memory. There is no separate inode allocation pool.
std::optional<KernelFiles::VolumeSpace> data_volume_space(const std::filesystem::path& directory) {
    if (!directory.empty()) {
        std::error_code error;
        const auto space = std::filesystem::space(directory, error);
        if (error) return {};
        return KernelFiles::VolumeSpace{space.capacity, space.available};
    }
#ifdef _WIN32
    MEMORYSTATUSEX memory{sizeof(MEMORYSTATUSEX)};
    if (!GlobalMemoryStatusEx(&memory)) return {};
    return KernelFiles::VolumeSpace{memory.ullTotalPageFile, memory.ullAvailPageFile};
#else
    const long page = sysconf(_SC_PAGESIZE), total = sysconf(_SC_PHYS_PAGES), free = sysconf(_SC_AVPHYS_PAGES);
    if (page <= 0 || total < 0 || free < 0) return {};
    return KernelFiles::VolumeSpace{uint64_t(total) * page, uint64_t(free) * page};
#endif
}
// The statfs identity of a mount: f_type (vfs_typenum), f_iosize,
// f_mntonname, f_mntfromname and f_fstypename, as getfsstat reports them.
struct VolumeIdentity { uint32_t type, io_size; const char *mount_point, *mounted_from, *type_name; };
std::vector<uint8_t> volume_attributes(uint32_t device, uint32_t flags, const uint32_t* attrs,
                                       uint64_t options, uint64_t capacity, const KernelFiles::VolumeSpace& space,
                                       const VolumeIdentity& identity) {
    constexpr uint32_t returned = 0x80000000, birth_time = 0x200;
    constexpr uint32_t fs_type = 1, signature = 2, vol_size = 4, vol_free = 8, vol_available = 0x10, vol_used = 0x800000;
    constexpr uint32_t min_allocation = 0x20, allocation_clump = 0x40, io_block = 0x80;
    constexpr uint32_t object_counts[] = {0x100, 0x200, 0x400, 0x800}; // OBJCOUNT, FILECOUNT, DIRCOUNT, MAXOBJCOUNT
    constexpr uint32_t mount_point = 0x1000, vol_name = 0x2000, mountflags = 0x4000, mounted_device = 0x8000;
    constexpr uint32_t encodings = 0x10000, caps = 0x20000, uuid = 0x40000, type_name = 0x100000, subtype = 0x200000;
    constexpr uint32_t quota = 0x10000000, reserved_size = 0x20000000, attr_info = 0x40000000;
    constexpr uint32_t packed = fs_type | signature | vol_size | vol_free | vol_available | vol_used | min_allocation |
                                allocation_clump | io_block | mount_point | mountflags | mounted_device | caps | type_name |
                                subtype | attr_info;
    // What these mounts do not have. xnu omits it, or packs zero for FSOPT_PACK_INVAL_ATTRS.
    constexpr uint32_t absent = 0xf00 | vol_name | encodings | uuid | quota | reserved_size;
    const uint32_t common = attrs[1], volume = attrs[2];
    if (!volume || (common & ~(returned | birth_time | 6u)) ||
        (volume & ~(0x80000000u | packed | absent)) ||
        attrs[3] || attrs[4] || attrs[5] || (options & ~0xdu)) return {};
    const bool with_mask = (common & returned) != 0;
    const bool pack_invalid = (options & 8) != 0;
    std::array<uint32_t, 5> actual{common & (returned | 6u), volume & packed};
    std::vector<uint8_t> out(4);
    auto append = [&](const auto& value) {
        const size_t start = out.size();
        out.resize(start + sizeof value);
        std::memcpy(out.data() + start, &value, sizeof value);
    };
    // attrlist_pack_string: an attrreference in the fixed section, the
    // string in the variable section in packing order.
    std::vector<std::pair<size_t, std::string>> strings;
    auto reference = [&](std::string text) {
        strings.emplace_back(out.size(), std::move(text));
        append(uint64_t(0));
    };
    if (with_mask) append(actual);
    if (common & 2) append(device);
    if (common & 4) append(uint64_t(device));
    size_t omitted = 0;
    auto unavailable = [&](size_t width) {
        if (pack_invalid) out.resize(out.size() + width);
        else omitted += width;
    };
    if (common & birth_time) unavailable(16);
    // The order of getvolattrlist: SPACEUSED follows SPACEAVAIL, the type's name and the subtype come last. The sizes are
    // whole blocks, as in statfs. A file system without f_signature has 'BD', and one without f_bused uses what is not free.
    constexpr uint64_t block = 16384;
    const uint64_t total = (space.size + block - 1) / block * block, free = space.free / block * block;
    if (volume & fs_type) append(identity.type);
    if (volume & signature) append(uint32_t(0x4244));
    if (volume & vol_size) append(total);
    if (volume & vol_free) append(free);
    if (volume & vol_available) append(free);
    if (volume & vol_used) append(total - free);
    if (volume & min_allocation) append(block);
    if (volume & allocation_clump) append(block);
    if (volume & io_block) append(identity.io_size);
    for (const uint32_t bit : object_counts) if (volume & bit) unavailable(4);
    if (volume & mount_point) reference(identity.mount_point);
    // No label: f_vol_name is the empty string allocated by getvolattrlist.
    if (volume & vol_name) {
        if (pack_invalid) reference("");
        else omitted += 8;
    }
    if (volume & mountflags) append(flags); // getvolattrlist packs uint32_t mnt_flag here
    if (volume & mounted_device) reference(identity.mounted_from);
    if (volume & encodings) {
        if (!with_mask || pack_invalid) append(~uint64_t(0)); // "return all encodings"
        else omitted += 8;
    }
    if (volume & caps) {
        // getvolattrlist supplies ATTRLIST and USERACCESS, marks EXTENDED_SECURITY
        // known but absent, and validates NO_IMMUTABLE_FILES and NO_PERMISSIONS.
        append(std::array<uint32_t, 8>{0, 0x802, 0, 0, 0x600000, 0xc02, 0, 0});
    }
    if (volume & uuid) unavailable(16);
    if (volume & quota) unavailable(8);
    if (volume & reserved_size) unavailable(8);
    if (volume & attr_info) {
        // xnu VFS_DFLT_ATTR_{CMN,VOL,DIR,FILE,CMN_EXT}, followed by nativeattr.
        append(std::array<uint32_t, 10>{0xc63fcdbf, 0x7013d0ff, 5, 0x362f, 0x3f8});
    }
    if (volume & type_name) reference(identity.type_name);
    if (volume & subtype) append(uint32_t(0));
    // getvolattrlist calculates fixedsize before removing unsupported fields;
    // the variable section starts after it.
    out.resize(out.size() + omitted);
    for (const auto& [at, text] : strings) {
        const uint32_t fields[] = {uint32_t(out.size() - at), uint32_t(text.size() + 1)};
        std::memcpy(out.data() + at, fields, sizeof fields);
        out.insert(out.end(), text.begin(), text.end());
        out.resize((out.size() + 1 + 3) & ~size_t(3));
    }
    const uint32_t length = uint32_t(options & 4 ? out.size() : std::min<uint64_t>(capacity, out.size()));
    std::memcpy(out.data(), &length, 4);
    return out;
}
}

// The space of a mount of getfsstat64. The read-only ones hold what their contents take and have nothing free.
std::optional<KernelFiles::VolumeSpace> KernelFiles::volume_space(const Process& p, bool data, bool root) {
    if (data) return data_volume_space(volume_directory_);
    VolumeSpace out;
    if (!root) {
        for (const auto& file : p.cache->files()) out.size += file.size;
        out.files = p.cache->files().size() + 1;
        return out;
    }
    std::set<std::string> paths{"/"};
    auto add = [&](std::string path, uint64_t size) {
        out.size += size;
        while (!path.empty()) {
            paths.insert(path);
            const auto slash = path.rfind('/');
            if (slash == std::string::npos) break;
            path.resize(slash);
        }
    };
    if (bundle_) for (const auto& member : bundle_->list()) {
        if (const auto size = bundle_->size(member)) add(mounted_root_ + "/" + member, *size);
    }
    for (const auto& [path, node] : nodes_)
        if (!node->data_volume && !node->mapped_bytes && !node->directory && (!bundle_ || !path.starts_with(mounted_root_ + "/")))
            add(path, node->size());
    out.files = paths.size();
    return out;
}

std::optional<uint64_t> KernelFiles::disk_size() {
    const auto space = data_volume_space(volume_directory_);
    return space ? std::optional((space->size + 16383) / 16384 * 16384) : std::nullopt;
}

uint64_t KernelFiles::inode_for(const std::string& path) {
    auto [it, inserted] = inode_numbers_.try_emplace(path, next_inode_);
    if (inserted) ++next_inode_;
    return it->second;
}

uint32_t KernelFiles::Node::posix_mode() const {
    const uint32_t type = char_device ? 0020000 : fifo ? 0010000 : socket ? 0140000 : symlink ? 0120000 : directory ? 0040000 : 0100000;
    return type | (from_root || from_system_image || data_volume || char_device ? mode & 07777 : directory ? 0555 : 0444);
}

namespace {
// The device keeps /private/var on a separate writable APFS data volume; the
// system-volume archive only carries the /var -> private/var symlink. These
// are the data-volume directories every iOS device has at first boot that a
// mobile-uid process reaches (its passwd home is /var/mobile), with their
// standard ownership: root 0755 for /private/var, mobile 0755 for the home
// and its Library, root 01777 for the shared temporary directory.
struct DataDirectory { const char* path; uint32_t mode, uid; };
constexpr uint32_t data_device = 2; // virtual data volume; root has fsid 1
constexpr DataDirectory kDataVolume[] = {
    {"/private/var", 0755, 0},
    // 21D61 ContainerManagerCommon 0x1d24a1b50..1bd0 creates this as
    // root with 0755. Only its Bundle child is on the read-only mount.
    {"/private/var/containers", 0755, 0},
    {"/private/var/mobile", 0755, 501},
    {"/private/var/mobile/Library", 0755, 501},
    {"/private/var/mobile/Library/Caches", 0755, 501},
    {"/private/var/mobile/Library/Preferences", 0755, 501},
    // mobile's TMPDIR (passwd home + /tmp, as launchd sets it): a daemon
    // running as mobile (geod) downloads into it. Mode as the home; not yet
    // compared with a device listing.
    {"/private/var/mobile/tmp", 0755, 501},
    // root's passwd home: containermanagerd (root) stops with
    // USER_HOME_DIRECTORY_MISSING without it. Mode as /private/var; not yet
    // compared with a device listing.
    {"/private/var/root", 0755, 0},
    // _installd (33:33), the --bundle-container-owner of containermanagerd,
    // whose passwd home it checks at start.
    {"/private/var/installd", 0755, 33},
    // trustd (_trustd, 282:282) keeps its trust settings, OTA PKI assets
    // and exception counters under /private/var/protected/trustd
    // (SecCopyURLForFileInParameterizedKeychainDirectory) and cannot create
    // it below root's /private/var/protected. Modes as /private/var; not yet
    // compared with a device listing.
    {"/private/var/protected", 0755, 0},
    {"/private/var/protected/trustd", 0755, 282},
    {"/private/var/tmp", 01777, 0},
    // The 21D61 AppleKeyStore framework's data-volume protection-class table
    // (cache 0x22e5aa040, 48-byte rows {path below /private/var, length,
    // flags, mode, owner, group, class}, walked with fts by its migration
    // code) lists these as root:wheel. keybagd reads its bags from and
    // usermanagerd writes persona.kb into /private/var/keybags; usermanagerd
    // logs to /private/var/logs/usermanagerd.log.0.
    {"/private/var/keybags", 0700, 0},
    {"/private/var/logs", 0755, 0},
    // The time zone data and the chosen zone, see device_settings.cpp.
    {"/private/var/db", 0755, 0},
    {"/private/var/db/timezone", 0755, 0},
};
}

std::array<int64_t, 2> KernelFiles::Node::stat_time(bool change) const {
    if (from_root) return {mtime, 0};
    const auto ns = change && changed_ns ? changed_ns : created_ns;
    return {int64_t(ns / 1000000000), int64_t(ns % 1000000000)};
}

void KernelFiles::Node::mark_modified() {
    // bsd/vfs/vfs_vnops.c::vn_stat: st_mtimespec and st_ctimespec are
    // separate vnode attributes. A data write marks both at the same instant.
    changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    modification_time = stat_time(true);
}

// 21D61 Sandbox 0xfffffff02a17d490..514: CS_INSTALLER (cs_blobs.h)
// or the boolean entitlement named by the class. Only platform signatures
// can grant these privileges, including on a development device.
static bool storage_entitled(const Process& p, const std::string& name) {
    const auto& sig = p.executable_signature;
    if (!(p.static_trust == true || p.cryptex_trust == true) || !sig || p.invalid_code_pages) return false;
    return (sig->flags & 8) || signed_boolean_entitlement(*sig, "com.apple.rootless.storage." + name) == true;
}

bool KernelFiles::storage_access(const Process& p, const Node& node, bool require_class) {
    // vfs_subr.c:10317 inherits UF_DATAVAULT, not the root's xattr.
    // Follow a strictly shorter parent path under the namespace lock.
    const Node* current = &node;
    for (;;) {
        if (!current->xattrs.empty()) {
            const auto it = current->xattrs.find("com.apple.rootless");
            if (it != current->xattrs.end())
                return storage_entitled(p, std::string(it->second.begin(), it->second.end()));
        }
        if (!require_class && !(current->flags & 0x80)) return true;
        require_class = true;
        const auto slash = current->path.rfind('/');
        if (!slash || slash == std::string::npos) return false;
        const auto parent = p.files.nodes_.find(current->path.substr(0, slash));
        if (parent == p.files.nodes_.end() || !parent->second->directory ||
            parent->second->path.size() >= current->path.size()) return false;
        current = parent->second.get();
    }
}

int KernelFiles::set_storage_class(Cpu& c, int fd, const std::string& name) {
    if (!storage_entitled(c.proc, name)) return 1; // EPERM
    std::unique_lock lock(mutex_);
    const auto it = descriptors_.find(fd);
    if (it == descriptors_.end() || !it->second.file->node) return 9; // EBADF
    auto& node = *it->second.file->node;
    // 0xfffffff02a17d664..70c: policy, KAUTH_VNODE_WRITE_EXTATTRIBUTES
    // (bsd/sys/kauth.h), set com.apple.rootless without the trailing NUL.
    if (!storage_access(c.proc, node)) return 1;
    if (!node.data_volume) return 30;
    if (node.immutable(true)) return 1;
    if (!(access_bits(c.proc, node) & 2)) return 13;
    node.xattrs.insert_or_assign("com.apple.rootless", std::vector<uint8_t>(name.begin(), name.end()));
    node.changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    resolved_parent_ = {}; // shared name cache, including other tasks
    if (post_vnode_hint(node, 0x08)) { // kpi_vfs.c VNOP_SETXATTR, NOTE_ATTRIB
        lock.unlock();
        c.proc.kernel.file_events_changed(c);
    }
    return 0;
}

uint32_t KernelFiles::access_bits(const Process& p, const Node& n) {
    if (!storage_access(p, n)) return 0;
    // xnu-10002.81.5 bsd/vfs/vfs_subr.c vnode_authorize_posix: the owner
    // bits when the vnode's uid is the caller's euid, else the group bits
    // when its gid is the caller's egid, else the other bits. The superuser
    // (vnode_authorize_callback_int, kauth_cred_issuser) may read and write
    // anything, and execute a file only with some execute bit (a directory
    // can always be searched).
    const uint32_t mode = n.posix_mode() & 0777;
    if (p.euid() == 0) return 6 | (n.directory || (mode & 0111) ? 1 : 0);
    return (n.uid == p.euid() ? mode >> 6 : p.group_member(n.gid) ? mode >> 3 : mode) & 7;
}

uint32_t KernelFiles::user_access(const Process& p, const Node& n) {
    // Nothing can write the mounts other than the data volume (EROFS).
    const uint32_t bits = access_bits(p, n);
    return (n.data_volume && (!n.immutable(n.directory) || n.fifo || n.socket)) || n.char_device ? bits : bits & 5;
}

// xnu-10002.81.5 bsd/sys/attr.h; bsd/vfs/vfs_attrlist.c
// getattrlist_setupvattr, attr_pack_common/dir/file/common_extended,
// attrlist_pack_string and getattrlist_pack. Variable data follows the full
// requested fixed-size region even when unavailable attributes are omitted.
std::vector<uint8_t> KernelFiles::vnode_attributes(const Process& p, const Node& n, const uint32_t* a, uint64_t options,
                                                  uint64_t capacity) {
    constexpr uint32_t returned = 0x80000000;
    constexpr uint32_t entry_error = 0x20000000; // ATTR_CMN_ERROR, bsd/sys/attr.h
    const bool with_bitmap = (a[1] & returned) != 0;
    // Without a returned bitmap the ABI has a fixed layout for all requested
    // attributes. Support the vnode identity fields that these mounts supply.
    constexpr uint32_t creation_time = 0x200; // bsd/sys/attr.h ATTR_CMN_CRTIME
    constexpr uint32_t modification_time = 0x400, change_time = 0x800, access_time = 0x1000; // bsd/sys/attr.h
    constexpr uint32_t finder_info = 0x4000; // bsd/sys/attr.h ATTR_CMN_FNDRINFO
    // What none of these mounts has, as on a volume whose VNOP_GETATTR leaves it
    // unsupported: BKUPTIME, GEN_COUNT, DOCUMENT_ID, UUID, GRPUUID, ADDEDTIME and
    // DATA_PROTECT_FLAGS; of the extended ones CLONEID to CLONE_REFCNT.
    constexpr uint32_t missing = 0x51982000, missing_extended = 0x1f00;
    // getattrlist_setupvattr sizes and validates only the type-specific
    // group of the actual vnode. attr_pack_dir/file makes the same choice.
    const uint32_t dir_attrs = n.directory ? a[3] : 0;
    const uint32_t file_attrs = n.directory ? 0 : a[4];
    const uint32_t extended = options & 0x20 ? a[5] : 0; // FSOPT_ATTR_CMN_EXTENDED
    const bool pack_invalid = options & 8;
    if (pack_invalid && !with_bitmap) return {};
    // vfs_attr_pack_internal: without a returned bitmap everything has to be there.
    if (!with_bitmap && ((a[1] & missing) || (extended & missing_extended))) return {};
    if (a[2] || (dir_attrs & ~0x3fu) || (file_attrs & ~0x363fu) || (extended & ~0x1ffcu) ||
        (!(options & 0x20) && ((a[1] & 0x180000) || (a[5] & 0x1ffc)))) return {};
    std::array<uint32_t, 5> actual{returned};
    std::vector<uint8_t> out(sizeof(uint32_t) + (with_bitmap ? sizeof actual : 0));
    size_t unused = 0;
    auto unavailable = [&](size_t size) {
        if (pack_invalid) out.resize(out.size() + size);
        else unused += size;
    };
    auto field = [&](size_t group, uint32_t bit, const auto& value) {
        if (!(a[group + 1] & bit)) return;
        actual[group] |= bit;
        const size_t at = out.size();
        out.resize(at + sizeof value);
        std::memcpy(out.data() + at, &value, sizeof value);
    };
    struct StringField { size_t at; std::string value; bool empty = false; };
    std::vector<StringField> strings;
    auto string_field = [&](uint32_t bit, std::string value) {
        if (!(a[1] & bit)) return;
        strings.push_back({out.size(), std::move(value)});
        field(0, bit, uint64_t(0)); // attrreference_t, resolved after fixed fields
    };
    const std::string name = n.path == "/" ? "/" : n.path.substr(n.path.rfind('/') + 1);
    // xnu-10002.81.5 vfs_attrlist.c::attr_pack_common packs the error
    // before the name. A valid-only bitmap omits it on success.
    if (!with_bitmap || pack_invalid) field(0, entry_error, uint32_t(0));
    else if (a[1] & entry_error) unused += 4;
    string_field(1, name);
    field(0, 2, n.device);
    field(0, 4, uint64_t(n.device)); // same fsid_t pair as getfsstat64
    field(0, 8, n.fifo ? 7u : n.socket ? 6u : n.symlink ? 5u : n.directory ? 2u : 1u);
    field(0, 0x10, uint32_t(25)); // v_tag: VT_APFS, as the volumes of a device
    // attr_pack_common: va_fileid is used when there is no separate va_linkid.
    // These mounts do not set VA_64BITOBJIDS. fsobj_id_t has a 32-bit file
    // number and a zero generation; ATTR_CMN_FILEID below is always 64-bit.
    field(0, 0x20, std::array<uint32_t, 2>{uint32_t(n.inode), 0});
    field(0, 0x40, std::array<uint32_t, 2>{uint32_t(n.inode), 0}); // ATTR_CMN_OBJPERMANENTID
    // ATTR_CMN_PARENTID and PAROBJID: file ID of the directory that holds the
    // name. vattr_get_alt_data / getattrlist_fixupattrs: our namespace root has
    // neither va_parentid nor a cached v_parent.
    std::optional<uint64_t> parent_id;
    if ((a[1] & 0x4000080) && n.path != "/") {
        const auto parent = n.path.substr(0, std::max<size_t>(1, n.path.rfind('/')));
        if (const auto it = nodes_.find(parent); it != nodes_.end() && it->second->inode) parent_id = it->second->inode;
        else if (const auto known = inode_numbers_.find(parent); known != inode_numbers_.end()) parent_id = known->second;
        else return {};
    } else if ((a[1] & 0x4000080) && !with_bitmap) return {};
    if (parent_id) field(0, 0x80, std::array<uint32_t, 2>{uint32_t(*parent_id), 0});
    else if (a[1] & 0x80) unavailable(8);
    // No text encoding of the name: UTF-8 is kTextEncodingMacUnicode.
    if (!with_bitmap) field(0, 0x100, uint32_t(0x7e));
    else if (a[1] & 0x100) unavailable(4);
    field(0, creation_time, n.birth_time.value_or(n.stat_time()));
    field(0, modification_time, n.modification_time.value_or(n.stat_time()));
    field(0, change_time, n.stat_time(true));
    field(0, access_time, n.access_time.value_or(n.stat_time()));
    if (a[1] & 0x2000) unavailable(16);
    if (a[1] & finder_info) {
        // vfs_attrlist.c attr_pack_common reads the 32-byte FinderInfo xattr.
        // With RETURNED_ATTRS alone, ENOATTR omits the field; the requested
        // fixed region still determines the start of the variable data.
        std::array<uint8_t, 32> bytes{};
        auto it = n.xattrs.find("com.apple.FinderInfo");
        if (it != n.xattrs.end()) {
            if (it->second.size() != bytes.size()) return {};
            std::copy(it->second.begin(), it->second.end(), bytes.begin());
            field(0, finder_info, bytes);
        } else if (!with_bitmap || pack_invalid) field(0, finder_info, bytes);
        else unused += bytes.size();
    }
    field(0, 0x8000, n.uid);
    field(0, 0x10000, n.gid);
    field(0, 0x20000, n.posix_mode());
    field(0, 0x40000, n.flags); // the read-only mounts have no BSD file flags
    // These virtual mounts have no write generation, document ID, group UUID,
    // added time or data protection class. attr_pack_common omits these
    // values when RETURNED_ATTRS is requested without PACK_INVAL_ATTRS.
    if (a[1] & 0x80000) unavailable(4);
    if (a[1] & 0x100000) unavailable(4);
    field(0, 0x200000, user_access(p, n)); // attr_pack_common ATTR_CMN_USERACCESS
    if (a[1] & 0x400000) {
        // ATTR_CMN_EXTENDED_SECURITY of a file without an ACL: a reference to
        // nothing, or no field at all beside a bitmap.
        if (!with_bitmap || pack_invalid) {
            strings.push_back({out.size(), {}, true});
            out.resize(out.size() + 8);
        } else unused += 8;
    }
    if (a[1] & 0x800000) unavailable(16);
    if (a[1] & 0x1000000) unavailable(16);
    field(0, 0x2000000, n.inode);
    if (parent_id) field(0, 0x4000000, *parent_id);
    else if (a[1] & 0x4000000) unavailable(8);
    string_field(0x8000000, n.path);
    if (a[1] & 0x10000000) unavailable(16); // ATTR_CMN_ADDEDTIME
    if (a[1] & 0x40000000) unavailable(4);  // ATTR_CMN_DATA_PROTECT_FLAGS
    if (n.directory) {
        field(2, 1, uint32_t(1));
        // vfs_attrlist.c attr_pack_dir: ATTR_DIR_ENTRYCOUNT is va_nchildren
        // (sys/vnode.h), before the synthetic dot entries of getdirentries.
        if (dir_attrs & 2) field(2, 2, uint32_t(directory_children(p, n.path).size()));
        field(2, 4, uint32_t(n.path == "/" || n.path == "/System/Library/Caches/com.apple.dyld"));
        field(2, 8, (n.data_length() + 511) & ~uint64_t(511)); // ALLOCSIZE, IOBLOCKSIZE, DATALENGTH, as stat
        field(2, 0x10, uint32_t(16384));
        field(2, 0x20, uint64_t(n.data_length()));
    } else {
        field(3, 1, uint32_t(n.links)); // ATTR_FILE_LINKCOUNT
        const auto length = n.data_length();
        // vfs_attrlist.c::attr_pack_file. The same allocation and I/O size
        // are reported by fstat. Our regular files have no device number.
        const auto allocation = (length + 511) & ~uint64_t(511);
        // xnu-10002.81.5 vfs_attrlist.c::attr_pack_file obtains the alternate
        // fork from XATTR_RESOURCEFORK_NAME. The mount block size reported by
        // statfs64 determines its allocation, including zero for an absent fork.
        uint64_t resource_length = 0;
        if (file_attrs & 0x3006) {
            auto resource = n.xattrs.find("com.apple.ResourceFork");
            if (resource != n.xattrs.end()) resource_length = resource->second.size();
        }
        const uint64_t resource_allocation = (resource_length + 16383) & ~uint64_t(16383);
        field(3, 2, length + resource_length); // ATTR_FILE_TOTALSIZE
        field(3, 4, allocation + resource_allocation);
        field(3, 8, uint32_t(16384));
        if (!with_bitmap || pack_invalid) field(3, 0x10, uint32_t(0)); // ATTR_FILE_CLUMPSIZE is deprecated
        else if (file_attrs & 0x10) unused += 4;
        field(3, 0x20, uint32_t(0)); // attr_pack_file with a non-device vnode
        field(3, 0x200, length);
        field(3, 0x400, allocation);
        field(3, 0x1000, resource_length); // ATTR_FILE_RSRCLENGTH
        field(3, 0x2000, resource_allocation); // ATTR_FILE_RSRCALLOCSIZE
    }
    // attr_pack_common_extended, in its order. calc_varsize: RELPATH is the
    // path from the root of the mount. Nothing is cloned here, so all that a
    // file occupies would be free without it (PRIVATESIZE). ATTR_CMNEXT_LINKID:
    // these mounts have no va_linkid, so it is va_fileid.
    if (extended & 4) {
        const std::string mount = n.data_volume ? "/private/var" : "/System/Library/Caches/com.apple.dyld";
        const bool under = n.path == mount || n.path.starts_with(mount + "/");
        strings.push_back({out.size(), !under ? n.path : n.path == mount ? "/" : n.path.substr(mount.size())});
        field(4, 4, uint64_t(0));
    }
    if (extended & 8) {
        const auto fork = n.xattrs.find("com.apple.ResourceFork");
        field(4, 8, ((n.data_length() + 511) & ~uint64_t(511)) +
                    (fork == n.xattrs.end() ? 0 : (uint64_t(fork->second.size()) + 16383) & ~uint64_t(16383)));
    }
    field(4, 0x10, uint64_t(n.inode));
    if (extended & 0x20) {
        // vfs_attrlist.c ATTR_CMNEXT_NOFIRMLINKPATH: build_path with
        // BUILDPATH_NO_FIRMLINK. iOS has no firmlinks, so it is the path (as
        // F_GETPATH_NOFIRMLINK below), packed in the variable data after the name.
        strings.push_back({out.size(), n.path});
        field(4, 0x20, uint64_t(0));
    }
    field(4, 0x40, n.device);
    field(4, 0x80, uint64_t(n.device));
    for (uint32_t bit = 0x100; bit <= 0x1000; bit <<= 1)
        if (extended & bit) unavailable(bit == 0x1000 ? 4 : 8);
    out.resize(out.size() + unused);
    for (const auto& s : strings) {
        if (s.empty) {
            const uint32_t nothing[] = {uint32_t(out.size() - s.at), 0};
            std::memcpy(out.data() + s.at, nothing, sizeof nothing);
            continue;
        }
        const uint32_t ref[] = {uint32_t(out.size() - s.at), uint32_t(s.value.size() + 1)};
        std::memcpy(out.data() + s.at, ref, sizeof ref);
        const size_t start = out.size();
        out.resize(start + ((ref[1] + 3) & ~size_t(3)));
        std::memcpy(out.data() + start, s.value.c_str(), ref[1]);
    }
    const uint32_t reported = uint32_t(options & 4 ? out.size() : std::min<uint64_t>(capacity, out.size()));
    std::memcpy(out.data(), &reported, 4);
    if (with_bitmap) std::memcpy(out.data() + 4, actual.data(), sizeof actual);
    return out;
}

void KernelFiles::add_file(std::string path, std::vector<uint8_t> bytes, const VerifiedCode* signature,
                           uint64_t slice_offset) {
    std::lock_guard lock(mutex_);
    add_node(std::move(path), std::move(bytes), signature, slice_offset);
}

void KernelFiles::add_mapped_file(std::string path, std::span<const uint8_t> bytes, const VerifiedCode* signature,
                                  uint64_t slice_offset) {
    std::lock_guard lock(mutex_);
    const auto normalized = normalize(path);
    add_node(std::move(path), {}, signature, slice_offset);
    auto& node = *nodes_.at(normalized);
    node.mapped_bytes = bytes.data();
    node.mapped_size = bytes.size();
}

bool KernelFiles::has_file(const std::string& path) {
    std::lock_guard lock(mutex_);
    return nodes_.contains(path);
}

bool KernelFiles::install_system_files(const std::function<bool()>& install) {
    std::lock_guard lock(namespace_->system_mutex);
    if (!namespace_->system_files) namespace_->system_files = install();
    return *namespace_->system_files;
}

void KernelFiles::add_node(std::string path, std::vector<uint8_t> bytes, const VerifiedCode* signature,
                           uint64_t slice_offset) {
    auto node = std::make_shared<Node>();
    node->path = normalize(path);
    // xnu-10002.81.5 vfs_subr.c vnode_authattr_new.
    if (const auto slash = node->path.rfind('/'); slash != std::string::npos && slash) {
        const auto parent = nodes_.find(node->path.substr(0, slash));
        if (parent != nodes_.end()) node->flags |= parent->second->flags & 0x80;
    }
    node->bytes = std::move(bytes);
    if (signature) node->signatures.emplace(slice_offset, *signature);
    node->inode = inode_for(node->path);
    // Virtual vnode creation time, distinct from the host file's metadata.
    node->created_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    namespace_paths_.insert(node->path);
    nodes_[node->path] = std::move(node);
    resolved_parent_ = {};
}

bool KernelFiles::add_system_symlink(const std::string& path, std::string target) {
    std::lock_guard lock(mutex_);
    if (nodes_.contains(path) || normalize(path) != path) return false;
    add_node(path, {});
    auto& node = *nodes_.at(path);
    node.symlink = true;
    node.link = std::move(target);
    has_system_symlinks_ = true;
    return true;
}

std::optional<std::vector<uint8_t>> KernelFiles::read_device_file(const std::string& path) {
    std::lock_guard lock(mutex_);
    const auto it = nodes_.find(path);
    if (it == nodes_.end() || it->second->directory || it->second->symlink) return {};
    std::vector<uint8_t> bytes(it->second->size());
    if (!bytes.empty()) it->second->read_bytes(0, bytes.data(), bytes.size());
    return bytes;
}

bool KernelFiles::set_device_file(const std::string& path, std::vector<uint8_t> bytes, uint32_t mode, uint32_t owner) {
    std::lock_guard lock(mutex_);
    if (normalize(path) != path || (nodes_.contains(path) && nodes_.at(path)->directory)) return false;
    add_node(path, std::move(bytes));
    auto& node = *nodes_.at(path);
    node.data_volume = true;
    node.device = data_device;
    node.mode = mode;
    node.uid = node.gid = owner;
    return true;
}

int KernelFiles::save_device_file(const std::string& path, std::vector<uint8_t> bytes, uint32_t mode, uint32_t owner) {
    if (!set_device_file(path, std::move(bytes), mode, owner)) return 22; // EINVAL
    std::lock_guard lock(mutex_);
    dirty_path(path);
    return flush_volume(nullptr, false) ? 0 : 5; // EIO
}

int KernelFiles::make_device_directory(Process& p, const std::string& path, uint32_t mode, uint32_t owner) {
    constexpr std::string_view volume = "/private/var/";
    std::lock_guard lock(mutex_);
    if (normalize(path) != path || !path.starts_with(volume) || path.size() == volume.size()) return 22; // EINVAL
    for (size_t end = volume.size() - 1; end != path.npos;) {
        end = path.find('/', end + 1);
        const auto part = path.substr(0, end);
        auto node = lookup(p, part);
        if (node && !node->directory) return 20; // ENOTDIR
        if (node && node->data_volume) continue;
        // Missing, or there only because a file is in it (lookup), and then nobody can make anything in it.
        resolved_parent_ = {};
        if (!node) {
            add_node(part, {});
            node = nodes_.at(part);
        }
        node->directory = node->data_volume = true;
        node->device = data_device;
        node->mode = mode;
        node->uid = node->gid = owner;
        dirty_path(part);
    }
    return 0;
}

std::optional<std::vector<std::string>> KernelFiles::list_device_directory(Process& p, const std::string& path) {
    std::lock_guard lock(mutex_);
    const auto node = lookup(p, path);
    if (!node || !node->directory) return {};
    std::vector<std::string> names;
    for (const auto& [name, _] : directory_children(p, path)) names.push_back(name);
    return names;
}

bool KernelFiles::set_system_file_mode(const std::string& path, uint32_t mode, uint32_t owner, uint32_t group) {
    std::lock_guard lock(mutex_);
    const auto it = nodes_.find(path);
    if (it == nodes_.end() || it->second->directory || it->second->symlink ||
        it->second->from_system_image || mode > 07777) return false;
    auto& node = *it->second;
    node.from_system_image = true;
    node.mode = mode;
    node.uid = owner;
    node.gid = group;
    return true;
}

std::optional<std::vector<uint8_t>> KernelFiles::read_system_executable(Process& p, const std::string& path,
                                                                       std::string& resolved) {
    std::lock_guard lock(mutex_);
    int error = 0;
    auto name = resolve(p,path,true,false,error);
    if (!name) return {};
    auto node = lookup(p,*name);
    // XNU kern_exec.c::exec_check_permissions checks a regular executable
    // vnode. Use the same namei path as open/stat, including mount symlinks.
    if (!node || (!node->from_root && !node->from_system_image) || node->directory || node->symlink ||
        !node->size() || node->mode & 06000) return {};
    const auto permission = node->uid == p.audit_token[1] ? 0100 : node->gid == p.audit_token[2] ? 0010 : 0001;
    if (!(node->mode & permission)) return {};
    resolved = *name;
    return std::vector<uint8_t>(node->data(),node->data() + node->size());
}

int KernelFiles::canonical_extension_path(Cpu& c, const std::string& path, bool nofollow, ExtensionFile& file) {
    // 21D61 Sandbox 0xfffffff02a15410c uses vnode_lookup followed by
    // vn_getpath. ENOENT retries the parent vnode and appends the leaf.
    if (path.empty()) return 2;
    std::lock_guard lock(mutex_);
    const auto& cwd = c.thread.directory.empty() ? directory_ : c.thread.directory;
    const auto absolute = path.front() == '/' ? path : cwd + "/" + path;
    int error = 0;
    auto full = resolve(c.proc,absolute,!nofollow,false,error);
    if (!full) return error;
    if (auto node = lookup(c.proc,normalize(*full))) {
        if (path.back() == '/' && !node->directory) return 20; // ENOTDIR
        file = {node->path, node->device, node->inode, true};
        return 0;
    }
    const auto slash = absolute.rfind('/');
    const auto parent = absolute.substr(0,std::max<size_t>(1,slash));
    auto resolved = resolve(c.proc,parent,true,false,error);
    if (!resolved) return error;
    auto directory = lookup(c.proc,normalize(*resolved));
    if (!directory) return 2;
    if (!directory->directory) return 20;
    file = {directory->path, directory->device, directory->inode, false};
    if (file.path != "/") file.path += '/';
    file.path += absolute.substr(slash + 1);
    return 0;
}

void KernelFiles::record_system_signature(const std::string& resolved, const VerifiedCode& signature, uint64_t slice_offset) {
    std::lock_guard lock(mutex_);
    nodes_.at(resolved)->signatures.insert_or_assign(slice_offset, signature);
}

std::shared_ptr<KernelFiles::Node> KernelFiles::lookup(Process& p, const std::string& path) {
    if (path.starts_with(IPA_SCOPE_PREFIX)) {
        // getattrlistbulk also calls lookup directly.
        if (walk_picked(p, path)) return {};
        const auto found = nodes_.find(path);
        return found == nodes_.end() ? nullptr : found->second;
    }
    if (p.opts.network && (path == "/etc/resolv.conf" || path == "/private/etc/resolv.conf")) {
        // Runtime system configuration is not part of the captured sealed
        // volume. Refresh on lookup; existing open files keep their snapshot.
        auto config = network_resolver_config();
        add_node(path, std::vector<uint8_t>(config.begin(), config.end()));
        auto node = nodes_.at(path);
        node->uid = node->gid = 0; node->mode = 0444;
        return node;
    }
    if (auto it = nodes_.find(path); it != nodes_.end()) return it->second;
    // xnu-10002.81.5 vfs_cache.c cache_lookup: a negative hit answers
    // only the name lookup. Creation still checks the parent and add_node
    // drops the entry. The current vnode table always takes precedence.
    if (resolved_parent_.task == p.unique_id && resolved_parent_.missing == path && !path.empty()) return {};
    if (path == "/dev/random" || path == "/dev/urandom") {
        // xnu-10002.81.5 bsd/dev/random/randomdev.c random_init: two
        // character devices, same CSPRNG, root:wheel 0666. No stored bytes.
        add_node(path, {});
        auto node = nodes_.at(path);
        node->char_device = path == "/dev/random" ? 1 : 2;
        node->uid = node->gid = 0; node->mode = 0666;
        return node;
    }
    if (path == "/dev/null" || path == "/dev/zero") {
        // bsd/dev/mem.c mmrw, minors 2 and 3 of the memory device; devfs makes both
        // root:wheel 0666.
        add_node(path, {});
        auto node = nodes_.at(path);
        node->char_device = path == "/dev/null" ? 3 : 4;
        node->uid = node->gid = 0; node->mode = 0666;
        return node;
    }
    // Mount roots take precedence over inferred directory ancestors of the IPA.
    if (p.rootfs) for (const auto& d : kDataVolume) {
        if (path != d.path) continue;
        add_node(path, {});
        auto node = nodes_[path];
        node->directory = node->data_volume = true;
        node->device = data_device;
        node->mode = d.mode;
        node->uid = node->gid = d.uid;
        return node;
    }
    if (p.cache && path.starts_with(cache_directory)) for (const auto& file : p.cache->files()) {
        if (path != cache_path(file)) continue;
        add_node(path, {});
        auto node = nodes_[path];
        node->mapped_bytes = file.data;
        node->mapped_size = file.size;
        node->device = uint32_t(file.fs_id);
        node->inode = file.file_id;
        inode_numbers_.erase(path); // the backing volume supplies this identity
        return node;
    }
    // The bundle container is the file system's, not the caller's: a daemon
    // on the App's file system sees the members the App never opened.
    if (bundle_ && below_path(path, mounted_root_)) {
        const auto rel = path.substr(mounted_root_.size() + 1);
        if (bundle_->exists(rel)) {
            if (const auto view = bundle_->view(rel); view && !view->empty()) {
                add_node(path, {});
                auto node = nodes_[path];
                node->mapped_bytes = view->data();
                node->mapped_size = view->size();
                return node;
            }
            auto bytes = bundle_->read(rel);
            if (!bytes) return {};
            add_node(path, std::move(*bytes));
            return nodes_[path];
        }
    }
    // Directories exist when they contain a vnode or a bundle member.
    const std::string prefix = path == "/" ? "/" : path + "/";
    bool directory = !mounted_root_.empty() && (mounted_root_ == path || mounted_root_.rfind(prefix, 0) == 0);
    auto first = nodes_.lower_bound(prefix);
    directory |= first != nodes_.end() && first->first.starts_with(prefix);
    if (!directory && bundle_ && below_path(path, mounted_root_)) {
        directory = bundle_->has_directory(path.substr(mounted_root_.size() + 1));
    }
    if (p.cache && !p.cache->files().empty() && cache_directory.starts_with(prefix)) directory = true;
    // Device system volume (rootfs.tar): regular files map the archive bytes
    // directly; modes, owners and times come from the archive.
    if (!directory && p.rootfs) {
        if (const auto e = p.rootfs->find(path)) {
            add_node(path, {});
            auto node = nodes_[path];
            node->from_root = true;
            namespace_paths_.erase(path);
            node->mode = e->mode;
            node->uid = e->uid;
            node->gid = e->gid;
            node->mtime = e->mtime;
            node->inode = e->inode;
            inode_numbers_.erase(path);
            if (e->type == RootVolume::Type::Directory) {
                node->directory = true;
            } else if (e->type == RootVolume::Type::Symlink) {
                node->symlink = true;
                node->link = e->link;
            } else {
                node->mapped_bytes = p.rootfs->data(*e);
                node->mapped_size = e->size;
            }
            return node;
        }
    }
    if (!directory) {
        // Diagnostics: which system files the guest expects on the root volume.
        if (p.opts.trace_kernel) std::fprintf(stderr, "[vfs] missing %s\n", path.c_str());
        // Only after mount. Never cache misses in a host directory bundle.
        else if (resolved_parent_.task == p.unique_id && volume_ && p.rootfs && p.cache && bundle_ &&
                 !below_path(path, mounted_root_))
            resolved_parent_.missing = path;
        return {};
    }
    add_node(path, {});
    nodes_[path]->directory = true;
    return nodes_[path];
}

// Paths served by the per-process namespace (app bundle, dyld cache files,
// supplemental vnodes) shadow the root volume, so a root-volume symlink is
// never followed at or above them.
bool KernelFiles::virtual_owns(Process& p, const std::string& path) {
    if (!mounted_root_.empty() && (path == "/" || mounted_root_ == path || below_path(mounted_root_, path) ||
                                   below_path(path, mounted_root_)))
        return true;
    if (p.cache && !p.cache->files().empty()) {
        if (path == "/" || below_path(cache_directory, path)) return true;
        if (path.starts_with(cache_directory))
            for (const auto& file : p.cache->files())
                if (cache_path(file) == path) return true;
    }
    if (namespace_paths_.contains(path)) return true;
    const std::string prefix = path == "/" ? "/" : path + "/";
    const auto below = namespace_paths_.lower_bound(prefix);
    return below != namespace_paths_.end() && below->starts_with(prefix);
}

// xnu-10002.81.5 bsd/vfs/vfs_lookup.c namei/lookup_handle_symlink: every
// intermediate symlink is followed; the last one only when FOLLOW is set;
// MAXSYMLINKS (sys/param.h) = 32 traversals, then ELOOP. Relative targets
// resolve against the link's directory. NOFOLLOW_ANY rejects any symlink that
// would be followed: a last one without FOLLOW is the file itself.
std::optional<std::string> KernelFiles::resolve(Process& p, const std::string& path, bool follow_last, bool deny_links,
                                                int& error) {
    auto resolved = follow_links(p, path, follow_last, deny_links, error);
    if (resolved && resolved->starts_with(IPA_SCOPE_PREFIX)) {
        error = walk_picked(p, *resolved);
        if (error) return {};
    }
    // The sandbox of an App. The files of the photo library reach it by extensions that assetsd issues for an App that the
    // user allows (21D61 container profile); here the answer of the user stands for all of them.
    constexpr std::string_view media = "/private/var/mobile/Media";
    if (p.photos_guarded && resolved && resolved->starts_with(media) && (resolved->size() == media.size() || (*resolved)[media.size()] == '/')) {
        const auto& photos = p.kernel.domain().photos;
        const auto below = std::string_view(*resolved).substr(media.size());
        if (!photos || photos->access(false) != PhotoLibrary::State::Allowed || below == "/PhotoFolder" || below.starts_with("/PhotoFolder/")) {
            error = 1; // EPERM
            return std::nullopt;
        }
    }
    return resolved;
}

std::optional<std::string> KernelFiles::follow_links(Process& p, const std::string& path, bool follow_last, bool deny_links,
                                                     int& error) {
    if (!p.rootfs && !has_system_symlinks_) return path;
    // Only symlink expansion needs a stack. Link targets live in the mapped
    // root volume or in nodes protected by the caller's namespace lock.
    std::string_view pending = path;
    std::vector<std::string_view> suffixes;
    std::string cur = "/";
    cur.reserve(path.size());
    int links = 0;
    // Games ask for thousands of names in the same few directories.
    const size_t slash = path.rfind('/');
    const std::string_view parent = slash == path.npos || !slash ? std::string_view{} : std::string_view(path).substr(0, slash);
    // Search authorization belongs to this task's credentials (vfs_cache.c
    // cache_lookup_path). Daemons share the namespace, not the credentials.
    const bool cached = !parent.empty() && resolved_parent_.task == p.unique_id && parent == resolved_parent_.path;
    if (cached && !(deny_links && resolved_parent_.links)) {
        cur = resolved_parent_.target;
        links = resolved_parent_.links;
        pending.remove_prefix(slash + 1);
    }
    while (!pending.empty() || !suffixes.empty()) {
        if (pending.empty()) {
            pending = suffixes.back();
            suffixes.pop_back();
        }
        // Only the last component is left: the directory is known.
        if (!cached && suffixes.empty() && !parent.empty() && pending.data() == path.data() + slash + 1)
            resolved_parent_ = {std::string(parent), cur, links, p.unique_id};
        const auto comp = next_component(pending);
        if (comp.empty()) continue;
        if (comp == ".") continue;
        if (comp == "..") {
            if (cur != "/") cur.resize(std::max<size_t>(1, cur.rfind('/')));
            continue;
        }
        const size_t parent_size = cur.size();
        if (cur.size() > 1) cur.push_back('/');
        cur.append(comp);
        const bool last = pending.empty() && suffixes.empty();
        // vfs_lookup.c: access to a child requires search on its directory.
        auto it = nodes_.find(cur);
        if (it != nodes_.end() && !storage_access(p, *it->second)) { error = 1; return {}; }
        if (last && !follow_last) break; // namei: leave the leaf for lookup
        if (!last) {
            if (it != nodes_.end() && it->second->data_volume && !it->second->symlink) {
                const auto& dir = *it->second;
                if (!dir.directory) { error = 20; return {}; }
                if (!(access_bits(p, dir) & 1)) { error = 13; return {}; }
            }
        }
        // A non-root node or the mounted bundle already shadows the archive.
        // For a miss, check the overlay only if the archive could supply
        // a symlink or an intermediate non-directory.
        const auto e = p.rootfs && (it == nodes_.end() || it->second->from_root) &&
                       (mounted_root_.empty() || !below_path(cur, mounted_root_))
            ? p.rootfs->find(cur) : std::nullopt;
        std::string_view link;
        if (it != nodes_.end() && it->second->symlink) link = it->second->link;
        else if (e && e->type == RootVolume::Type::Symlink && !virtual_owns(p, cur)) link = e->link;
        if (!link.empty()) {
            if (deny_links || ++links > 32) {
                error = 62;  // ELOOP
                return std::nullopt;
            }
            if (!pending.empty()) suffixes.push_back(pending);
            pending = link;
            cur.resize(link.front() == '/' ? 1 : parent_size);
            continue;
        }
        if (e && e->type == RootVolume::Type::File && !last && !virtual_owns(p, cur)) {
            error = 20;  // ENOTDIR
            return std::nullopt;
        }
    }
    return cur;
}

int KernelFiles::next_fd(int minimum) const {
    // xnu-10002.81.5 kern_descrip.c::fdalloc, lowest free descriptor.
    int fd = minimum;
    for (auto it = descriptors_.lower_bound(minimum); it != descriptors_.end() && it->first == fd; ++it) ++fd;
    return uint64_t(fd) < std::min<uint64_t>(max_files_per_process, nofile_limits_[0]) ? fd : -1;
}

void KernelFiles::prepare_descriptor(Descriptor& descriptor) {
    if (descriptor.file->necp)
        descriptor.read_source = std::make_shared<NecpReadSource>(NecpReadSource{descriptor.file->necp});
    if (descriptor.file->pipe) {
        descriptor.pipe_token = std::make_shared<uint8_t>(0);
        if (!descriptor.file->pipe->fifo) {
            descriptor.pipe_fds = descriptor.file->pipe_fds.lock();
            if (!descriptor.pipe_fds) descriptor.file->pipe_fds = descriptor.pipe_fds = std::make_shared<uint8_t>(0);
        }
    }
    if (descriptor.file->socket && (descriptor.file->socket->host || descriptor.file->socket->mp || descriptor.file->socket->local || descriptor.file->socket->domain == 32 ||
                                    descriptor.file->socket->domain == 17))
        descriptor.socket_token = std::make_shared<uint8_t>(0);
}

int KernelFiles::allocate_fd(Descriptor descriptor, int minimum) {
    const int fd = next_fd(minimum);
    if (fd < 0) return -1;
    const int limit = int(std::min<uint64_t>(max_files_per_process, nofile_limits_[0]));
    // kern_descrip.c fdalloc: grow to NDEXTENT, then double up to RLIMIT_NOFILE.
    // Closing a descriptor frees a slot without shrinking the allocated table.
    while (fd >= descriptor_capacity_)
        descriptor_capacity_ = std::min(limit, std::max(50, 2 * descriptor_capacity_.load()));
    prepare_descriptor(descriptor);
    descriptors_.emplace(fd, std::move(descriptor));
    return fd;
}

int KernelFiles::descriptor_limit() {
    std::lock_guard lock(mutex_);
    return int(std::min<uint64_t>(nofile_limits_[0], max_files_per_process));
}

// proc_info.c proc_fdlist_internal: fdt_foreach under proc_fdlock, in fd
// order. file_internal.h DTYPE_* / proc_info.h PROX_FDTYPE_*.
bool KernelFiles::descriptor_list(size_t limit, std::vector<FdInfo>& result) {
    std::lock_guard lock(mutex_);
    result.reserve(std::min(limit, descriptors_.size()));
    for (const auto& [fd, descriptor] : descriptors_) {
        if (result.size() == limit) break;
        const auto& f = *descriptor.file;
        const uint32_t type = f.node ? 1 : f.socket ? 2 : f.shm ? 3 : f.semaphore ? 4 :
                              f.queue ? 5 : f.pipe ? 6 : f.necp ? 9 : 0;
        if (!type) return false;
        result.push_back({fd, type});
    }
    return true;
}

int KernelFiles::proc_fd_socketinfo_snapshot(int32_t fd, ProcFdSocketInfoSnapshot& snapshot) {
    // xnu-10002.81.5 bsd/kern/proc_info.c proc_pidfdinfo: fp_get_ftype
    // checks just this fileproc. Hold the fd lock across the snapshot to
    // exclude both close/reuse and option changes on a dup alias.
    std::lock_guard lock(mutex_);
    const auto it = descriptors_.find(fd);
    if (it == descriptors_.end()) return 9; // EBADF
    const auto& descriptor = it->second;
    const auto& file = *descriptor.file;
    if (!file.socket) return 38; // ENOTSOCK

    // proc_info.c fill_fileinfo, sys/proc_info.h PROC_FP_* and
    // sys/fcntl.h FFLAGS: all socket fileglobs start with O_RDWR here.
    // Only include descriptor-local status bits. PROC_FP_SHARED requires
    // fg_count, which temporary OpenFile shared_ptr owners don't represent.
    snapshot.open_flags = file.flags + 1;
    snapshot.status = (descriptor.fd_flags & 1 ? 2u : 0u) |
                      (descriptor.fd_flags & 2 ? 8u : 0u) |
                      (descriptor.guard_flags ? 4u : 0u);
    snapshot.guard_flags = descriptor.guard_flags & 15u;
    const auto& socket = *file.socket;
    snapshot.domain = socket.domain;
    snapshot.type = socket.type;
    snapshot.protocol = socket.protocol;
    if (socket.host) snapshot.transport = socket.host->observed_state();
    snapshot.bound = socket.bound;
    snapshot.host = bool(socket.host);
    // bsd/kern/socket_info.c fill_sockbuf_info and kern_clock.c hz/tick.
    // Narrow before the one-tick adjustment, even on a 16-bit wrap.
    for (size_t i = 0; i < snapshot.timeout_ticks.size(); ++i) {
        const auto [seconds, micros] = socket.timeouts[i];
        const auto ticks = int16_t(uint64_t(seconds) * 100 + uint64_t(micros) / 10000);
        snapshot.timeout_ticks[i] = !ticks && micros ? 1 : ticks;
    }
    if (socket.control) fill_control_info(descriptor, snapshot);
    else if ((socket.protocol == 6 || socket.protocol == 17) && socket.pcb_object && !socket.mp &&
             (socket.host || !socket.bound))
        fill_internet_info(descriptor, snapshot);
    else if (socket.domain == 1 && socket.pcb_object) fill_local_info(descriptor, snapshot);
    return 0;
}

int KernelFiles::descriptor_capacity() {
    return descriptor_capacity_.load();
}

int KernelFiles::open_shm(const std::shared_ptr<PosixShm>& object, uint32_t access) {
    std::lock_guard lock(mutex_);
    auto file = std::make_shared<OpenFile>();
    file->shm = object;
    file->flags = access;
    return allocate_fd({std::move(file), 1}); // posix_shm.c shm_open: FP_CLOEXEC
}

int KernelFiles::open_semaphore(const std::shared_ptr<Port>& port, uint32_t access) {
    std::lock_guard lock(mutex_);
    auto file = std::make_shared<OpenFile>();
    file->semaphore = port;
    file->flags = access;
    return allocate_fd({std::move(file), 0});
}

std::shared_ptr<Port> KernelFiles::semaphore_fd(int fd, bool close) {
    std::lock_guard lock(mutex_);
    auto it = descriptors_.find(fd);
    if (it == descriptors_.end() || !it->second.file->semaphore) return {};
    auto port = it->second.file->semaphore;
    if (close) descriptors_.erase(it);
    return port;
}

std::shared_ptr<Kqueue> KernelFiles::get_kqueue(int fd) {
    std::lock_guard lock(mutex_);
    auto it = descriptors_.find(fd);
    return it == descriptors_.end() ? nullptr : it->second.file->queue;
}

int KernelFiles::get_necp_read_source(uint64_t fd, std::shared_ptr<NecpReadSource>& source) {
    std::lock_guard lock(mutex_);
    if (fd >= max_files_per_process) return 9;
    auto it = descriptors_.find(int(fd));
    if (it == descriptors_.end()) return 9;
    source = it->second.read_source;
    return source ? 0 : -1; // a different file type requires its own filterops
}

void KernelFiles::Pipe::publish() {
    // File lock -> readiness lock. Scans take only the latter. Publish
    // the whole count/EOF/sequence tuple before notifying any waiter.
    if (!readiness) return;
    std::lock_guard guard(readiness->mutex);
    readiness->capacity = int64_t(bytes.size());
    readiness->used = int64_t(used);
    readiness->fifo = fifo;
    readiness->eof = !fifo && (!reader_open || !writer_open);
    readiness->sequence = sequence;
}

void KernelFiles::Pipe::close_end(uint32_t flags) {
    if (!fifo) (flags & 3 ? writer_open : reader_open) = false;
    else {
        if ((flags & 3) != 1 && !--readers) reader_open = false;
        if ((flags & 3) && !--writers) writer_open = false;
    }
    ++sequence;
    publish();
    changed.notify_all();
}

// xnu-10002.81.5 miscfs/fifofs/fifo_vnops.c fifo_open. An end waits for the
// first open of the other one, not for the other one to be there still.
bool KernelFiles::interrupted(const Cpu& c) {
    return c.thread.safe_abort_pending() || (c.thread.cancel_point && c.thread.cancellation_requested());
}

void KernelFiles::interrupt_waits() {
    std::lock_guard lock(mutex_);
    for (auto* changed : sleeping_) changed->notify_all();
}

int KernelFiles::open_fifo(Cpu& c, OpenFile& file, std::unique_lock<std::mutex>& lock) {
    auto pipe = file.node->pipe.lock();
    if (!pipe || (!pipe->readers && !pipe->writers)) { // FIFO_CREATED goes with the last close
        pipe = std::make_shared<Pipe>();
        pipe->bytes.resize(Pipe::fifo_capacity);
        pipe->fifo = true;
        file.node->pipe = pipe;
    }
    const bool reads = (file.flags & 3) != 1, writes = file.flags & 3;
    if (reads && ++pipe->readers == 1) {
        pipe->reader_open = true;
        ++pipe->first_readers;
    }
    if (writes && ++pipe->writers == 1) {
        pipe->writer_open = true;
        ++pipe->first_writers;
    }
    pipe->publish();
    pipe->changed.notify_all();
    file.pipe = pipe;
    constexpr auto forever = std::chrono::steady_clock::time_point::max();
    int error = 0;
    if (reads && !(file.flags & 4) && !pipe->writers)
        error = sleep(c, pipe->changed, lock, forever, [&, seen = pipe->first_writers] { return pipe->first_writers != seen; });
    if (!error && writes && !pipe->readers) {
        if (file.flags & 4) error = 6; // ENXIO
        else error = sleep(c, pipe->changed, lock, forever, [&, seen = pipe->first_readers] { return pipe->first_readers != seen; });
    }
    if (error == wait_aborted) error = 4; // open1 never restarts
    if (error) pipe->close_end(file.flags);
    return error;
}

int KernelFiles::watch_pipe(uint64_t fd, PipeWatch& watch) {
    std::lock_guard lock(mutex_);
    if (fd >= max_files_per_process) return 9;
    auto it = descriptors_.find(int(fd));
    if (it == descriptors_.end()) return 9;
    if (!it->second.pipe_token) return -1;
    auto& file = *it->second.file;
    auto& pipe = *file.pipe;
    if (!pipe.readiness) {
        pipe.readiness = std::make_shared<PipeReadiness>();
        pipe.publish();
    }
    watch = {it->second.pipe_token, pipe.readiness, bool(file.flags & 3)};
    return 0;
}

std::optional<KernelFiles::PipeEvent> KernelFiles::pipe_event(const PipeWatch& watch, bool writing, int64_t watermark) {
    // xnu-10002.81.5 sys_pipe.c pipe_kqfilter, filt_pipelowwat,
    // filt_piperead_common, filt_pipewrite_common, kern_event.c knote_fdclose.
    // Never pin the fd token here. A dup keeps the ring, not this registration.
    auto& pipe = *watch.state;
    std::lock_guard guard(pipe.mutex);
    if (watch.descriptor.expired()) return {};
    const bool eof = pipe.eof;
    // vfs_vnops.c filt_vnode_common: a named pipe has the count of both sides on
    // any descriptor, no low-water mark and no EV_EOF.
    const bool matches = pipe.fifo || writing == watch.writer;
    const int64_t capacity = pipe.capacity;
    const int64_t minimum = writing && !pipe.fifo ? Pipe::atomic_write : 1;
    const int64_t threshold = pipe.fifo ? 1 : std::clamp(watermark, minimum, capacity);
    const int64_t bytes = !matches ? 0 : writing ? (eof ? 0 : capacity - pipe.used) : pipe.used;
    return PipeEvent{bytes, eof, eof || bytes >= threshold, pipe.sequence};
}

std::function<bool(uint64_t, std::span<uint8_t>)> KernelFiles::file_reader(int fd, uint64_t& size) {
    std::lock_guard lock(mutex_);
    auto entry = descriptors_.find(fd);
    if (entry == descriptors_.end()) return {};
    const auto& file = *entry->second.file;
    auto node = file.node;
    if (!node || node->directory || node->symlink || node->char_device ||
        (file.flags & 3) == 1 || (file.flags & 0x40008000u)) return {};
    if (std::getenv("IPA_TRACE_AIR")) std::fprintf(stderr, "[metal-file] fd=%d path=%s\n", fd, node->path.c_str());
    size = node->size();
    return [this, node](uint64_t offset, std::span<uint8_t> out) {
        std::lock_guard guard(mutex_);
        if (offset > node->size() || out.size() > node->size() - offset) return false;
        if (!out.empty()) node->read_bytes(offset, out.data(), out.size());
        return true;
    };
}

void KernelFiles::Node::read_bytes(uint64_t offset, uint8_t* out, uint64_t length) const {
    if (shared_pages.empty()) {
        if (storage) storage->read(offset, out, length);
        else std::memmove(out, data() + offset, length);
        return;
    }
    while (length) {
        auto page = GuestMemory::page_floor(offset);
        auto part = std::min(length, page + GuestMemory::kPage - offset);
        auto it = shared_pages.find(page);
        if (it != shared_pages.end()) std::memmove(out, it->second->data() + (offset - page), part);
        else if (storage) storage->read(offset, out, part);
        else std::memmove(out, data() + offset, part);
        out += part;
        offset += part;
        length -= part;
    }
}

void KernelFiles::Node::write_bytes(uint64_t offset, const uint8_t* in, uint64_t length) {
    if (offset > size() || (!storage && offset + length > size())) resize_bytes(storage ? offset : offset + length);
    if (offset + length > size()) clear_tail(size());
    if (storage) storage->write(offset, in, length);
    else std::memcpy(bytes.data() + offset, in, length);
    auto end = offset + length;
    for (auto it = shared_pages.lower_bound(GuestMemory::page_floor(offset)); it != shared_pages.end() && it->first < end; ++it) {
        auto lo = std::max(offset, it->first), hi = std::min(end, it->first + GuestMemory::kPage);
        std::memcpy(it->second->data() + (lo - it->first), in + (lo - offset), hi - lo);
    }
    if (eof) eof->store(size(), std::memory_order_release);
}

// What a program wrote past the end of the file, in the last page that it maps, never becomes part of the file.
void KernelFiles::Node::clear_tail(uint64_t end) {
    const auto start = GuestMemory::page_floor(end);
    if (const auto it = shared_pages.find(start); it != shared_pages.end())
        std::memset(it->second->data() + (end - start), 0, start + GuestMemory::kPage - end);
}

bool KernelFiles::Node::resize_bytes(uint64_t length) {
    if (length < size()) {
        // xnu-10002.81.5 ubc_setsize_ex: publish the new size, then take the
        // pages wholly past it out of every view; their next access faults
        // with SIGBUS. A page still mapped keeps its identity, zeroed, so a
        // later extension shows zeros through the same aliases.
        if (eof) eof->store(length, std::memory_order_release);
        auto first = shared_pages.lower_bound(GuestMemory::page_ceil(length));
        for (auto it = first; it != shared_pages.end(); ++it)
            for (const auto& [memory, address] : it->second->views())
                if (!GuestMemory::revoke_file_page(memory, address, it->second.get())) {
                    if (eof) eof->store(size(), std::memory_order_release);
                    return false;
                }
        for (auto it = first; it != shared_pages.end();) {
            if (it->second.use_count() == 1) { it = shared_pages.erase(it); continue; }
            std::memset(it->second->data(), 0, GuestMemory::kPage);
            ++it;
        }
    }
    if (length != size()) clear_tail(std::min<uint64_t>(length, size()));
    if (storage) storage->resize(length);
    else bytes.resize(length);
    if (eof) eof->store(size(), std::memory_order_release);
    return true;
}

int KernelFiles::watch_vnode(uint64_t fd, uint32_t mask, std::shared_ptr<VnodeWatch>& watch) {
    std::lock_guard lock(mutex_);
    if (fd >= max_files_per_process) return 9;
    auto it = descriptors_.find(int(fd));
    if (it == descriptors_.end()) return 9;
    auto& descriptor = it->second;
    if (!descriptor.file->node) return -1; // other descriptor types have different filterops
    if (!watch) {
        auto watched = descriptor.file->node;
        if (watched->picked && !watched->picked_handle) {
            // The platform service has only an O_EVTONLY metadata view.
            // Subscribe to the original vnode, never a replacement at its path.
            auto found = nodes_.find(watched->path);
            if (found == nodes_.end() || found->second->picked != watched->picked ||
                found->second->inode != watched->inode) return 2;
            watched = found->second;
        }
        if (!descriptor.vnode_token) descriptor.vnode_token = std::make_shared<uint8_t>(0);
        watch = std::make_shared<VnodeWatch>();
        watch->descriptor = descriptor.vnode_token;
        auto& watchers = watched->watchers;
        std::erase_if(watchers, [](auto& weak) { return weak.expired(); });
        watchers.push_back(watch);
    }
    watch->mask = mask;
    return 0;
}

int KernelFiles::watch_file(uint64_t fd, std::shared_ptr<VnodeWatch>& watch) {
    {
        std::lock_guard lock(mutex_);
        const auto it = fd < max_files_per_process ? descriptors_.find(int(fd)) : descriptors_.end();
        if (it == descriptors_.end()) return 9;
        const auto& node = it->second.file->node;
        if (!node) return -1;
        // vn_kqfilter: no directory, and no character device of these has a filter.
        if (node->directory || node->symlink || node->char_device) return 22;
    }
    if (watch) return 0;
    // Every event of the vnode makes filt_vnode_common look at the data again.
    if (const int error = watch_vnode(fd, UINT32_MAX, watch)) return error;
    std::lock_guard lock(mutex_);
    if (const auto it = descriptors_.find(int(fd)); it != descriptors_.end()) watch->file = it->second.file;
    watch->pending = 1; // the first look, on attach
    return 0;
}

int64_t KernelFiles::file_data(const VnodeWatch& watch, bool writing) {
    std::lock_guard lock(mutex_);
    const auto file = std::static_pointer_cast<OpenFile>(watch.file.lock());
    if (!file || !file->node) return 0;
    // vfs_vnops.c vnode_writable_space_count, vnode_readable_data_count.
    return writing ? 1 : int64_t(file->node->size()) - int64_t(file->offset);
}

std::map<std::string, KernelFiles::DirectoryEntry> KernelFiles::directory_children(const Process& p, const std::string& path) {
    if (path.starts_with(IPA_SCOPE_PREFIX) && path.find('/', sizeof(IPA_SCOPE_PREFIX) - 1) != path.npos) {
        const auto found = nodes_.find(path);
        if (found != nodes_.end() && found->second->picked &&
            std::any_of(folders_.begin(), folders_.end(), [&](const auto& item) { return item.second == found->second->picked; }))
            return picked_children(*found->second);
        return {};
    }
    const auto prefix = path == "/" ? path : path + "/";
    std::map<std::string, DirectoryEntry> children;
    auto consider = [&](const std::string& full, bool directory, uint64_t inode = 0, bool symlink = false, bool socket = false,
                        bool fifo = false) {
        if (!full.starts_with(prefix) || full.size() == prefix.size()) return;
        const auto slash = full.find('/', prefix.size());
        const auto name = full.substr(prefix.size(), slash - prefix.size());
        if (name.empty() || name == "." || name == "..") return;
        if (slash != std::string::npos || !inode) inode = inode_for(prefix + name);
        children[name] = {name, inode, directory || slash != std::string::npos, symlink && slash == std::string::npos,
                          socket && slash == std::string::npos, fifo && slash == std::string::npos};
    };
    consider(mounted_root_, true);
    if (bundle_ && (path == mounted_root_ || path.starts_with(mounted_root_ + "/")))
        for (const auto& member : bundle_->list(true)) consider(mounted_root_ + "/" + member, false);
    for (auto it = nodes_.lower_bound(prefix); it != nodes_.end() && it->first.starts_with(prefix); ++it) {
        const auto& [name, node] = *it;
        consider(name, node->directory, node->inode, node->symlink, node->socket, node->fifo);
    }
    // cache_path appends a single filename. Only this directory or its
    // ancestors can contain those entries (including inferred directories).
    if (p.cache && cache_directory.starts_with(prefix))
        for (const auto& file : p.cache->files()) consider(cache_path(file), false, file.file_id);
    if (p.rootfs)
        for (const auto view : p.rootfs->children(path)) {
                const std::string name(view);
                if (children.count(name)) continue;  // the per-process namespace shadows the volume
                const auto full = prefix + name;
                if (const auto e = p.rootfs->find(full))
                    children[name] = {name, e->inode, e->type == RootVolume::Type::Directory,
                                      e->type == RootVolume::Type::Symlink};
            }
    return children;
}

void KernelFiles::list_directory(Process& p, OpenFile& descriptor) {
    const auto& path = descriptor.node->path;
    auto children = directory_children(p, path);
    descriptor.entries.push_back({".", descriptor.node->inode, true});
    descriptor.entries.push_back({"..", inode_for(normalize(path + "/..")), true});
    for (auto& [_, entry] : children) descriptor.entries.push_back(std::move(entry));
}

// The write fails with EPIPE, and the caller gets SIGPIPE.
bool KernelFiles::broken_pipe(Cpu& c, std::unique_lock<std::mutex>& lock) {
    const auto file = descriptors_.find(int(c.x(0)));
    const bool quiet = file != descriptors_.end() && file->second.file->no_sigpipe;
    lock.unlock();
    c.set_x(0, 32);
    c.set_pstate(c.pstate() | 1u << 29);
    if (!quiet) c.proc.kernel.raise_signal(c, 13);
    return true;
}

std::array<int64_t, 2> KernelFiles::Pipe::now() {
    const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return {ns / 1000000000, ns % 1000000000};
}

int KernelFiles::pipe_io(Cpu& c, OpenFile& file, bool writing, uint64_t address, size_t length,
                         size_t& transferred, std::unique_lock<std::mutex>& lock, std::span<const GuestIoVec> vectors) {
    // xnu-10002.81.5 sys_pipe.c::pipe_read, pipe_write. Reads return once
    // available data is drained. Small writes wait for room for the whole write.
    auto& pipe = *file.pipe;
    if (writing && file.output_stream) {
        const std::array single{GuestIoVec{address, length}};
        const auto output = vectors.empty() ? std::span<const GuestIoVec>(single) : vectors;
        if (vectors.empty() && length && !c.proc.mem.check(address, length, kProtRead)) return 14;
        lock.unlock(); // the caller retains the OpenFile while the host log drains
        const bool written = c.proc.guest_write_vectors(file.output_stream, output);
        lock.lock();
        if (!written) return 14;
        pipe.write_time = Pipe::now();
        transferred = length;
        return 0;
    }
    // sosend on the socket of a named pipe: so_snd.sb_lowat is PIPE_BUF.
    size_t min_space = pipe.fifo ? std::min(length, size_t(Pipe::atomic_write)) : length <= Pipe::atomic_write ? length : 1;
    if (writing && !pipe.reader_open) return 32; // EPIPE
    // fifo_read: the end of the file ends with the read that reports it, and
    // without a writer an empty pipe is at its end.
    const auto end_of_fifo = [&] {
        if (pipe.fifo) pipe.writer_open = true;
        return 0;
    };
    if (!writing && length && pipe.fifo && !pipe.writers && !pipe.used) return end_of_fifo();
    if (writing && !pipe.fifo && length > pipe.bytes.size() - pipe.used && pipe.bytes.size() < Pipe::max_capacity) {
        // choose_pipespace rounds any request above the normal size up to
        // BIG_PIPE_SIZE. Preserve unread bytes when the buffer wraps.
        const auto first = std::min(pipe.used, pipe.bytes.size() - pipe.head);
        std::vector<uint8_t> larger(Pipe::max_capacity);
        std::copy_n(pipe.bytes.begin() + pipe.head, first, larger.begin());
        std::copy_n(pipe.bytes.begin(), pipe.used - first, larger.begin() + first);
        pipe.bytes.swap(larger);
        pipe.head = 0;
        pipe.publish(); // even if the subsequent copy returns EFAULT
    }
    size_t index = 0, within = 0;
    while (transferred < length) {
        if (pipe.fifo) min_space = std::min(length - transferred, size_t(Pipe::atomic_write));
        const auto ready = [&] {
            if (writing) return !pipe.writer_open || !pipe.reader_open ||
                                pipe.bytes.size() - pipe.used >= min_space || (file.flags & 4);
            return !pipe.reader_open || !pipe.writer_open || pipe.used != 0 || (file.flags & 4);
        };
        if (const int error = sleep(c, pipe.changed, lock, std::chrono::steady_clock::time_point::max(), ready))
            return transferred ? 0 : error;
        size_t available = writing ? pipe.bytes.size() - pipe.used : pipe.used;
        if (writing && (!pipe.writer_open || !pipe.reader_open)) return transferred ? 0 : 32;
        if (!writing && (!pipe.reader_open || (!pipe.writer_open && !available))) return end_of_fifo();
        if (available < (writing ? min_space : 1)) return transferred ? 0 : 35; // EAGAIN
        const size_t count = std::min(available, length - transferred);
        const uint64_t guest = address + transferred;
        if (vectors.empty() && (guest < address || !c.proc.mem.check(guest, count, writing ? kProtRead : kProtWrite)))
            return transferred ? 0 : 14;
        const size_t start = writing ? (pipe.head + pipe.used) % pipe.bytes.size() : pipe.head;
        const size_t first = std::min(count, pipe.bytes.size() - start);
        if (!vectors.empty()) {
            // pipe_write bases PIPE_BUF atomicity on the whole uio, including
            // all iovecs. Publish the ring and wake readers after the copy.
            size_t moved = 0;
            while (moved < count) {
                while (within == vectors[index].size) { ++index; within = 0; }
                const auto& v = vectors[index];
                const size_t dest = (start + moved) % pipe.bytes.size();
                const size_t part = std::min({size_t(v.size - within), count - moved, pipe.bytes.size() - dest});
                if (v.address > UINT64_MAX - within ||
                    !(writing ? c.proc.mem.read(v.address + within, pipe.bytes.data() + dest, part)
                              : c.proc.mem.write(v.address + within, pipe.bytes.data() + dest, part)))
                    return 14;
                moved += part;
                within += part;
            }
            if (writing) pipe.used += count;
            else {
                pipe.head = (pipe.head + count) % pipe.bytes.size();
                pipe.used -= count;
            }
        } else if (writing) {
            auto* buffer = c.proc.mem.ptr(guest);
            std::memcpy(pipe.bytes.data() + start, buffer, first);
            std::memcpy(pipe.bytes.data(), buffer + first, count - first);
            pipe.used += count;
        } else {
            auto* buffer = c.proc.mem.ptr(guest);
            std::memcpy(buffer, pipe.bytes.data() + start, first);
            std::memcpy(buffer + first, pipe.bytes.data(), count - first);
            pipe.head = (pipe.head + count) % pipe.bytes.size();
            pipe.used -= count;
        }
        (writing ? pipe.write_time : pipe.read_time) = Pipe::now();
        transferred += count;
        ++pipe.sequence;
        pipe.publish();
        pipe.changed.notify_all();
        ++readiness_generation_;
        file_locks_changed_.notify_all();
        const bool exported = pipe.exported;
        lock.unlock(); // kevent registration takes the kernel lock first
        if (exported) c.proc.kernel.peer_files_closed();
        else c.proc.kernel.file_events_changed(c);
        lock.lock();
        if (!writing) break;
    }
    return 0;
}

std::string KernelFiles::working_directory() {
    std::lock_guard lock(mutex_);
    return directory_;
}

// launchd.plist(5) WorkingDirectory, before exec. XNU 10002.81.5
// bsd/vfs/vfs_syscalls.c change_dir: namei, VDIR, KAUTH_VNODE_SEARCH.
int KernelFiles::set_launch_directory(Process& p, const std::string& path) {
    std::lock_guard lock(mutex_);
    int error = 0;
    const auto resolved = resolve(p, normalize(path), true, false, error);
    if (!resolved) return error;
    const auto node = lookup(p, *resolved);
    if (!node) return 2;
    if (!node->directory) return 20;
    if (!(user_access(p, *node) & 1)) return 13;
    directory_ = *resolved;
    return 0;
}

// launchd's job setup: getrlimit, replace the soft and/or hard value, then
// setrlimit as root (no raise check). dosetrlimit refuses soft > hard.
bool KernelFiles::set_launch_nofile_limits(std::optional<uint64_t> soft, std::optional<uint64_t> hard) {
    std::lock_guard lock(mutex_);
    auto limits = nofile_limits_;
    if (soft) limits[0] = *soft;
    if (hard) limits[1] = *hard;
    if (limits[0] > limits[1]) return false;
    nofile_limits_ = limits;
    return true;
}

int KernelFiles::passthrough_access(Process& p, uint64_t fd, uint64_t flags) {
    // 21D61 Sandbox 0xfffffff02a15fa1c, reached through the policy syscall
    // switch (call 12): {fd, flags} is copied in by the caller. A descriptor
    // of 2^31 or more, or a flag outside 0x107, is EINVAL. The descriptor's
    // vnode (vnode_getfromfd, EBADF) or, with 0x100, its parent
    // (vnode_getparent; none is ENOENT) is authorized with
    // KAUTH_VNODE_ACCESS for: 4 read data; 2 write data, or for a directory
    // add file and add subdirectory; 1 execute/search. No right asked is 0.
    // vnode_authorize: the POSIX bits of access_bits, and write rights on a
    // read-only mount are EROFS (vnode_authorize_checkimmutable). The
    // caller has no Seatbelt profile here, so the MAC check adds nothing.
    if ((fd >> 31) || (flags & ~uint64_t(0x107))) return 22;
    std::lock_guard lock(mutex_);
    const auto it = descriptors_.find(int(fd));
    if (it == descriptors_.end()) return 9;
    auto node = it->second.file->node;
    if (!node) return 9; // vnode_getfromfd: not a vnode (file_vnode)
    if (flags & 0x100) {
        if (node->path == "/") return 2;
        const auto slash = node->path.rfind('/');
        node = lookup(p, slash ? node->path.substr(0, slash) : "/");
        if (!node) return 2;
    }
    const uint32_t wanted = (flags & 4 ? 4u : 0u) | (flags & 2 ? 2u : 0u) | (flags & 1 ? 1u : 0u);
    if (!wanted) return 0;
    if ((wanted & 2) && !node->data_volume && !node->char_device) return 30;
    return (wanted & ~access_bits(p, *node)) ? 13 : 0;
}

bool KernelFiles::path_information(Process& p, const std::string& path, uint8_t* out) {
    std::lock_guard lock(mutex_);
    const auto node = lookup(p, path);
    if (!node) return false;
    std::memset(out, 0, kPathInfo);
    const auto put = [&](size_t at, auto value) { std::memcpy(out + at, &value, sizeof value); };
    put(0, node->device);
    put(4, uint16_t(node->posix_mode()));
    put(6, uint16_t(node->directory ? 1 : node->links));
    put(8, node->inode);
    put(16, node->uid);
    put(20, node->gid);
    put(24, node->access_time.value_or(node->stat_time()));
    put(40, node->modification_time.value_or(node->stat_time()));
    put(56, node->stat_time(true));
    put(72, node->birth_time.value_or(node->stat_time()));
    put(88, int64_t(node->data_length()));
    put(96, int64_t((node->data_length() + 511) / 512));
    put(104, int32_t(16384));
    put(108, node->flags);
    put(136, int32_t(node->fifo ? 7 : node->socket ? 6 : node->symlink ? 5 : node->directory ? 2 : 1)); // VFIFO, VSOCK, VLNK, VDIR, VREG
    put(144, node->device);                                          // fsid
    std::memcpy(out + 152, path.data(), std::min<size_t>(path.size(), 1023));
    return true;
}

// The forms with owner and ACL, which libc uses for filesec_t. These volumes
// have no ACLs: vfs_syscalls.c fstatat_internal reports a size of zero.
bool KernelFiles::extended_call(Cpu& c, int64_t syscall) {
    if (syscall >= 341) { // stat64_extended, lstat64_extended, fstat64_extended
        if (!handle(c, syscall == 341 ? 338 : syscall == 342 ? 340 : 339)) return false;
        if (!(c.pstate() >> 29 & 1) && c.x(2) && !c.proc.mem.store<uint64_t>(c.x(3), 0)) result(c, 14, true);
        return true;
    }
    const bool open = syscall == 277;
    const std::array<uint64_t, 6> saved{c.x(0), c.x(1), c.x(2), c.x(3), c.x(4), c.x(5)};
    const auto uid = uint32_t(saved[open ? 2 : 1]), gid = uint32_t(saved[open ? 3 : 2]);
    const uint64_t mode = saved[open ? 4 : 3], security = saved[open ? 5 : 4];
    if (security > 1) {
        const auto magic = c.proc.mem.load<uint32_t>(security), entries = c.proc.mem.load<uint32_t>(security + 36);
        if (!magic || !entries) return result(c, 14, true), true;
        if (*magic != 0x012cc16d) return result(c, 22, true), true;
        if (*entries && *entries != UINT32_MAX) return c.fault("access control lists are not implemented", c.pc() - 4, 0), true;
    }
    constexpr uint32_t none = uint32_t(-101); // KAUTH_UID_NONE
    // Only the superuser may give a file to another owner or group; this
    // call does not apply one, so that request stops instead.
    if ((uid != none && uid != c.proc.euid()) || (gid != none && !c.proc.group_member(gid))) {
        if (c.proc.euid() != 0) return result(c, 1, true), true;
        return c.fault("extended file call with another owner by the superuser is not implemented", c.pc() - 4, 0), true;
    }
    if (open) {
        c.set_x(2, mode);
        return handle(c, 5);
    }
    const bool unchanged = syscall != 291 && syscall != 292 && uint32_t(mode) == UINT32_MAX; // then the file only has to exist
    c.set_x(1, unchanged ? syscall == 283 : mode);
    const bool handled = handle(c, unchanged ? (syscall == 282 ? 33 : 92) : syscall == 282 ? 15 : syscall == 283 ? 124 : syscall == 291 ? 132 : 136);
    if (handled && unchanged && !(c.pstate() >> 29 & 1)) c.set_x(0, 0);
    c.set_x(1, saved[1]);
    return handled;
}

bool KernelFiles::SocketWrite::copy(Cpu& c, uint8_t* out) const {
    for (const auto& v : vectors) {
        if (!v.size) continue;
        if (!c.proc.mem.read(v.address, out, v.size)) return false;
        out += v.size;
    }
    return true;
}

// xnu-10002.81.5 kern_descrip.c fileproc_drain, sys_socket.c soo_drain.
// A closing descriptor sees its own sleepers, even if another alias is
// idle. The registration survives fd reuse without pinning a knote token.
std::shared_ptr<uint8_t> KernelFiles::register_socket_wait(Descriptor& d) {
    auto active = d.socket_waiters.lock();
    if (!active) {
        active = std::make_shared<uint8_t>(0);
        d.socket_waiters = active;
    }
    return active;
}

// xnu-10002.81.5 bsd/sys/guarded.h, kern_guarded.c fp_guard_exception,
// fd_guard_ast and kern/exc_guard.h. Snapshot the actual guard under fdlock.
bool KernelFiles::guard_fault(Cpu& c, FdGuard reason, int fd) {
    const char* label = reason == FdGuard::Close ? "CLOSE" : reason == FdGuard::Dup ? "DUP" :
                        reason == FdGuard::NoCloexec ? "NOCLOEXEC" : reason == FdGuard::SocketIpc ? "SOCKET_IPC" : "WRITE";
    const uint64_t code = (2ull << 61) | (uint64_t(reason) << 32) | uint32_t(fd);
    char detail[144];
    std::snprintf(detail, sizeof detail, "EXC_GUARD FD %s fd=%d flavor=%u code=%#llx subcode=%#llx",
                  label, fd, uint32_t(reason), (unsigned long long)code, (unsigned long long)descriptors_.at(fd).guard);
    c.fault(detail, c.pc() - 4, 0);
    result(c, 1, true);
    return true;
}

bool KernelFiles::handle(Cpu& c, int64_t syscall, bool message_batch) try {
    if ((syscall >= 313 && syscall <= 320) || syscall == 421) return aio_call(c, syscall);
    // vfs_syscalls.c chmod_extended_init: an explicit ACL (or removal)
    // is active even when mode is unchanged. Resolve the vnode as for chmod.
    const bool acl = (syscall == 282 || syscall == 283) && c.x(4) &&
        uint32_t(c.x(1)) == uint32_t(-101) && uint32_t(c.x(2)) == uint32_t(-101); // KAUTH_UID/GID_NONE
    if (acl) {
        const uint64_t security = c.x(4);
        if (security != 1) { // _FILESEC_REMOVE_ACL
            // kern_authorization.c kauth_copyinfilesec, sys/kauth.h:
            // 44-byte header, up to 32 ACEs on the same page, retry for more.
            const auto guess = std::min<uint64_t>(32, ((0ull - security - 44) & 16383) / 24);
            if (!c.proc.mem.check(security, 44 + 24 * guess, kProtRead)) return result(c, 14, true), true;
            const auto magic = c.proc.mem.load<uint32_t>(security), entries = c.proc.mem.load<uint32_t>(security + 36);
            if (!magic || !entries) return result(c, 14, true), true;
            if (*magic != 0x012cc16d || (*entries != UINT32_MAX && *entries > 128)) return result(c, 22, true), true;
            if (*entries != UINT32_MAX && *entries > guess && !c.proc.mem.check(security, 44 + 24 * *entries, kProtRead))
                return result(c, 14, true), true;
        }
        syscall = syscall == 282 ? 15 : 124;
    } else if (syscall == 277 || syscall == 282 || syscall == 283 || syscall == 291 || syscall == 292 || (syscall >= 341 && syscall <= 343)) {
        return extended_call(c, syscall);
    }
    const bool short_stat = (syscall >= 188 && syscall <= 190) || syscall == 469; // stat, fstat, lstat, fstatat
    if (short_stat) syscall = syscall == 188 ? 338 : syscall == 189 ? 339 : syscall == 190 ? 340 : 470;
    if (syscall == 480 || syscall == 481) {
        // uipc_syscalls.c recvmsg_x and sendmsg_x, used for QUIC. The first 48
        // bytes of a user64_msghdr_x are a user64_msghdr; msg_datalen follows.
        const bool receive = syscall == 480;
        const std::array<uint64_t, 4> saved{c.x(0), c.x(1), c.x(2), c.x(3)};
        const uint32_t count = std::min<uint32_t>(uint32_t(saved[2]), receive ? 100 : 256); // somaxrecvmsgx, somaxsendmsgx
        if (receive && (!count || uint32_t(saved[2]) > 1024 || (saved[3] & ~0x20080ull))) return result(c, 22, true), true; // MSG_DONTWAIT, MSG_NBIO
        uint32_t moved = 0;
        result(c, 0);
        for (; moved < count; ++moved) {
            const uint64_t message = saved[1] + uint64_t(moved) * 56;
            c.set_x(0, saved[0]);
            c.set_x(1, message);
            c.set_x(2, saved[3] | (receive && moved ? 0x80 : 0)); // wait only for the first one
            if (!handle(c, receive ? 27 : 28, true)) return false;
            if (c.pstate() >> 29 & 1) break;
            if (receive && !c.proc.mem.store<uint64_t>(message + 48, c.x(0))) { result(c, 14, true); break; }
        }
        const uint64_t error = c.pstate() >> 29 & 1 ? c.x(0) : 0;
        if (!error || (moved && (error == 4 || error == 35 || error == 55 || error == 40))) result(c, moved);
        for (int i = 1; i < 4; ++i) c.set_x(i, saved[i]);
        return true;
    }
    if (syscall >= 540 && syscall <= 543) {
        // sys_generic.c sys_preadv and sys_pwritev: the vectors are consecutive
        // in the file. A short or failed transfer ends the call.
        const uint64_t vectors = c.x(1), offset = c.x(3);
        const uint32_t count = uint32_t(c.x(2));
        const std::array<uint64_t, 4> saved{c.x(0), c.x(1), c.x(2), c.x(3)};
        if (!count || count > 1024) return result(c, 22, true), true;
        std::vector<GuestIoVec> list(count);
        if (!c.proc.mem.read(vectors, list.data(), count * sizeof(GuestIoVec))) return result(c, 14, true), true;
        uint64_t moved = 0;
        for (const auto& v : list) {
            c.set_x(0, saved[0]);
            c.set_x(1, v.address);
            c.set_x(2, v.size);
            c.set_x(3, offset + moved);
            if (!handle(c, syscall & 1 ? 154 : 153)) return false;
            const bool error = c.pstate() >> 29 & 1;
            if (error && moved) result(c, moved);
            else if (error) break;
            else moved += c.x(0);
            if (error || c.x(0) < v.size) break;
        }
        if (!(c.pstate() >> 29 & 1)) result(c, moved);
        for (int i = 1; i < 4; ++i) c.set_x(i, saved[i]);
        return true;
    }
    switch (syscall) {
    case 194: case 195:
        if ((uint32_t(c.x(0)) & ~0x1000u) != 8) return false;
        break;
    case 5: case 398: case 463: case 464: case 6: case 399: case 36:
    case 15: case 16: case 124: case 467: case 34: case 35: case 138: case 139:
    case 441: case 442: case 443: case 444: case 484: case 485: case 486: case 487:
    case 234: case 235: case 236: case 237: case 238: case 239: case 240: case 241:
    case 3: case 396: case 153: case 414: case 338: case 339: case 340:
    case 92: case 406: case 217: case 427: case 479: case 347: case 220: case 221: case 191: case 197: case 54: case 344: case 41: case 42: case 90:
    case 133: case 413: case 29: case 403:
    case 135: case 27: case 28: case 401: case 402: case 120: case 411:
    case 57: case 474: case 131: case 65: case 405:
    case 93: case 407: case 394: case 395: case 230: case 417:
    case 4: case 397: case 33: case 284: case 97: case 98: case 409: case 447: case 448: case 362: case 550: case 58: case 473: case 199:
    case 30: case 404: case 106:
    case 31: case 32: case 104: case 105: case 118: case 121: case 412: case 134:
    case 136: case 475: case 470: case 216: case 218: case 154: case 415: case 95: case 408: case 201:
    case 157: case 158: case 9: case 471: case 10: case 137: case 472: case 128: case 465: case 488: case 501: case 502: case 345: case 346: case 466: case 461: case 228: case 165:
    case 12: case 13: case 348: case 349: case 60: case 278: case 187: case 200: case 192: case 229: case 476: case 524: case 462: case 517: case 551:
    case 123: case 364: case 468: case 242: case 245: case 460: case 522: case 523:
    case 14: case 132: case 553: case 554: case 56: case 159: case 167: case 424: case 526: break;
    default: return false;
    }
    // xnu-10002.81.5 bsd/kern/kern_mman.c mmap: MAP_ANON uses fd for VM
    // flags, not fp_lookup. Don't queue behind unrelated file I/O. Keep
    // the locked path for JIT policy checks and pending deferred closes.
    constexpr uint32_t anon = 0x1000, jit = 0x800;
    const uint32_t mmap_flags = syscall == 197 ? uint32_t(c.x(3)) : 0;
    const bool anonymous = (mmap_flags & (anon | jit)) == anon;
    std::optional<FileLockTimer> lock_timer;
    std::unique_lock lock(mutex_, std::defer_lock);
    if (!anonymous || namespace_->has_retired.load()) {
        if (file_lock_stats.enabled) lock_timer.emplace(FileLockTimer{size_t(syscall) & 1023});
        lock.lock();
        if (lock_timer) lock_timer->took_lock();
        finish_retired();
    }
    switch (syscall) {
    case 3: case 4: case 396: case 397: case 153: case 154: case 414: case 415: // read, write, pread, pwrite
    case 5: case 398: case 463: case 464: case 6: case 399: // open (a new file goes through add_file), close
    case 338: case 339: case 340: case 470: case 33: case 199: case 92: case 406: case 220: // stat, access, lseek, fcntl, getattrlist
        break;
    default: // may change a name, link or mode: of the last component, never of the directory it resolves
        if (!anonymous) resolved_parent_ = {};
    }
    // uipc_syscalls.c::accept_nocancel copies anamelen before file_socket.
    std::optional<uint32_t> accept_capacity;
    if ((syscall == 30 || syscall == 404) && c.x(1)) {
        accept_capacity = c.proc.mem.load<uint32_t>(c.x(2));
        if (!accept_capacity) { result(c, 14, true); return true; }
    }
    if ((syscall == 105 || syscall == 118) && int(c.x(1)) == 0xffff &&
        socket_attribution(c, syscall == 105, lock)) return true;
    const bool vector_write = syscall == 121 || syscall == 412 || syscall == 487;
    const bool scalar_write = syscall == 4 || syscall == 397 || syscall == 154 || syscall == 415 || syscall == 485 || syscall == 486;
    if (!anonymous && !vector_write && !scalar_write) {
        if (route_socket_call(c, syscall, lock)) return true;
        if (control_socket_call(c, syscall, lock)) return true;
        if (local_socket_call(c, syscall, lock)) return true;
        if (network_call(c, syscall, lock, accept_capacity, message_batch)) return true;
    }
    auto fail = [&](int e) { result(c, e, true); return true; };
    bool vnode_wakeup = false, shared_pick_wakeup = false;
    // xnu-10002.81.5 vfs_vnops.c::filt_vnode_common accumulates the
    // whole hint if any subscribed bit matches. kpi_vfs.c::VNOP_REMOVE,
    // VNOP_RMDIR, VNOP_MKDIR and VNOP_RENAME supply these hints.
    auto post_vnode = [&](Node& node, uint32_t hint) {
        // xnu-10002.81.5 vfs_cache.c cache_purge_locked drops children
        // and search authorization. A mutating namei can itself populate
        // the cache, e.g. moving a symlink through that same symlink.
        if (node.directory) resolved_parent_ = {};
        // Directory presenters also compare the attributes around a
        // coordinated edit. A NOTE_WRITE here changed a directory entry.
        if (node.directory && node.picked && (hint & 2)) node.mark_modified();
        if (post_vnode_hint(node, hint)) {
            vnode_wakeup = true;
            if (node.picked) shared_pick_wakeup = true;
        }
    };
    auto done = [&](uint64_t v = 0) {
        result(c, v);
        if (vnode_wakeup) {
            lock.unlock(); // kevent registration takes the kernel lock before the fd table
            // The coordination service can own a knote on this same vnode.
            // Recheck peer queues as for the last close in a different task.
            if (shared_pick_wakeup) c.proc.kernel.peer_files_closed();
            else c.proc.kernel.file_events_changed(c);
        }
        return true;
    };
    // xnu-10002.81.5 bsd/kern/kern_resource.c::dosetrlimit, getrlimit,
    // proc_limitgetcur_nofile (set_launch_nofile_limits applies the same
    // rules for launchd's root setrlimit). The fd table and limit share the same lock.
    // Lowering the soft limit affects allocation, including dup, not open fds.
    if (syscall == 194)
        return c.proc.mem.write(c.x(1), nofile_limits_.data(), sizeof nofile_limits_) ? done() : fail(14);
    if (syscall == 195) {
        std::array<uint64_t, 2> requested;
        if (!c.proc.mem.read(c.x(1), requested.data(), sizeof requested)) return fail(14);
        if (requested[0] > requested[1]) return fail(22);
        if (requested[1] > nofile_limits_[1]) return fail(1); // mobile is not superuser
        nofile_limits_ = requested;
        return done();
    }
    if (syscall == 550) {
        std::string stop;
        int error;
        try { error = map_with_linking(c, stop); }
        catch (const std::bad_alloc&) { return fail(12); }
        if (!stop.empty()) {
            c.fault("map_with_linking_np: " + stop, c.pc() - 4, 0);
            return true;
        }
        return error ? fail(error) : done();
    }
    auto unsupported = [&](const std::string& detail) {
        c.fault(detail + " is not implemented", c.pc() - 4, 0); return true;
    };
    // bsd/dev/random/randomdev.c::random_write: only /dev/random takes entropy.
    // Reads use the generator of Windows, which collects its own, so the bytes
    // add nothing to it. They only have to be readable.
    // mem.c mmrw takes the bytes of /dev/null and /dev/zero without a look at them.
    auto write_device = [&](int device, std::span<const GuestIoVec> vectors) {
        if (device == 2) return fail(1);
        uint64_t total = 0;
        for (const auto& v : vectors) {
            if (v.size && device == 1 && !c.proc.mem.check(v.address, v.size, kProtRead)) return fail(14);
            total += v.size;
        }
        return done(total);
    };
    // xnu-10002.81.5 kern_guarded.c::fp_lookup_guarded_locked,
    // fp_guard_exception and fd_guard_ast. A wrong explicit guard is EPERM.
    // A prohibited ordinary operation raises a fatal GUARD_TYPE_FD exception.
    auto guard_error = [&](int fd, uint64_t guard) {
        auto it = descriptors_.find(fd);
        if (it == descriptors_.end()) return 9;
        if (!it->second.guard_flags) return 22;
        return it->second.guard == guard ? 0 : 1;
    };
    // sys_socket.c soo_write passes the whole uio to pru_sosend once,
    // with no address, flags or control. sosend limits resid to INT_MAX.
    auto socket_write = [&](const Socket& socket, std::span<const GuestIoVec> vectors, size_t total) {
        if (total > INT32_MAX) return fail(22);
        const SocketWrite input{vectors, total};
        if (socket.local) return local_socket_call(c, syscall, lock, &input);
        if (socket.host || socket.mp) return network_call(c, syscall, lock, {}, false, &input);
        if (socket.domain == 17) return route_socket_call(c, syscall, lock, &input);
        if (socket.control) return control_socket_call(c, syscall, lock, &input);
        // uipc_socket.c sosendcheck: an unconnected socket with no address.
        if (socket.peer_address.empty()) return fail(socket.type == 1 ? 57 : 39);
        return unsupported("write to a socket without a transport");
    };
    // A platform service registering a file presenter needs metadata and a
    // vnode watch (21D61 Foundation: O_SYMLINK | O_EVTONLY). Let it
    // observe already published vnodes only. Never walk the PC directory
    // on behalf of the service or give it an ordinary file descriptor.
    std::shared_ptr<Node> observed_pick;
    // Resolves symlinks on the root volume (namei); see resolve().
    auto resolved = [&](std::optional<std::string> path, bool follow_last, bool deny_links = false)
        -> std::optional<std::string> {
        if (!path) return path;
        int error = 0;
        auto out = resolve(c.proc, *path, follow_last, deny_links, error);
        if (!out && error == 13 && path->starts_with(IPA_SCOPE_PREFIX) && !c.proc.bundle &&
            c.proc.static_trust == true && c.proc.executable_signature && !c.proc.invalid_code_pages) {
            const auto found = nodes_.find(*path);
            const bool metadata = syscall == 338 || syscall == 340 || syscall == 470 || syscall == 220 || syscall == 476;
            const bool watch = (syscall == 5 || syscall == 398) && (c.x(1) & ~0x1000000ull) == 0x208000;
            if (found != nodes_.end() && (metadata || watch)) {
                observed_pick = found->second;
                if (watch && observed_pick->picked) {
                    // Neither retain the Windows handle across a replacement
                    // nor give a system service access to the file contents.
                    auto view = std::make_shared<Node>();
                    view->path = observed_pick->path;
                    view->inode = observed_pick->inode;
                    view->device = observed_pick->device;
                    view->directory = observed_pick->directory;
                    view->created_ns = observed_pick->created_ns;
                    view->modification_time = observed_pick->modification_time;
                    view->picked = observed_pick->picked;
                    observed_pick = std::move(view);
                }
                return path;
            }
        }
        if (!out) fail(error);
        return out;
    };
    auto path_arg = [&](uint64_t pointer, int dirfd) -> std::optional<std::string> {
        auto value = c.proc.mem.cstring(pointer, 1024);
        if (!value) {
            // xnu-10002.81.5 vfs_lookup.c namei: copyinstr exhausted MAXPATHLEN.
            fail(c.proc.mem.check(pointer, 1024, kProtRead) ? 63 : 14);
            return {};
        }
        if (value->empty()) { fail(2); return {}; }
        if (value->front() != '/') {
            std::string base = c.thread.directory.empty() ? directory_ : c.thread.directory;
            if (dirfd != -2) { // AT_FDCWD = -2, fcntl.h
                auto it = descriptors_.find(dirfd);
                if (it == descriptors_.end()) { fail(9); return {}; }
                if (!it->second.file->node) { fail(22); return {}; } // nameiat: file_vnode
                if (!it->second.file->node->directory) { fail(20); return {}; }
                base = it->second.file->node->path;
            }
            *value = base + "/" + *value;
        }
        return normalize(*value);
    };

    if (syscall == 56) {
        // vfs_syscalls.c revoke: for devices alone, by their owner.
        const auto path = resolved(path_arg(c.x(0), -2), true);
        if (!path) return true;
        const auto node = lookup(c.proc, *path);
        if (!node) return fail(2);
        if (!node->char_device) return fail(45);
        if (c.proc.audit_token[3] != node->uid && c.proc.euid()) return fail(1);
        return unsupported("revoke of a device");
    }
    if (syscall == 159 || syscall == 167 || syscall == 424 || syscall == 526) {
        // vfs_syscalls.c unmount, __mac_mount, fmount. An application has neither
        // the superuser nor an entitlement for these; the arguments come first.
        std::shared_ptr<Node> covered;
        const uint32_t flags = uint32_t(c.x(syscall == 159 ? 1 : 2));
        if (syscall == 526 && (flags & 0x24000)) return fail(45); // MNT_ROOTFS, MNT_IMGSRC_BY_INDEX
        if (syscall == 526 && (flags & 0x20)) return fail(1);     // MNT_UNION
        if (syscall != 159 && !c.proc.mem.cstring(c.x(0), 15))    // MFSNAMELEN
            return fail(c.proc.mem.check(c.x(0), 15, kProtRead) ? 63 : 14);
        if (syscall == 526) {
            const auto it = descriptors_.find(int(c.x(1)));
            if (it == descriptors_.end()) return fail(9);
            covered = it->second.file->node;
            if (!covered) return fail(22);
        } else {
            const auto path = resolved(path_arg(c.x(syscall != 159), -2), true);
            if (!path) return true;
            covered = lookup(c.proc, *path);
            if (!covered) return fail(2);
        }
        if (syscall == 159 && covered->path != "/" && covered->path != "/private/var") return fail(22); // not VROOT
        if (c.proc.euid()) return fail(1);
        return unsupported("mount or unmount by the superuser");
    }
    if (syscall == 12 || syscall == 13 || syscall == 348 || syscall == 349) {
        // vfs_syscalls.c chdir_internal and fchdir: a searchable directory. The
        // __pthread forms set the directory of one thread, and -1 removes it.
        const bool own = syscall >= 348;
        std::string path;
        if (syscall == 13 || syscall == 349) {
            if (own && int(c.x(0)) == -1) {
                if (c.thread.directory.empty()) return fail(9);
                c.thread.directory.clear();
                return done();
            }
            const auto it = descriptors_.find(int(c.x(0)));
            if (it == descriptors_.end()) return fail(9);
            if (!it->second.file->node) return fail(20);
            path = it->second.file->node->path;
        } else {
            const auto found = resolved(path_arg(c.x(0), -2), true);
            if (!found) return true;
            path = *found;
        }
        const auto node = lookup(c.proc, path);
        if (!node) return fail(2);
        if (!node->directory) return fail(20);
        if (!(user_access(c.proc, *node) & 1)) return fail(13);
        (own ? c.thread.directory : directory_) = path;
        return done();
    }
    if (syscall == 242 || syscall == 245) { // fsctl, ffsctl
        if (syscall == 242) {
            const auto path = resolved(path_arg(c.x(0), -2), !(c.x(3) & 1));
            if (!path) return true;
            if (!lookup(c.proc, *path)) return fail(2);
        } else if (!descriptors_.contains(int(c.x(0)))) return fail(9);
        // vfs_syscalls.c fsctl_internal passes the remaining commands to
        // VNOP_IOCTL. A file system without the command answers ENOTTY, and
        // no volume here is APFS (J 68 marks a cache file purgeable) or a
        // network file system (z 23, afpfsByteRangeLock2FSCTL: SQLite asks
        // with it how to lock the database). The numbers of fcntl come from
        // the kernel alone.
        const uint32_t command = uint32_t(c.x(1)), size = command >> 16 & 0x1fff;
        if (command & 0x80000000u && size) {
            std::vector<uint8_t> data(size);
            if (!c.proc.mem.read(c.x(2), data.data(), size)) return fail(14);
        }
        switch (command) {
        case 0x80044101: case 0x20006832: case 0x20006834: // SYNC_VOLUME, EVAL_ROOTAUTH, TEST_FSE_ACCESS_GRANTED
        case 0x2000410f: case 0xc0044115: // ROUTEFS_SETROUTEID, FD_ONLY_OPEN_ONCE
            return unsupported("fsctl command " + std::to_string(command));
        case 41: case 44: case 51: case 53: case 54: case 68: case 70: case 71: case 75: case 77:
        case 79: case 80: case 81: case 82: case 85: case 99: case 100:
        case 0xc0084110: case 0xc0084111: // FSIOC_FIOSEEKHOLE, FSIOC_FIOSEEKDATA
            return fail(22);
        case 0xc00c4114: break; // FSIOC_CAS_BSDFLAGS, below with chflags
        default: // 18 and 19 of A: the disk conditioner
            if ((command >> 8 & 0xff) == 'A' && (command & 0xff) >= 18 && (command & 0xff) <= 19)
                return unsupported("fsctl command " + std::to_string(command));
            return fail(25); // ENOTTY
        }
    }
    if (syscall == 60 || syscall == 278) {
        // xnu-10002.81.5 vfs_syscalls.c umask_extended passes
        // KAUTH_FILESEC_NONE, ignoring xsecurity. Both use umask1 under
        // the descriptor lock and return the previous ALLPERMS mask.
        const uint32_t old = creation_mask_;
        creation_mask_ = uint32_t(c.x(0)) & 07777;
        return done(old);
    }
    if (syscall == 462 || syscall == 517) {
        // clonefileat and fclonefileat: this volume cannot share the blocks of two
        // files. copyfile() then copies the contents.
        const bool by_fd = syscall == 517;
        if (by_fd ? !descriptors_.contains(int(c.x(0))) : false) return fail(9);
        if (!by_fd) {
            const auto source = resolved(path_arg(c.x(1), int(c.x(0))), !(c.x(4) & 1));
            if (!source) return true;
            if (!lookup(c.proc, *source)) return fail(2);
        }
        const auto target = resolved(path_arg(c.x(by_fd ? 2 : 3), int(c.x(by_fd ? 1 : 2))), false);
        if (!target) return true;
        return fail(lookup(c.proc, *target) ? 17 : 45);
    }

    if (syscall >= 234 && syscall <= 241) {
        // xnu-10002.81.5 vfs_syscalls.c::{get,set,remove,list}xattr and fd variants,
        // vfs_xattr.c::vn_{get,set,remove,list}xattr, vfs_subr.c::vnode_authorize.
        const bool by_fd = syscall & 1, get = syscall <= 235, list = syscall >= 240;
        const bool remove = syscall == 238 || syscall == 239;
        const uint32_t options = uint32_t(c.x(list ? 3 : remove ? 2 : 5));
        if (options & (0x18u | unsigned(by_fd))) return fail(22);
        if (options & ~(list ? 0x27u : get ? 0x21u : remove ? 1u : 7u))
            return unsupported("extended attribute options " + std::to_string(options));
        std::shared_ptr<Node> node;
        auto find_node = [&] {
            if (by_fd) {
                auto it = descriptors_.find(int(c.x(0)));
                if (it == descriptors_.end()) return 9;
                node = it->second.file->node;
                return node ? 0 : 22;
            }
            auto path = resolved(path_arg(c.x(0), -2), !(options & 1));
            if (!path) return -1; // path_arg and resolved already set errno
            node = lookup(c.proc, *path);
            return node ? 0 : 2;
        };
        if (get || list)
            if (int e = find_node()) return e < 0 ? true : fail(e);
        if (list) {
            // vn_listxattr requires KAUTH_VNODE_READ_EXTATTRIBUTES. Each
            // visible name includes its NUL; default_listxattr allows
            // earlier complete names to reach the caller before ERANGE.
            if (!(access_bits(c.proc, *node) & 4)) return fail(13);
            const uint64_t dest = c.x(1), capacity = c.x(2);
            uint64_t used = 0;
            for (const auto& [key, value] : node->xattrs) {
                if (key.starts_with("com.apple.system.")) continue;
                const auto length = key.size() + 1;
                if (dest && capacity) {
                    if (length > capacity - used) return fail(34);
                    if (dest > UINT64_MAX - used || !c.proc.mem.write(dest + used, key.c_str(), length))
                        return fail(14);
                }
                used += length;
            }
            return done(used);
        }
        auto name = c.proc.mem.cstring(c.x(1), 128);
        if (!name) return fail(c.proc.mem.check(c.x(1), 128, kProtRead) ? 63 : 14);
        if (name->starts_with("com.apple.system.")) {
            if (remove) return fail(1);
            return unsupported("protected xattr entitlement for " + *name);
        }
        const auto size = c.x(3);
        if (!get && !remove) {
            if (size && !c.x(2)) return fail(22);
            if (size > INT32_MAX) return fail(7);
        }
        if (!get)
            if (int e = find_node()) return e < 0 ? true : fail(e);
        if ((options & 6) == 6 || !valid_xattr_name(*name)) return fail(22);
        // Sandbox 21D61 "forbidden-rootless-xattr": ordinary set/remove
        // must not be able to create, replace or strip a storage class.
        if (!get && *name == "com.apple.rootless") return fail(1);
        if (!node->data_volume && !get) return fail(30);
        if (!get && node->immutable(true)) return fail(1);
        const uint32_t access = access_bits(c.proc, *node);
        if (!(access & (get ? 4 : 2))) return fail(13);
        const bool copy_value = get && c.x(2) && (by_fd ? size != 0 : size != UINT32_MAX && size != UINT64_MAX);
        if ((!get || copy_value) && !remove && uint32_t(c.x(4)) && *name != "com.apple.ResourceFork") return fail(22);
        const bool finder_info = *name == "com.apple.FinderInfo";
        // xnu-10002.81.5 bsd/vfs/vfs_xattr.c default_setxattr: FinderInfo
        // is exactly 32 bytes. An all-zero payload removes it after checking
        // CREATE/REPLACE. This volume stores the value on its own vnode.
        if (finder_info && !get && !remove && size != 32) return fail(22);
        auto& attrs = node->xattrs;
        auto existing = attrs.find(*name);
        // xnu-10002.81.5 vfs_xattr.c::default_getxattr returns ENOATTR when
        // no attribute entry exists, including on a read-only vnode. Bundle
        // and system vnodes carry only their actual stored attributes; an
        // absent name is not an unimplemented operation. In particular this
        // lets Foundation select a text encoding from the file's bytes.
        const bool fork = *name == "com.apple.ResourceFork";
        if (fork && (node->directory || node->symlink || node->socket || node->fifo)) return fail(1);
        if (existing == attrs.end() && (get || remove || (options & 4))) return fail(93); // ENOATTR
        if (*name == "com.apple.decmpfs")
            return unsupported("extended attribute " + *name + " on " + node->path);
        if (fork && !remove) {
            // default_getxattr and default_setxattr: the fork is read and written
            // at the position. A read may be short, a write never shortens it.
            const uint64_t position = uint32_t(c.x(4));
            if (get) {
                const auto& value = existing->second;
                if (!copy_value) return done(value.size());
                const uint64_t count = position >= value.size() ? 0 : std::min<uint64_t>(size, value.size() - position);
                return count && !c.proc.mem.write(c.x(2), value.data() + position, count) ? fail(14) : done(count);
            }
            if (existing != attrs.end() && (options & 2)) return fail(17);
            if (position + size > UINT32_MAX) return fail(22);
            if (size && !c.proc.mem.check(c.x(2), size, kProtRead)) return fail(14);
            if (size) {
                auto& value = attrs[*name];
                value.resize(std::max<size_t>(value.size(), size_t(position + size)));
                if (!c.proc.mem.read(c.x(2), value.data() + position, size)) return fail(14);
            }
            node->changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            post_vnode(*node, 0x08);
            return done();
        }
        if (get) {
            auto& value = existing->second;
            if (copy_value) {
                if (size < value.size()) return fail(34); // ERANGE
                if (!value.empty() && !c.proc.mem.write(c.x(2), value.data(), value.size())) return fail(14);
            }
            return done(value.size());
        }
        if (remove) attrs.erase(existing);
        else {
            if (existing != attrs.end() && (options & 2)) return fail(17);
            if (size && !c.proc.mem.check(c.x(2), size, kProtRead)) return fail(14);
            std::vector<uint8_t> value(size);
            if (size && !c.proc.mem.read(c.x(2), value.data(), size)) return fail(14);
            if (finder_info && std::all_of(value.begin(), value.end(), [](uint8_t b) { return b == 0; }))
                attrs.erase(*name);
            else attrs.insert_or_assign(*name, std::move(value));
        }
        node->changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        // XNU kpi_vfs.c::VNOP_SETXATTR/VNOP_REMOVEXATTR post on success.
        post_vnode(*node, 0x08); // NOTE_ATTRIB (bsd/sys/event.h)
        return done();
    }
    if (syscall == 16 || syscall == 123 || syscall == 364 || syscall == 468) {
        // xnu-10002.81.5 bsd/kern/syscalls.master #16. fchownat_internal
        // follows the last link for chown; vn_chown_internal submits only
        // attributes other than VNOVAL.
        std::shared_ptr<Node> node;
        const bool at = syscall == 468;
        if (syscall == 123) { // fchown
            const auto it = descriptors_.find(int(c.x(0)));
            if (it == descriptors_.end()) return fail(9);
            node = it->second.file->node;
            if (!node) return fail(22);
        } else {
            const uint32_t flags = at ? uint32_t(c.x(4)) : 0;
            if (flags & ~0x820u) return fail(22);
            const auto path = resolved(path_arg(c.x(at), at ? int(c.x(0)) : -2), syscall != 364 && !flags, flags & 0x800);
            if (!path) return true;
            node = lookup(c.proc, *path);
        }
        if (!node) return fail(2);
        const auto uid = uint32_t(c.x(1 + at)), gid = uint32_t(c.x(2 + at));
        const bool change_owner = uid != UINT32_MAX && uid != node->uid;
        const bool change_group = gid != UINT32_MAX && gid != node->gid;
        // vfs_subr.c::vnode_authattr checks third-party ownership and group
        // membership before vnode_authorize. The guest has one group and
        // no ACL grants TAKE_OWNERSHIP or WRITE_SECURITY on another's vnode.
        // The superuser (kauth_cred_issuser) skips both checks and needs
        // only KAUTH_VNODE_CHECKIMMUTABLE.
        const auto euid = c.proc.audit_token[1], egid = c.proc.audit_token[2];
        const bool superuser = euid == 0;
        if (!superuser && ((change_owner && uid != euid) || (change_group && gid != egid))) return fail(1);
        if (!node->data_volume) return fail(30); // kpi_vfs.c::vnode_setattr, EROFS
        if (!superuser && (change_owner || change_group) && euid != node->uid) return fail(1);
        if ((change_owner || change_group) && node->immutable()) return fail(1);
        if (uid != UINT32_MAX || gid != UINT32_MAX) {
            if (change_owner) node->uid = uid;
            if (change_group) node->gid = gid;
            node->mode &= ~06000u; // vnode_authattr clears both set-ID bits.
            node->changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        }
        // kpi_vfs.c::VNOP_SETATTR posts NOTE_ATTRIB on every successful
        // request, including a request with no active attributes.
        post_vnode(*node, 0x08);
        return done();
    }
    if (syscall == 15 || syscall == 124 || syscall == 467) {
        // xnu-10002.81.5 vfs_syscalls.c::{fchmodat_internal,chmod_vnode,fchmod1}
        // and vfs_subr.c::vnode_authattr. No ACLs are set on the local data
        // volume. chmod_vnode translates EACCES to EPERM.
        std::shared_ptr<Node> node;
        const bool at = syscall == 467;
        if (syscall == 124) {
            auto it = descriptors_.find(int(c.x(0)));
            if (it == descriptors_.end()) return fail(9);
            node = it->second.file->node;
            if (!node) return fail(22);
        } else {
            const uint32_t flags = at ? uint32_t(c.x(3)) : 0;
            if (flags & ~0x820u) return fail(22); // sys/fcntl.h AT_SYMLINK_NOFOLLOW[_ANY]
            auto path = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), !flags, flags & 0x800);
            if (!path) return true;
            node = lookup(c.proc, *path);
            if (!node) return fail(2);
        }
        if (!node->data_volume) return fail(30); // EROFS
        const auto requested = uint32_t(c.x(acl ? 3 : at ? 2 : 1));
        const auto mode = acl && requested == UINT32_MAX ? node->mode : requested & 07777;
        if (mode != node->mode && c.proc.euid() != 0 &&
            (node->uid != c.proc.euid() || ((mode & 02000) && !c.proc.group_member(node->gid)))) return fail(1);
        if (mode != node->mode && node->immutable()) return fail(1);
        if (acl) {
            // vfs_subr.c vnode_authattr: adding an ACL needs WRITE_SECURITY.
            // kpi_vfs.c vnode_setattr rejects va_acl on our non-extended
            // mounts (see getvolattrlist above), before changing any mode.
            if (c.x(4) != 1 && c.proc.euid() && node->uid != c.proc.euid()) return fail(1);
            return fail(45); // ENOTSUP
        }
        node->mode = mode;
        node->changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        post_vnode(*node, 0x08); // XNU kpi_vfs.c::VNOP_SETATTR
        return done();
    }
    // vfs_subr.c vnode_authattr: a user changes only the UF_SETTABLE flags. The
    // hook mpo_vnode_check_setflags wants an entitlement for UF_DATAVAULT.
    const auto flags_error = [&](const Node& node, uint32_t flags) {
        const uint32_t changed = flags ^ node.flags;
        if (changed & ~(c.proc.euid() ? 0xffffu : 0x3fffffffu)) return 1;
        // 21D61 libsystem_sandbox 0x1f1e2cc74..ce0 walks the tree
        // after setting the root's class. Authorize through that class.
        if ((changed & 0x80) && !storage_access(c.proc, node, true)) return 1;
        return 0;
    };
    // kpi_vfs.c vnode_setattr keeps SF_SUPPORTED and UF_SETTABLE. decmpfs.c
    // decmpfs_update_attributes: UF_COMPRESSED is turned on only for a file that
    // already carries the com.apple.decmpfs attribute.
    const auto stored_flags = [](const Node& node, uint32_t flags) {
        return flags & 0x009fffffu & (node.xattrs.contains("com.apple.decmpfs") ? ~0u : ~0x20u);
    };
    if (syscall == 34 || syscall == 35 || syscall == 242 || syscall == 245) {
        // xnu-10002.81.5 vfs_syscalls.c::{chflags,fchflags,chflags1}: follow
        // links, require ownership, then VNOP_SETATTR. handle_flags is the
        // same with a comparison: the flags change only from the expected
        // ones, and those found come back. An immutable file stays open to a
        // change of its flags (KAUTH_VNODE_NOIMMUTABLE; kern.securelevel is 0).
        const bool swap = syscall >= 242;
        std::array<uint32_t, 3> swapped{}; // expected, new, actual
        if (swap && !c.proc.mem.read(c.x(2), swapped.data(), sizeof swapped)) return fail(14);
        std::shared_ptr<Node> node;
        if (syscall == 35 || syscall == 245) {
            auto it = descriptors_.find(int(c.x(0)));
            if (it == descriptors_.end()) return fail(9);
            node = it->second.file->node;
            if (!node) return fail(22);
        } else {
            auto path = resolved(path_arg(c.x(0), -2), !swap || !(c.x(3) & 1));
            if (!path) return true;
            node = lookup(c.proc, *path);
            if (!node) return fail(2);
        }
        if (!node->data_volume) return fail(30); // EROFS
        if (node->uid != c.proc.euid() && c.proc.euid() != 0) return fail(1);
        uint32_t flags = (swap ? swapped[1] : uint32_t(c.x(1))) & ~0xc0000000u; // vnode_authattr drops SF_SYNTHETIC
        if (int error = flags_error(*node, flags)) return fail(error);
        const uint32_t found = node->flags;
        if (swap && swapped[0] != found) {
            swapped[2] = found;
            return c.proc.mem.write(c.x(2), swapped.data(), sizeof swapped) ? done() : fail(14);
        }
        node->flags = stored_flags(*node, flags);
        node->changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        post_vnode(*node, 0x08); // NOTE_ATTRIB
        swapped[2] = found;
        if (swap && !c.proc.mem.write(c.x(2), swapped.data(), sizeof swapped)) return fail(14);
        return done();
    }
    if (syscall == 460) {
        // xnu-10002.81.5 net/necp_client.c necp_match_policy: validate before copyin.
        if (!c.x(0) || !c.x(1) || c.x(1) > 1024 || !c.x(2)) return fail(22);
        return unsupported("necp_match_policy");
    }
    if (syscall == 522) {
        // net/necp.c necp_session_open checks necp_is_platform_binary before privilege.
        if (!(c.proc.static_trust == true || c.proc.cryptex_trust == true) ||
            !c.proc.executable_signature || c.proc.invalid_code_pages.load()) return fail(13);
        return unsupported("platform necp_session_open");
    }
    if (syscall == 501) {
        // xnu-10002.81.5 bsd/net/necp_client.c::necp_open: ordinary
        // DTYPE_NETPOLICY fileglob with FREAD, FD_CLOEXEC and no clients.
        if (uint32_t(c.x(0))) return unsupported("necp_open flags " + std::to_string(uint32_t(c.x(0))));
        auto file = std::make_shared<OpenFile>();
        file->necp = std::make_shared<NecpDescriptor>();
        const int fd = allocate_fd({file, 1});
        return fd < 0 ? fail(24) : done(fd);
    }
    if (syscall == 502 || syscall == 523) {
        // necp_find_fd_data requests ENODEV from fp_get_ftype on type mismatch.
        const int fd = int(c.x(0));
        const auto it = descriptors_.find(fd);
        if (it == descriptors_.end()) return fail(9);
        if (!it->second.file->necp) return fail(19);
        // net/necp.c necp_session_find_from_fd rejects a client descriptor.
        if (syscall == 523) return fail(22);
        std::string stop;
        uint64_t copied = 0;
        int error = it->second.file->necp->action(c, copied, stop);
        if (!stop.empty()) return unsupported(stop);
        return error ? fail(error) : done(copied);
    }
    if (syscall == 42) {
        // xnu-10002.81.5 syscalls.master, sys_pipe.c::pipe. libsystem_kernel
        // stores the two return registers in its caller's fildes array.
        auto pipe = std::make_shared<Pipe>();
        auto reader = std::make_shared<OpenFile>(), writer = std::make_shared<OpenFile>();
        reader->pipe = writer->pipe = pipe;
        reader->pipe_inode = next_inode_++;
        writer->pipe_inode = next_inode_++;
        writer->flags = 1; // O_WRONLY; reader is O_RDONLY
        const int rd = allocate_fd({reader, 0});
        if (rd < 0) return fail(24);
        const int wr = allocate_fd({writer, 0});
        if (wr < 0) {
            descriptors_.erase(rd);
            return fail(24);
        }
        c.set_x(1, wr);
        return done(rd);
    }
    const bool fcntl_dup = (syscall == 92 || syscall == 406) && (int(c.x(1)) == 0 || int(c.x(1)) == 67);
    if (syscall == 41 || fcntl_dup) {
        // xnu-10002.81.5 kern_descrip.c sys_dup/finishdup: a new
        // fileproc refers to the same fileglob, with its own fd flags.
        const int old = int(c.x(0));
        auto it = descriptors_.find(old);
        if (it == descriptors_.end()) return fail(9);
        if (it->second.guard_flags & 2) return guard_fault(c, FdGuard::Dup, int(c.x(0)));
        // kern_descrip.c fcntl_nocancel F_DUPFD/F_DUPFD_CLOEXEC (bsd/sys/fcntl.h).
        const int minimum = fcntl_dup ? int(c.x(2)) : 0;
        if (fcntl_dup && (minimum < 0 || uint64_t(minimum) >= std::min<uint64_t>(max_files_per_process, nofile_limits_[0])))
            return fail(22);
        const uint32_t flags = (it->second.file->confined ? 2u : 0u) | (fcntl_dup && int(c.x(1)) == 67 ? 1u : 0u);
        const int fd = allocate_fd({it->second.file, flags}, minimum);
        return fd < 0 ? fail(24) : done(fd);
    }
    if (syscall == 362 || syscall == 443) {
        // xnu-10002.81.5 kern_guarded.c guarded_kqueue_np validates
        // GUARD_REQUIRED (DUP), GUARD_ALL and the id before kqueue_internal.
        Descriptor descriptor{};
        if (syscall == 443) {
            descriptor.guard_flags = uint32_t(c.x(1));
            if (!(descriptor.guard_flags & 2) || (descriptor.guard_flags & ~31u)) return fail(22);
            const auto guard = c.proc.mem.load<uint64_t>(c.x(0));
            if (!guard) return fail(14);
            if (!*guard) return fail(22);
            descriptor.guard = *guard;
        }
        // kern_event.c kqueue_internal: DTYPE_KQUEUE, FREAD|FWRITE, FP_CLOEXEC|FP_CLOFORK.
        descriptor.fd_flags = 3;
        descriptor.file = std::make_shared<OpenFile>(OpenFile{nullptr, 0, 2, std::make_shared<Kqueue>()});
        const int fd = allocate_fd(std::move(descriptor));
        return fd < 0 ? fail(24) : done(fd);
    }
    if (syscall == 97) {
        // xnu-10002.81.5 bsd/kern/uipc_syscalls.c socket_common: falloc,
        // FREAD|FWRITE, socreate; bsd/kern/uipc_usrreq.c unp_attach.
        // netinet/in_proto.c inetsw, netinet6/in6_proto.c inet6sw: a stream
        // defaults to TCP, a datagram to UDP. tcp_usrreq.c::tcp_usr_attach
        // allocates the PCB in CLOSED state.
        // socket.h AF_MAX is 41 in 21D61. No domain is registered for
        // AF_UNSPEC or outside that range. uipc_socket.c socreate_internal
        // returns EAFNOSUPPORT when pffinddomain fails; socket_common does
        // falloc first, so descriptor exhaustion takes precedence.
        const int family = int(c.x(0));
        if (family <= 0 || family >= 41) {
            const int fd = allocate_fd({std::make_shared<OpenFile>(), 0});
            if (fd < 0) return fail(24); // EMFILE
            descriptors_.erase(fd);
            return fail(47); // EAFNOSUPPORT
        }
        const bool internet = family == 2 || family == 30;
        const bool tcp = internet && ((int(c.x(1)) == 1 && (int(c.x(2)) == 0 || int(c.x(2)) == 6)) ||
                                      (int(c.x(1)) == 2 && (int(c.x(2)) == 0 || int(c.x(2)) == 17)));
        // uipc_proto.c localsw: both stream and datagram use unp_attach.
        const bool local = int(c.x(0)) == 1 && (int(c.x(1)) == 1 || int(c.x(1)) == 2) && int(c.x(2)) == 0;
        // in_proto.c inetsw: SOCK_DGRAM / IPPROTO_ICMP with icmp_dgram_usrreqs,
        // open to unprivileged processes (ping without root).
        // in6_proto.c inet6sw: the same for IPPROTO_ICMPV6 with icmp6_dgram_usrreqs.
        const int icmp_protocol = family == 2 ? 1 : 58;
        const bool icmp = internet && int(c.x(1)) == 2 && int(c.x(2)) == icmp_protocol;
        // net/rtsock.c routesw, rts_attach: raw_attach without SS_PRIV.
        // The peer is route_src inside the guest, never a host raw socket.
        const bool route = family == 17 && int(c.x(1)) == 3 &&
                           (int(c.x(2)) == 0 || int(c.x(2)) == 2 || int(c.x(2)) == 30);
        // mp_proto.c mpsw, socreate_internal: only SOCK_STREAM/IPPROTO_TCP.
        if (family == 39 && (int(c.x(1)) != 1 || (int(c.x(2)) && int(c.x(2)) != 6))) {
            const int fd = allocate_fd({std::make_shared<OpenFile>(), 0});
            if (fd < 0) return fail(24);
            descriptors_.erase(fd);
            return fail(int(c.x(2)) == 6 ? 41 : 43);
        }
        if (!tcp && !local && !icmp && !route && family != 39) {
            // socreate_internal: pffindproto and pffindtype find no such socket, or
            // rip_attach / rip6_attach (which also stand for every other protocol of
            // SOCK_RAW) refuse a process without SS_PRIV.
            const int type = int(c.x(1)), protocol = int(c.x(2));
            static const std::set<int> domains = {1, 2, 17, 27, 29, 30, 32, 39, 40}; // net_init_domain
            static const std::set<int> v4 = {1, 2, 4, 6, 17, 41, 47, 50, 51, 255}, v6 = {4, 6, 17, 41, 43, 44, 50, 51, 58, 60, 255};
            int error = 0;
            if (!domains.contains(family)) error = 47;
            else if (internet) error = type == 3 ? 1 : protocol && (family == 2 ? v4 : v6).contains(protocol) ? 41 : 43;
            else if (family == 1) error = 43;
            if (error) {
                const int fd = allocate_fd({std::make_shared<OpenFile>(), 0});
                if (fd < 0) return fail(24);
                descriptors_.erase(fd);
                return fail(error);
            }
            return unsupported("socket domain/type/protocol " + std::to_string(c.x(0)) + "/" +
                               std::to_string(c.x(1)) + "/" + std::to_string(c.x(2)));
        }
        auto file = std::make_shared<OpenFile>(OpenFile{nullptr, 0, 2 /* O_RDWR */});
        file->socket.emplace(family, int(c.x(1)), c.proc);
        // in_proto.c inetsw / in6_proto.c inet6sw: pffindtype selects
        // TCP or UDP when the application does not request a protocol.
        if (internet) file->socket->protocol = icmp ? icmp_protocol : file->socket->type == 1 ? 6 : 17;
        if (file->socket->protocol == 6) file->socket->buffer_bytes = {1448 * 256, 1448 * 384};
        // udp_usrreq.c udp_attach / udp6_attach: soreserve(udp_sendspace,
        // udp_recvspace); udp_init raises recvspace to 786896 when the mbuf
        // pool is at least 96 MB (nmbclusters 49152, see bsd.cpp).
        if (file->socket->protocol == 17) file->socket->buffer_bytes = {9216, 786896};
        if (internet) attach_internet_pcb(*file->socket);
        if (local) attach_local_pcb(*file->socket);
        if (family == 39) {
            // mptcp_usrreq.c mptcp_attach, tcp_usrreq.c tcp_{send,recv}space.
            file->socket->mp = std::make_shared<Multipath>();
            file->socket->buffer_bytes = {1448 * 256, 1448 * 384};
        }
        if (route) {
            // raw_cb.c raw_attach: one listener per socket, shared by dup/fileport.
            auto& listeners = namespace_->route_listeners;
            std::erase_if(listeners, [](auto& w) { return w.expired(); });
            listeners.emplace_back(file);
            file->socket->route_protocol = int(c.x(2));
            file->socket->buffer_bytes = {8192, 8192}; // net/raw_cb.h RAWSNDQ, RAWRCVQ
            file->socket->options |= 0x40; // sys/socket.h SO_USELOOPBACK
        }
#ifdef _WIN32
        // Without a network the transport reaches lo0 only (HostNetwork's
        // loopback_only); ICMP then has nobody to ask and stays a bare PCB.
        if (internet && (c.proc.opts.network || !icmp)) {
            ensure_network(c.proc);
            int error = 0;
            file->socket->host = icmp ? network_->open_icmp(family, error) : network_->open(int(c.x(0)), int(c.x(1)), error, c.proc.euid());
            if (error) return fail(error);
        }
#endif
        const int fd = allocate_fd({file, 0});
        if (family == 39 && c.proc.opts.trace_network) std::fprintf(stderr, "[mp] socket fd=%d protocol=%d\n", fd, int(c.x(2)));
        return fd < 0 ? fail(24 /* EMFILE */) : done(fd);
    }
    if (syscall == 136 || syscall == 475) {
        // xnu-10002.81.5 bsd/vfs/vfs_syscalls.c mkdir/mkdirat -> mkdir1at:
        // namei(CREATE, NOFOLLOW on the last component), EEXIST if it is
        // there, the parent must be a searchable, writable directory
        // (vnode_authorize KAUTH_VNODE_ADD_SUBDIRECTORY), EROFS on a
        // read-only mount; the new mode is mode & ~umask & ACCESSPERMS.
        const bool at = syscall == 475;
        auto path = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), false);
        if (!path) return true;
        if (*path == "/") return fail(17);
        if (lookup(c.proc, *path)) return fail(17); // EEXIST
        const auto parent_path = path->substr(0, std::max<size_t>(1, path->rfind('/')));
        auto parent = lookup(c.proc, parent_path);
        if (!parent) return fail(2);
        if (!parent->directory) return fail(20);
        if (!parent->data_volume) return fail(30); // EROFS: system volume and runner namespaces
        if (parent->immutable(true)) return fail(1);
        const uint32_t bits = access_bits(c.proc, *parent);
        if ((bits & 3) != 3) return fail(13); // EACCES: needs write and search
        if (parent->picked) {
            if (int e = open_picked(c.proc, *parent, *path, true, true)) return fail(e);
        } else add_node(*path, {});
        auto node = nodes_[*path];
        node->directory = node->data_volume = true;
        node->device = data_device;
        node->mode = uint32_t(c.x(at ? 2 : 1)) & 0777 & ~creation_mask_;
        node->uid = c.proc.euid(), node->gid = c.proc.egid();
        dirty_path(*path);
        if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[vfs] mkdir %s\n", path->c_str());
        post_vnode(*parent, 0x12); // NOTE_LINK | NOTE_WRITE
        return done();
    }
    if (syscall == 132 || syscall == 553 || syscall == 14 || syscall == 554) {
        // vfs_syscalls.c mkfifo1; mknodat_internal goes there for S_IFIFO and
        // wants the superuser for a device.
        const bool at = syscall >= 553;
        const uint32_t mode = uint32_t(c.x(at ? 2 : 1));
        if ((syscall == 14 || syscall == 554) && (mode & 0170000) != 0010000)
            return c.proc.euid() ? fail(1) : unsupported("mknod of a device");
        auto path = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), false);
        if (!path) return true;
        if (*path == "/" || lookup(c.proc, *path)) return fail(17);
        auto parent = lookup(c.proc, path->substr(0, std::max<size_t>(1, path->rfind('/'))));
        if (!parent) return fail(2);
        if (!parent->directory) return fail(20);
        if (!parent->data_volume) return fail(30);
        if (parent->picked) return fail(45); // no FIFOs on this mount
        if (parent->immutable(true)) return fail(1);
        if ((access_bits(c.proc, *parent) & 3) != 3) return fail(13);
        add_node(*path, {});
        auto node = nodes_[*path];
        node->fifo = node->data_volume = true;
        node->device = data_device;
        node->mode = mode & 07777 & ~creation_mask_;
        node->uid = c.proc.euid(), node->gid = c.proc.egid();
        dirty_path(*path);
        post_vnode(*parent, 2); // NOTE_WRITE
        return done();
    }
    // Data-volume namespace changes and file sizes (vfs_syscalls.c). To remove a
    // name is KAUTH_VNODE_DELETE_CHILD, which an append-only directory refuses.
    auto writable_dir = [&](const std::shared_ptr<Node>& dir, bool remove = false) {
        if (!dir) return 2;
        if (!dir->directory) return 20;
        if (!dir->data_volume) return 30; // EROFS
        if (dir->immutable(!remove)) return 1;
        const uint32_t bits = access_bits(c.proc, *dir);
        return (bits & 3) == 3 ? 0 : 13;
    };
    auto parent_of = [](const std::string& path) { return path.substr(0, std::max<size_t>(1, path.rfind('/'))); };
    if (syscall == 57 || syscall == 474) {
        // vfs_syscalls.c symlinkat_internal: the contents are not looked up,
        // an existing last component is EEXIST, the parent must be writable.
        const bool at = syscall == 474;
        std::string contents;
        for (uint64_t from = c.x(0);; ++from) {
            const auto byte = c.proc.mem.load<char>(from);
            if (!byte) return fail(14);
            if (!*byte) break;
            if (contents.size() == 1023) return fail(63); // MAXPATHLEN
            contents.push_back(*byte);
        }
        auto path = resolved(path_arg(c.x(at ? 2 : 1), at ? int(c.x(1)) : -2), false);
        if (!path) return true;
        if (*path == "/" || lookup(c.proc, *path)) return fail(17);
        auto parent = lookup(c.proc, parent_of(*path));
        if (int e = writable_dir(parent)) return fail(e);
        if (parent->picked) return fail(45); // no symlinks on this mount
        add_node(*path, {});
        auto node = nodes_[*path];
        node->symlink = node->data_volume = has_system_symlinks_ = true;
        node->link = std::move(contents);
        node->device = data_device;
        node->mode = 0755;
        node->uid = c.proc.euid(), node->gid = c.proc.egid();
        dirty_path(*path);
        post_vnode(*parent, 2); // NOTE_WRITE
        return done();
    }
    if (syscall == 200) { // truncate
        const auto path = resolved(path_arg(c.x(0), -2), true);
        if (!path) return true;
        const auto node = lookup(c.proc, *path);
        if (!node) return fail(2);
        if (int64_t(c.x(1)) < 0) return fail(22);
        if (node->directory) return fail(21);
        if (!node->data_volume) return fail(30);
        if (node->immutable()) return fail(1);
        if (!(user_access(c.proc, *node) & 2)) return fail(13);
        if (node->fifo) return unsupported("truncate of a named pipe");
        prepare_file(*node);
        save_names_before_write(*node);
        if (!node->resize_bytes(c.x(1))) return unsupported("truncate: host could not detach a shared file view");
        node->mark_modified();
        post_vnode(*node, 0x08);
        return done();
    }
    if (syscall == 36) { // sync: starts the writes, and has no error to give
        flush_volume(nullptr, false);
        return done();
    }
    if (syscall == 95 || syscall == 408 || syscall == 187 || syscall == 201) {
        // fsync/fsync_nocancel: the in-memory data volume is always stable.
        // ftruncate: FWRITE required, negative length EINVAL, regular files only.
        auto it = descriptors_.find(int(c.x(0)));
        if (it == descriptors_.end()) return fail(9);
        auto& f = *it->second.file;
        if (f.shm && syscall == 201) {
            // vfs_syscalls.c ftruncate (negative length EINVAL), then
            // posix_shm.c pshm_truncate: once per object, without an FWRITE
            // check, page-rounded zero-filled memory.
            if (int64_t(c.x(1)) < 0) return fail(22);
            std::lock_guard shm_lock(f.shm->mutex);
            if (f.shm->allocated) return fail(22);
            const uint64_t total = GuestMemory::page_ceil(c.x(1));
            if (total) {
                f.shm->backing = GuestMemory::create_named_entry(total);
                if (!f.shm->backing) return fail(22); // mach_make_memory_entry_64 failure
            }
            f.shm->allocated = true;
            f.shm->length = total;
            return done();
        }
        if (!f.node) return fail(syscall == 201 ? 22 : 45);
        // fsync(2) on Darwin hands the data to the storage device but does not
        // make the device persist it; F_FULLFSYNC does (fcntl below). Writes
        // here reach the host file system, which keeps them when the runner or
        // the App stops; FlushFileBuffers is F_FULLFSYNC's. SQLite commits call
        // fsync many times at an App's first launch, each a few milliseconds
        // of disk flush while every file call of every task waited.
        if (syscall != 201) return flush_volume(f.node.get(), false) ? done() : fail(5); // EIO on host sync failure
        if (!(f.flags & 3)) return fail(22); // no FWRITE: EINVAL, not EBADF
        if (!f.node->data_volume) return fail(30);
        if (f.node->directory || f.node->fifo) return fail(22);
        if (int64_t(c.x(1)) < 0) return fail(22);
        const bool grown = c.x(1) > f.node->size();
        save_names_before_write(*f.node);
        if (!f.node->resize_bytes(c.x(1))) return unsupported("ftruncate: host could not detach a shared file view");
        f.node->mark_modified();
        if (grown) post_vnode(*f.node, 4); // ubc_setsize_ex: NOTE_EXTEND
        post_vnode(*f.node, 0x08); // vfs_syscalls.c::truncaterequest, va_data_size
        return done();
    }
    if (syscall == 9 || syscall == 471) {
        // xnu-10002.81.5 vfs_syscalls.c link/linkat -> linkat_internal.
        // link() follows a symlink source (AT_SYMLINK_FOLLOW); linkat takes
        // only that flag (EINVAL). The source must exist; a directory is
        // EPERM (no MNTK_DIR_HARDLINKS). The new name is looked up without
        // following; vnode_authorize(KAUTH_VNODE_LINKTARGET), part of
        // KAUTH_VNODE_WRITE_RIGHTS, gives EROFS on a read-only mount; an
        // existing name is EEXIST, different mounts EXDEV, then ADD_FILE on
        // the directory.
        const bool at = syscall == 471;
        const uint64_t flag = at ? c.x(4) : 0x40;
        if (flag & ~uint64_t(0x40)) return fail(22);
        auto from = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), (flag & 0x40) != 0);
        if (!from) return true;
        auto source = lookup(c.proc, *from);
        if (!source) return fail(2);
        if (source->directory) return fail(1);
        auto to = resolved(path_arg(c.x(at ? 3 : 1), at ? int(c.x(2)) : -2), false);
        if (!to) return true;
        auto dir = lookup(c.proc, parent_of(*to));
        if (!dir) return fail(2);
        if (!dir->directory) return fail(20);
        if (!source->data_volume) return fail(30);
        if (lookup(c.proc, *to)) return fail(17);
        if (source->device != dir->device) return fail(18);
        if (source->picked != dir->picked) return fail(18);
        if (source->picked) return fail(45);
        if (source->immutable()) return fail(1); // KAUTH_VNODE_LINKTARGET
        if (int e = writable_dir(dir)) return fail(e);
        // VNOP_LINK: the vnode gets another name with its identity (inode),
        // contents and attributes; st_nlink counts the names. LINK_MAX for
        // APFS is not in xnu; the count stops at the stat field's range.
        if (source->links == UINT16_MAX) return unsupported("link count above 65535");
        nodes_[*to] = source;
        namespace_paths_.insert(*to);
        inode_numbers_[*to] = source->inode;
        ++source->links;
        source->changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        dirty_names(*source);
        names_changed();
        post_vnode(*source, 0x10); // NOTE_LINK
        post_vnode(*dir, 2);       // NOTE_WRITE
        return done();
    }
    if (syscall == 10 || syscall == 137 || syscall == 472) {
        // unlink/unlinkat -> unlinkat_internal: no following of the last
        // component; AT_REMOVEDIR (0x80) removes an empty directory
        // (rmdir semantics), otherwise directories are EPERM; the parent
        // must be writable. Open descriptors keep the vnode.
        // xnu-10002.81.5 vfs_syscalls.c unlinkat: AT_REMOVEDIR_DATALESS (0x100)
        // is rmdir too, and no directory here is dataless; with
        // AT_SYMLINK_NOFOLLOW_ANY (0x800) any symlink fails; any other bit is
        // EINVAL. MobileSpotlightIndex passes O_NOFOLLOW_ANY (0x20000000).
        const bool at = syscall == 472;
        const uint64_t flag = at ? c.x(2) : syscall == 137 ? 0x80u : 0u;
        if (uint32_t(flag) & ~0x980u) return fail(22);
        const bool remove_directory = flag & 0x180;
        auto path = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), false, (flag & 0x800) != 0);
        if (!path) return true;
        auto node = lookup(c.proc, *path);
        if (!node) return fail(2);
        auto parent = lookup(c.proc, parent_of(*path));
        if (int e = writable_dir(parent, true)) return fail(e);
        if (node->immutable()) return fail(1);
        if (node->directory != remove_directory) return fail(node->directory ? 1 : 20);
        if (node->directory) {
            const auto prefix = *path + "/";
            for (auto it = nodes_.lower_bound(prefix); it != nodes_.end() && it->first.starts_with(prefix); ++it)
                return fail(66); // ENOTEMPTY
        }
        if (node->picked) {
            if (node->picked != parent->picked) return fail(16);
            if (int e = remove_picked(*node)) return fail(e);
        }
        namespace_paths_.erase(*path);
        nodes_.erase(*path);
        inode_numbers_.erase(*path);
        drop_name(node, *path);
        names_changed();
        post_vnode(*node, 0x11); // NOTE_DELETE | NOTE_LINK
        post_vnode(*parent, node->directory ? 0x12 : 2);
        return done();
    }
    if (syscall == 128 || syscall == 465 || syscall == 488) {
        // rename/renameat/renameatx_np -> renameat_internal: both names on
        // the data volume (EXDEV otherwise), writable parents, a file may
        // replace a file, a directory may replace an empty directory, a
        // directory cannot move inside itself (EINVAL). Children move with it.
        // renameatx_np (vfs_syscalls.c): flags RENAME_SECLUDE 1, RENAME_SWAP
        // 2, RENAME_EXCL 4, RENAME_NOFOLLOW_ANY 0x10; others, or SWAP with
        // EXCL, are EINVAL.
        const bool at = syscall != 128;
        const uint32_t flags = syscall == 488 ? uint32_t(c.x(4)) : 0;
        if ((flags & ~0x17u) || (flags & 6) == 6) return fail(22);
        // Secluded rename is a file-system operation (kpi_vfs.c VNOP_RENAMEX
        // with VFS_RENAME_SECLUDE); its APFS semantics are not in xnu.
        if (flags & 1) return unsupported("renameatx_np RENAME_SECLUDE");
        const bool swap = flags & 2, exclusive = flags & 4, nofollow_any = flags & 0x10;
        auto from = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), false, nofollow_any);
        if (!from) return true;
        auto to = resolved(path_arg(c.x(at ? 3 : 1), at ? int(c.x(2)) : -2), false, nofollow_any);
        if (!to) return true;
        auto source = lookup(c.proc, *from);
        if (!source) return fail(2);
        auto target = lookup(c.proc, *to);
        // renameat_internal after both lookups: a swap needs the target, an
        // exclusive rename fails on any existing one (this volume is case
        // sensitive, so _PC_CASE_SENSITIVE leaves no exception).
        if (swap && !target) return fail(2);
        if (exclusive && target) return fail(17);
        if (!source->data_volume) return fail(30);
        auto src_dir = lookup(c.proc, parent_of(*from));
        auto dst_dir = lookup(c.proc, parent_of(*to));
        // xnu-10002.81.5 vfs_syscalls.c renameat_internal: EXDEV across mounts.
        if (dst_dir && source->picked != dst_dir->picked) return fail(18);
        if (source->picked && swap) return fail(45);
        if (int e = writable_dir(src_dir, true)) return fail(e);
        if (int e = writable_dir(dst_dir, target != nullptr)) return fail(e == 30 ? 18 : e);
        if (source->immutable() || (target && target->immutable())) return fail(1); // KAUTH_VNODE_DELETE
        if (*from == *to) return done();
        if (to->starts_with(*from + "/")) return fail(22);
        // A name and what is below it, out of the table: nodes_ is in the
        // order of the names, so what is below has a range of its own (names
        // such as "a.b" stand between "a" and "a/"). An App has hundreds of
        // thousands of names, and every atomic write of a file is a rename.
        const auto take_tree = [&](const std::string& root, auto&& each) {
            if (auto it = nodes_.find(root); it != nodes_.end()) {
                each(it);
                nodes_.erase(it);
            }
            const auto prefix = root + "/";
            for (auto it = nodes_.lower_bound(prefix); it != nodes_.end() && it->first.starts_with(prefix);) {
                each(it);
                it = nodes_.erase(it);
            }
        };
        if (swap) {
            // The file system checks that neither name contains the other.
            if (from->starts_with(*to + "/")) return fail(22);
            if (!target->data_volume) return fail(18);
            if (source->directory != target->directory)
                return unsupported("renameatx_np RENAME_SWAP of a file with a directory");
            std::vector<std::pair<std::string, std::shared_ptr<Node>>> swapped;
            std::vector<std::pair<std::string, uint64_t>> inodes;
            const auto take = [&](const std::string& old_root, const std::string& new_root) {
                take_tree(old_root, [&](decltype(nodes_.begin()) it) {
                    const std::string name = new_root + it->first.substr(old_root.size());
                    swapped.emplace_back(name, it->second);
                    dirty_path(it->first);
                    dirty_path(name);
                    if (auto ino = inode_numbers_.find(it->first); ino != inode_numbers_.end()) {
                        inodes.emplace_back(name, ino->second);
                        inode_numbers_.erase(ino);
                    }
                    namespace_paths_.erase(it->first);
                });
            };
            take(*from, *to);
            take(*to, *from);
            for (auto& [name, number] : inodes) inode_numbers_[name] = number;
            for (auto& [name, node] : swapped) {
                node->path = name;
                namespace_paths_.insert(name);
                if (node->links > 1) dirty_names(*node);
                nodes_[name] = std::move(node);
            }
            names_changed();
            post_vnode(*src_dir, 2);
            if (src_dir != dst_dir) post_vnode(*dst_dir, 2);
            post_vnode(*source, 0x20);
            post_vnode(*target, 0x20);
            return done();
        }
        if (target) {
            if (source->directory && !target->directory) return fail(20);
            if (!source->directory && target->directory) return fail(21);
            if (target->directory)
                for (auto it = nodes_.lower_bound(*to + "/"); it != nodes_.end() && it->first.starts_with(*to + "/"); ++it)
                    return fail(66);
            // rename(2) of one name of a vnode onto another of the same
            // vnode does nothing (vfs_syscalls.c renameat_internal fvp == tvp).
            if (target == source) return done();
        }
        if (source->picked) {
            if (src_dir->picked != source->picked || (target && target->picked != source->picked)) return fail(16);
            if (int e = rename_picked(*source, *dst_dir, *to, target.get())) return fail(e);
        }
        if (target) {
            namespace_paths_.erase(*to);
            nodes_.erase(*to);
            inode_numbers_.erase(*to);
            drop_name(target, *to);
        }
        std::vector<std::pair<std::string, std::shared_ptr<Node>>> moved;
        take_tree(*from, [&](decltype(nodes_.begin()) it) {
            moved.emplace_back(*to + it->first.substr(from->size()), it->second);
            dirty_path(it->first);
            dirty_path(moved.back().first);
            if (auto ino = inode_numbers_.find(it->first); ino != inode_numbers_.end()) {
                inode_numbers_[moved.back().first] = ino->second; // vnode identity survives rename
                inode_numbers_.erase(ino);
            }
            namespace_paths_.erase(it->first);
        });
        for (auto& [name, node] : moved) {
            node->path = name;
            namespace_paths_.insert(name);
            if (node->links > 1) dirty_names(*node);
            nodes_[name] = std::move(node);
        }
        names_changed();
        const bool link_changed = source->directory && ((src_dir == dst_dir) == bool(target));
        post_vnode(*src_dir, link_changed ? 0x12 : 2);
        if (src_dir != dst_dir) post_vnode(*dst_dir, link_changed ? 0x12 : 2);
        if (target) post_vnode(*target, 1);
        post_vnode(*source, 0x20);
        return done();
    }
    if (syscall == 284) {
        // xnu-10002.81.5 bsd/vfs/vfs_syscalls.c access_extended, sys/unistd.h
        // accessx_descriptor: offset, flags, two pad words. The earliest
        // string bounds the array; validate it all before doing any lookup.
        struct DescriptorInput { uint32_t offset, flags, pad[2]; };
        const auto size = c.x(1);
        if (size > 16 * 1024) return fail(12); // ACCESSX_MAX_TABLESIZE
        if (size < sizeof(DescriptorInput) + 2) return fail(22);
        std::vector<char> input(size);
        if (!c.proc.mem.read(c.x(0), input.data(), size)) return fail(14);
        input.back() = 0;
        const auto descriptor = [&](size_t index) {
            DescriptorInput d;
            std::memcpy(&d, input.data() + index * sizeof d, sizeof d);
            return d;
        };
        const auto limit = (size - 2) / sizeof(DescriptorInput);
        size_t count = limit;
        for (size_t i = 0; i < count; ++i) {
            const auto offset = descriptor(i).offset;
            const auto j = offset / sizeof(DescriptorInput);
            if (j > limit || (j && j <= i) || offset >= size || (!j && !i)) return fail(22);
            if (j) count = std::min(count, j);
        }
        if (count > 100) return fail(12); // ACCESSX_MAX_DESCRIPTORS
        // kauth_cred_copy_real: not the supplied uid. Our access_bits and
        // namei use effective IDs, which must be identical for this path.
        if (c.proc.audit_token[3] != c.proc.euid() || c.proc.audit_token[4] != c.proc.egid())
            return unsupported("access_extended with differing real and effective credentials");
        std::vector<int32_t> errors(count);
        std::shared_ptr<Node> node;
        int error = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto d = descriptor(i);
            if (d.offset) {
                // namei(FOLLOW). A zero offset reuses the last lookup, not
                // its authorization result. Other lookup errors abort copyout.
                std::string name(input.data() + d.offset);
                if (name.size() >= 1024) return fail(63); // MAXPATHLEN
                error = name.empty() ? 2 : 0;
                if (!error) {
                    if (name.front() != '/') name = (c.thread.directory.empty() ? directory_ : c.thread.directory) + "/" + name;
                    if (auto path = resolve(c.proc, normalize(name), true, false, error)) {
                        node = lookup(c.proc, *path);
                        if (!node) error = 2;
                        else if (!node->directory && name.back() == '/') error = 20;
                    }
                }
            }
            if (error) {
                if (error != 2 && error != 13 && error != 1 && error != 20) return fail(error);
                errors[i] = error;
                continue;
            }
            // access1 / vfs_subr.c vnode_authorize_simple: extended flags
            // supersede the POSIX bits. READ_DATA, WRITE_DATA, EXECUTE,
            // APPEND_DATA and DELETE_CHILD reduce to the mode checks below.
            uint32_t mode = d.flags & 7;
            if (d.flags & 0x003ffe00u) {
                if (d.flags & ~0x6effu) return unsupported("access_extended actions " + std::to_string(d.flags));
                mode = (d.flags & 0x200 ? 4 : 0) | (d.flags & 0x6400 ? 2 : 0) | (d.flags & 0x800 ? 1 : 0);
            }
            // vnode_authorize_callback_int checks MNT_RDONLY before mode.
            if (!node->data_volume && !node->char_device && (mode & 2)) errors[i] = 30;
            else if (mode & ~user_access(c.proc, *node)) errors[i] = 13;
        }
        return c.proc.mem.write(c.x(2), errors.data(), count * sizeof(int32_t)) ? done() : fail(14);
    }
    if (syscall == 33 || syscall == 466) {
        // xnu-10002.81.5 bsd/vfs/vfs_syscalls.c access/faccessat_internal/
        // access1: resolve with real credentials, then check the requested
        // actions. vfs_subr.c vnode_authorize rejects writes on MNT_RDONLY.
        // This mount exposes mode 0444 for files and 0555 for directories.
        // faccessat (466): relative to dirfd; flags AT_EACCESS (0x10, the
        // effective ids, equal to the real ones for these jobs),
        // AT_SYMLINK_NOFOLLOW (0x20), AT_SYMLINK_NOFOLLOW_ANY (0x800); any
        // other bit is EINVAL (faccessat_internal).
        const bool at = syscall == 466;
        const uint64_t flag = at ? c.x(3) : 0;
        if (flag & ~uint64_t(0x10 | 0x20 | 0x800)) return fail(22);
        auto path = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), !(flag & 0x820), (flag & 0x800) != 0);
        if (!path) return true;
        auto node = lookup(c.proc, *path);
        if (!node) return fail(2);
        uint32_t mode = uint32_t(c.x(at ? 2 : 1));
        // sys/unistd.h _ACCESS_EXTENDED_MASK is bits 9..21. access1 only
        // interprets R_OK/W_OK/X_OK if none of those extended actions is set;
        // other bits (for example a caller passing mode 0700) are ignored.
        // Extended vnode authorization actions still need their own handling.
        if (mode & 0x003ffe00u) return unsupported("extended access actions " + std::to_string(mode));
        mode &= 7u;
        if (!node->data_volume && (mode & 2)) return fail(30); // EROFS
        if ((mode & 2) && !node->fifo && !node->socket && node->immutable(node->directory)) return fail(1);
        return (mode & ~user_access(c.proc, *node)) ? fail(13) : done(); // EACCES
    }
    if (syscall == 133 || syscall == 413 || syscall == 29 || syscall == 403 ||
        syscall == 98 || syscall == 409 || syscall == 447 || syscall == 448 || syscall == 104 || syscall == 105 || syscall == 118 ||
        syscall == 31 || syscall == 32 || syscall == 134 || syscall == 106 || syscall == 30 || syscall == 404) {
        // xnu-10002.81.5 uipc_syscalls.c connect_nocancel, getsockaddr[_s];
        // uipc_usrreq.c unp_connect: counted sun_path, namei, require VSOCK.
        const int fd = int(c.x(0));
        // uipc_syscalls.c::setsockopt checks a null nonempty value before file_socket.
        if (syscall == 105 && !c.x(3) && uint32_t(c.x(4))) return fail(14);
        const auto it = descriptors_.find(fd);
        if (it == descriptors_.end()) return fail(9);
        if (!it->second.file->socket) return fail(38); // ENOTSOCK
        auto& socket = *it->second.file->socket;
        const bool route = socket.domain == 17;
        const bool internet = socket.domain == 2 || socket.domain == 30;
        if (route && (syscall == 31 || syscall == 32)) {
            // uipc_syscalls.c getpeername/getsockname, raw_usrreq.c
            // raw_upeeraddr/raw_usockaddr: only rcb_faddr is set.
            const auto size = c.proc.mem.load<uint32_t>(c.x(2));
            if (!size) return fail(14);
            if (syscall == 32) return fail(22);
            const uint8_t peer[] = {2, 17}; // rtsock.c route_src
            if (*size && !c.proc.mem.write(c.x(1), peer, std::min<size_t>(*size, sizeof peer))) return fail(14);
            return c.proc.mem.store<uint32_t>(c.x(2), sizeof peer) ? done() : fail(14);
        }
        if (route && syscall != 105 && syscall != 118)
            return unsupported("PF_ROUTE socket syscall " + std::to_string(syscall));
        if (syscall == 106 || syscall == 30 || syscall == 404) {
            if (socket.type != 1) return fail(102); // solisten / accept_nocancel: EOPNOTSUPP
            if (socket.name && !socket.local) {
                if (syscall == 106) { // solisten, unp_listen
                    const int backlog = int32_t(c.x(1));
                    socket.update_owner(c.proc);
                    ensure_network(c.proc); // wakes the waiters, no more
                    socket.name->limit = backlog <= 0 || backlog > 128 ? 128 : backlog; // somaxconn
                    socket.name->buffer_bytes = socket.buffer_bytes;
                    if (!it->second.socket_token) it->second.socket_token = std::make_shared<uint8_t>(0);
                    return done();
                }
                int descriptor = 0;
                const int error = accept_local(c, it->second.file, accept_capacity, lock, descriptor);
                return error ? fail(error) : done(descriptor);
            }
            if (socket.local || syscall != 106 || socket.domain == 1) return fail(22); // not listening, or without a name
            if (internet) return fail(49); // tcp_usr_listen cannot bind without an interface
            return unsupported("AF_LOCAL listen and socket vnode creation");
        }
        if (syscall == 133 || syscall == 413) {
            if (socket.protocol == 58) { // icmp6_dgram_send looks at the message first
                const auto head = c.proc.mem.load<std::array<uint8_t, 2>>(c.x(1));
                if (c.x(2) >= 2 && !head) return fail(14);
                if (head && !((*head)[0] == 128 && !(*head)[1]) && !((*head)[0] == 139 && (*head)[1] <= 1)) return fail(1);
            }
            // No interface has a route: in_pcbconnect and in6_pcbladdr before anything is sent.
            return fail(socket.type == 1 ? 57 /* ENOTCONN */ : socket.domain == 30 ? 65 /* EHOSTUNREACH */ : 51 /* ENETUNREACH */);
        }
        if (syscall == 29 || syscall == 403) {
            if (socket.type == 1) return fail(57);
            // uipc_socket.c soreceive: nothing arrives without a network.
            if ((it->second.file->flags & 4) || (c.x(3) & 0x80 /* MSG_DONTWAIT */)) return fail(35);
            const auto file = it->second.file;
            const auto [seconds, micros] = socket.timeouts[1];
            int error = 0;
            wait_ready(c, [] { return 0; }, seconds || micros ? seconds * 1000000000 + micros * 1000 : -1, lock, error);
            return fail(error ? error : 35);
        }
        if (syscall == 134) {
            // xnu-10002.81.5 uipc_syscalls.c::shutdown resolves file_socket
            // first. uipc_socket.c::soshutdown checks SHUT_RD/WR/RDWR before
            // testing SS_ISCONNECTED | SS_ISCONNECTING | SS_ISDISCONNECTING.
            // No implemented connect path establishes any of these states.
            const int how = int32_t(c.x(1));
            return fail(how >= 0 && how <= 2 ? 57 /* ENOTCONN */ : 22 /* EINVAL */);
        }
        if (syscall == 31) return fail(57); // getpeername: SS_ISCONNECTED and SS_ISCONFIRMING are clear.
        if (syscall == 32) {
            // uipc_syscalls.c::getsockname, in_pcb.c::in_setsockaddr. No bind
            // succeeded: INADDR_ANY and port zero. Return untruncated length.
            const auto size = c.proc.mem.load<uint32_t>(c.x(2));
            if (!size) return fail(14);
            // For AF_LOCAL, uipc_usrreq.c::uipc_sockaddr duplicates
            // sun_noname (sizeof(sockaddr), AF_LOCAL, zero payload).
            const uint32_t bytes = socket.domain == 30 ? 28 : 16; // sockaddr_in6
            if (!socket.address.empty()) {
                const auto length = uint32_t(socket.address.size());
                if (*size && !c.proc.mem.write(c.x(1), socket.address.data(), std::min(*size, length))) return fail(14);
                return c.proc.mem.store<uint32_t>(c.x(2), length) ? done() : fail(14);
            }
            const uint8_t name[28]{uint8_t(bytes), uint8_t(socket.domain)};
            if (*size && !c.proc.mem.write(c.x(1), name, std::min(*size, bytes))) return fail(14);
            return c.proc.mem.store<uint32_t>(c.x(2), bytes) ? done() : fail(14);
        }
        if (syscall == 105 || syscall == 118) {
            // xnu-10002.81.5 sys/socket.h, sys/socketvar.h, netinet/tcp_var.h;
            // uipc_socket.c::sosetoptlock/sogetoptlock and tcp_usrreq.c::tcp_ctloutput.
            const bool set = syscall == 105;
            const int level = int(c.x(1)), name = int(c.x(2));
            if (level == 58 && socket.protocol == 58) { // icmp6_dgram_ctloutput: ICMP6_FILTER alone
                if (name != 18) return fail(1);
                auto& filter = socket.icmp6_filter;
                if (set) {
                    const auto bytes = uint32_t(c.x(4));
                    if (bytes && bytes != sizeof filter) return fail(40);
                    if (!bytes) return filter.fill(UINT32_MAX), done();
                    return c.proc.mem.read(c.x(3), filter.data(), sizeof filter) ? done() : fail(14);
                }
                const auto size = c.proc.mem.load<uint32_t>(c.x(4));
                if (!size) return fail(14);
                const auto count = std::min<uint32_t>(*size, sizeof filter);
                if (count && !c.proc.mem.write(c.x(3), filter.data(), count)) return fail(14);
                return c.proc.mem.store<uint32_t>(c.x(4), count) ? done() : fail(14);
            }
            if (internet)
                if (const auto result = interface_option_call(c, socket, nullptr, set)) {
                    if (*result >= 0) return *result ? fail(*result) : done();
                    return unsupported(std::string(set ? "setsockopt" : "getsockopt") + " internet level/name " +
                                       std::to_string(level) + "/" + std::to_string(name));
                }
            // sosetoptlock keeps these as bits of so_options for every kind of socket. The time
            // stamps concern Internet datagrams alone (ip_savecontrol).
            const bool bit = level == 0xffff && (name == 1 || name == 4 || name == 8 || name == 0x10 ||
                                                  name == 0x20 || name == 0x40 || name == 0x100 || name == 0x200 ||
                                                  name == 0x400 || name == 0x800 || name == 0x2000 || name == 0x4000 ||
                                                  name == 0x8000 || name == 0x40000);
            // sogetoptlock: a local socket hands its data to the peer at once, so nothing waits to be sent.
            const bool waiting = level == 0xffff && (name == 0x1020 || name == 0x1024) && !set; // SO_NREAD, SO_NWRITE
            const bool hint = level == 0xffff && hint_socket_option(level, name) && !(socket.protocol == 6 && name <= 0x1004);
            const bool fast_open = socket.protocol == 6 && level == 6 && name == 0x105; // TCP_FASTOPEN
            const bool no_sigpipe = level == 0xffff && name == 0x1022;
            const bool no_delay = internet && socket.type == 1 && level == 6 && name == 1;
            const bool type = level == 0xffff && name == 0x1008;
            const bool error = level == 0xffff && name == 0x1007;
            const bool defunct_ok = level == 0xffff && name == 0x1100;
            const bool is_defunct = level == 0xffff && name == 0x1101;
            // netinet/in.h and ip_output.c::ip_ctloutput. TOS and TTL use
            // the unsigned eight-bit PCB fields. OPTBIT2 yields a boolean.
            const bool ipv4 = socket.domain == 2 && level == 0 && (name == 3 || name == 4 || name == 28);
            // sosetoptlock/sogetoptlock: options with their own structure or range.
            const bool timeout = level == 0xffff && (name == 0x1005 || name == 0x1006);
            const bool linger = level == 0xffff && (name == 0x80 || name == 0x1080);
            if (timeout || linger) {
                const int which = name == 0x1006;
                const uint32_t bytes = timeout ? 16 : 8;
                std::array<int64_t, 2> value{};
                if (timeout) value = socket.timeouts[which];
                else {
                    auto linger_value = socket.linger;
                    if (socket.control && name == 0x1080) linger_value[1] /= 100;
                    std::memcpy(value.data(), linger_value.data(), 8);
                }
                if (!set) {
                    uint32_t count = 0;
                    if (c.x(3)) {
                        const auto capacity = c.proc.mem.load<uint32_t>(c.x(4));
                        if (!capacity) return fail(14);
                        count = std::min(*capacity, bytes);
                    }
                    if (count && !c.proc.mem.write(c.x(3), value.data(), count)) return fail(14);
                    return c.proc.mem.store<uint32_t>(c.x(4), count) ? done() : fail(14);
                }
                if (uint32_t(c.x(4)) < bytes) return fail(22);
                if (!c.proc.mem.read(c.x(3), value.data(), bytes)) return fail(14);
                if (timeout) {
                    value[1] = int32_t(value[1]); // tv_usec, then padding
                    if (value[0] < 0 || value[1] < 0 || value[1] >= 1000000) return fail(33); // EDOM
                    socket.timeouts[which] = value;
                } else {
                    std::memcpy(socket.linger.data(), value.data(), 8);
                    if (socket.control) {
                        // uipc_socket.c sosetoptlock SO_LINGER / SO_LINGER_SEC, hz=100.
                        socket.linger[0] = socket.linger[0] != 0;
                        socket.linger[1] = int16_t(int64_t(socket.linger[1]) * (name == 0x1080 ? 100 : 1));
                        socket.options = socket.linger[0] ? socket.options | 0x80u : socket.options & ~0x80u;
                    }
                }
                return done();
            }
            const bool buffer = level == 0xffff && (name == 0x1001 || name == 0x1002);
            // uipc_socket.c sosetoptlock, sogetoptlock and uipc_socket2.c
            // sbreserve. Never mutate guest state after a rejected change.
            if (socket.protocol == 6 && level == 0xffff && name >= 0x1001 && name <= 0x1004) {
                const size_t side = name == 0x1002 || name == 0x1004;
                auto& high = socket.buffer_bytes[side];
                auto& low = socket.tcp_low[side];
                if (!set) {
                    const auto size = c.x(3) ? c.proc.mem.load<uint32_t>(c.x(4)) : std::optional<uint32_t>(0);
                    if (!size) return fail(14);
                    const uint32_t n = std::min(*size, 4u);
                    const auto value = buffer ? high : low;
                    if (n && !c.proc.mem.write(c.x(3), &value, n)) return fail(14);
                    return c.proc.mem.store<uint32_t>(c.x(4), n) ? done() : fail(14);
                }
                if (uint32_t(c.x(4)) < 4) return fail(22);
                const auto input = c.proc.mem.load<int32_t>(c.x(3));
                if (!input) return fail(14);
                if (*input < 1) return fail(22);
                if (buffer) {
                    if (*input > socket_abi::max_reservation) return fail(55);
                    if (socket.host) {
                        auto bytes = *input;
                        const int error = socket.host->option(true, level, name, bytes);
                        if (error < 0) return unsupported("TCP buffer reservation");
                        if (error) return fail(error);
                    }
                    high = *input;
                    socket.tcp_user_size[side] = true;
                    low = std::min(low, high);
                } else {
                    low = std::min(*input, high);
                }
                if (socket.host && side == 1) socket.host->tcp_read_limits(low, high);
                if (socket.host && side == 0) socket.host->usual_send_low(low == std::min(2048, high));
                if (socket.host) network_->wake(); // sorwakeup / sowwakeup
                return done();
            }
            // netinet/tcp.h keepalive timing, netinet6/in6.h IPV6_UNICAST_HOPS,
            // IPV6_V6ONLY, IPV6_RECVPKTINFO, IPV6_RECVTCLASS, IPV6_TCLASS and IPV6_DONTFRAG.
            const bool keepalive = (internet && socket.type == 1 && level == 6 && (name == 0x10 || name == 0x101 || name == 0x102)) ||
                (socket.domain == 30 && level == 41 && (name == 4 || name == 27 || name == 61 || name == 35 || name == 36 || name == 62));
            if (buffer || keepalive) {
                int32_t& kept = buffer ? socket.buffer_bytes[name == 0x1002] : socket.other_options[{level, name}];
                if (set) {
                    if (uint32_t(c.x(4)) < sizeof kept) return fail(22);
                    const auto value = c.proc.mem.load<int32_t>(c.x(3));
                    if (!value) return fail(14);
                    if (buffer ? *value < 1 : *value < 0) return fail(22);
                    if (buffer && (socket.protocol == 17 || socket.domain == 1)) {
                        if (*value > socket_abi::max_reservation) return fail(55); // sbreserve
                        socket.tcp_user_size[name == 0x1002] = true; // SB_USRSIZE
                    }
                    if (buffer && socket.control) {
                        if (*value > socket_abi::max_reservation) return fail(55); // sbreserve
                        const int side = name == 0x1002;
                        socket.control->user_size[side] = true;
                        socket.control->low[side] = std::min(socket.control->low[side], uint32_t(*value));
                    }
                    kept = buffer ? std::min(*value, 8 << 20) : *value; // uipc_socket2.c sb_max
                    return done();
                }
            }
            uint32_t size = 0;
            if (!set && c.x(3)) {
                const auto capacity = c.proc.mem.load<uint32_t>(c.x(4));
                if (!capacity) return fail(14);
                size = std::min<uint32_t>(*capacity, sizeof(int32_t));
            }
            if (!(bit || no_sigpipe || no_delay || ipv4 || defunct_ok || buffer || keepalive || waiting || hint || fast_open ||
                  (!set && (type || error || is_defunct)))) {
                if (const int missing = missing_socket_option(set, socket.domain, socket.protocol, level, name); missing >= 0) return fail(missing);
                return unsupported(std::string(set ? "setsockopt" : "getsockopt") + (route ? " PF_ROUTE" : internet ? " internet" : " AF_LOCAL") + " level/name " +
                                   std::to_string(level) + "/" + std::to_string(name));
            }
            if (fast_open && !set) return fail(45); // tcp_ctloutput: only a listening socket, and this one is not
            if (set) {
                if (uint32_t(c.x(4)) < sizeof(int32_t)) return fail(22);
                const auto value = c.proc.mem.load<int32_t>(c.x(3));
                if (!value) return fail(14);
                if (fast_open) return fail(22);
                if (hint) {
                    if (name == 0x1116 && (*value < 0 || *value > 8)) return fail(22); // sotc_by_netservicetype
                    socket.other_options[{level, name}] = *value;
                }
                // uipc_socket.c::sosetoptlock SO_DEFUNCTOK: only a superuser
                // may clear eligibility. New sockets have never been defuncted.
                if (defunct_ok) {
                    if (!*value && c.proc.audit_token[1] != 0) return fail(1);
                    socket.defunct_ok = *value != 0;
                }
                if (ipv4) {
                    if (name != 28 && *value > UINT8_MAX) return fail(22);
                    if (name == 3) socket.tos = uint8_t(*value);
                    if (name == 4) socket.ttl = uint8_t(*value);
                    if (name == 28) socket.dont_fragment = *value != 0;
                }
                if (bit) socket.options = *value ? (socket.options | name) : (socket.options & ~name);
                if (no_delay) socket.no_delay = *value != 0;
                if (no_sigpipe) socket.no_sigpipe = *value != 0;
                return done();
            }
            // sooptcopyout truncates the value and reports the bytes copied.
            int32_t value = 0;
            if (bit) value = socket.options & name;
            if (waiting && name == 0x1020 && socket.local) value = int32_t(socket.local->next_size());
            if (hint) value = socket.other_options[{level, name}];
            if (buffer) value = socket.buffer_bytes[name == 0x1002];
            if (keepalive) value = socket.other_options[{level, name}];
            if (no_delay && socket.no_delay) value = 4; // TF_NODELAY
            if (no_sigpipe && socket.no_sigpipe) value = 1; // SOF_NOSIGPIPE
            if (type) value = socket.type;
            if (error && socket.local) value = socket.local->take_error();
            if (defunct_ok) value = socket.defunct_ok;
            if (ipv4) {
                if (name == 3) value = socket.tos;
                if (name == 4) value = socket.ttl;
                if (name == 28) value = socket.dont_fragment;
            }
            if (size && !c.proc.mem.write(c.x(3), &value, size)) return fail(14);
            return c.proc.mem.store<uint32_t>(c.x(4), size) ? done() : fail(14);
        }
        if (syscall == 104 && !c.x(1)) return fail(39); // bind: EDESTADDRREQ
        const auto length = uint32_t(c.x(2));
        if (length > 255) return fail(63); // SOCK_MAXADDRLEN
        if (length < 2 || (!c.x(1) && length <= 128)) return fail(22);
        uint8_t address[256]{};
        if (!c.proc.mem.read(c.x(1), address, length)) return fail(14);
        if (internet) {
            // getsockaddr[_s] translates AF_UNSPEC on a full sockaddr_in.
            // tcp_usr_bind/tcp_usr_connect_common reject multicast/broadcast,
            // then tcp_connect binds an ephemeral port. With no configured
            // IPv4 interface, in_pcb.c::in_pcbbind sees an empty in_ifaddrhead.
            if (socket.domain == 30) {
                if (address[1] && address[1] != 30) return fail(47);
                if (length < 28) return fail(22);
                if (socket.type == 2 && syscall != 104) return fail(65);
                return fail(address[8] == 0xff ? 47 : 49); // multicast, then no IPv6 interface address
            }
            if (!address[1] && length == 16) address[1] = 2;
            if (address[1] != 0 && address[1] != 2) return fail(47);
            if (address[1] == 2 && ((address[4] & 0xf0) == 0xe0 ||
                (address[4] == 255 && address[5] == 255 && address[6] == 255 && address[7] == 255))) return fail(47);
            if (socket.type == 2 && syscall != 104) return fail(51); // udp_connect: no route
            return fail(49); // EADDRNOTAVAIL, socket remains unbound
        }
        if (address[1] != 0 && address[1] != 1) return fail(47); // EAFNOSUPPORT
        if (length == 2) return fail(22);
        std::string path(reinterpret_cast<char*>(address + 2));
        if (syscall == 104) {
            if (socket.type != 1) return unsupported("bind of an AF_LOCAL datagram socket");
            address[0] = uint8_t(length);
            std::shared_ptr<Node> parent;
            if (const int error = bind_local_name(c, socket, {address, address + length}, std::move(path), parent)) return fail(error);
            post_vnode(*parent, 2); // NOTE_WRITE
            return done();
        }
        if (path.empty()) return fail(2);
        if (socket.name && socket.name->limit) return fail(102); // soconnectlock: SO_ACCEPTCONN
        if ((path == "/var/run/mDNSResponder" || path == "/private/var/run/mDNSResponder")) {
            if (socket.type != 1) return fail(41);
            if (c.proc.exiting) return fail(4); // EINTR during proc_exit
            ensure_network(c.proc);
            if (!dns_) dns_ = std::make_unique<DnsService>([this] { network_->wake(); },
                [&process = c.proc](const std::string& reason) {
                    process.record_fault({"mDNSResponder: " + reason, 0, 0}); process.request_exit(134);
                }, [](const std::shared_ptr<void>& right) {
                    auto file = std::static_pointer_cast<OpenFile>(right);
                    return file->socket ? file->socket->local : nullptr;
                }, [&process = c.proc](const std::string& type) {
                    // 21D61 mDNSResponder 0x1000fb5d4: only an App made with the iOS 14 SDK or later has to name its types.
                    if (!process.bundle || process.executable_sdk < 14u << 16) return true;
                    const auto plain = [](std::string s) {
                        if (!s.empty() && s.back() == '.') s.pop_back();
                        for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch += 32;
                        return s;
                    };
                    PlistStringArrays arrays;
                    if (const auto info = process.bundle->read("Info.plist")) read_info_plist(*info, &arrays);
                    const auto& types = arrays["NSBonjourServices"];
                    return std::any_of(types.begin(), types.end(), [&](const std::string& s) { return plain(s) == plain(type); });
                }, c.proc.opts.network, c.proc.opts.local_network, c.proc.opts.trace_network);
            socket.local = dns_->connect();
            socket.local->capacity(true, socket.buffer_bytes[0]);
            socket.local->capacity(false, socket.buffer_bytes[1]);
            // unp_connect: sonewconn gives the daemon an accepted socket and
            // unpcb that copy the listener's unp_addr. launchd binds the
            // listener (com.apple.mDNSResponder.plist SockPathName) with a
            // whole sockaddr_un (launchd-842 launchctl.c do_unix_socket:
            // bind(..., sizeof sun)), so getsockaddr makes sun_len 106.
            socket.peer_socket_object = namespace_->next_socket_object++;
            socket.peer_pcb_object = namespace_->next_socket_object++;
            socket.peer_address.assign(106, 0);
            socket.peer_address[0] = 106;
            socket.peer_address[1] = 1;
            std::memcpy(socket.peer_address.data() + 2, "/var/run/mDNSResponder", 22);
            it->second.socket_token = std::make_shared<uint8_t>(0);
            return done();
        }
        const int error = connect_local_name(c, it->second, std::move(path));
        if (error < 0) return unsupported("connect to an AF_LOCAL socket of another task, or of a datagram socket");
        return error ? fail(error) : done();
    }
    if (vector_write) {
        // xnu-10002.81.5 kern_guarded.c guarded_writev_np copies the id
        // before sys_generic.c writev_uio copies the array. preparefilewrite
        // checks the explicit guard before FWRITE, an ordinary guard after it.
        const bool guarded = syscall == 487;
        std::optional<uint64_t> guard;
        if (guarded && !(guard = c.proc.mem.load<uint64_t>(c.x(1)))) return fail(14);
        const auto count = uint32_t(c.x(guarded ? 3 : 2));
        if (!count || count > 1024) return fail(22);
        std::vector<GuestIoVec> vectors(count);
        if (!c.proc.mem.read(c.x(guarded ? 2 : 1), vectors.data(), count * sizeof(GuestIoVec))) return fail(14);
        const int fd = int(c.x(0));
        if (guarded) {
            if (int error = guard_error(fd, *guard)) return fail(error);
        }
        auto it = descriptors_.find(fd);
        if (it == descriptors_.end() || !(it->second.file->flags & 3)) return fail(9);
        if (!guarded && (it->second.guard_flags & 16)) return guard_fault(c, FdGuard::Write, fd);
        size_t total = 0;
        for (const auto& v : vectors) {
            if (v.size > INT64_MAX - total) return fail(22);
            total += v.size;
        }
        if (it->second.file->socket) return socket_write(*it->second.file->socket, vectors, total);
        auto file = it->second.file;
        if (file->pipe) {
            size_t transferred = 0;
            const int error = pipe_io(c, *file, true, 0, total, transferred, lock, vectors);
            if (error == 32) return broken_pipe(c, lock);
            return error ? fail(error) : done(transferred);
        }
        if (file->semaphore || file->shm || file->queue) return fail(6); // fo_no_write
        if (!file->node) return unsupported("writev to a non-vnode device");
        auto& node = *file->node;
        if (node.char_device) return write_device(node.char_device, vectors);
        if (node.directory) return fail(21);
        if (!node.data_volume) return fail(9);
        const size_t start = (file->flags & 8) ? node.size() : file->offset;
        size_t offset = start;
        if (offset > INT64_MAX - total) return fail(27); // EFBIG
        const uint64_t before = node.size();
        std::array<uint8_t, 16384> bytes;
        save_names_before_write(node);
        for (auto [address, remaining] : vectors) {
            while (remaining) {
                size_t n = std::min<size_t>(remaining, bytes.size());
                if (!c.proc.mem.read(address, bytes.data(), n)) return fail(14);
                node.write_bytes(offset, bytes.data(), n);
                if (offset == start) {
                    node.mark_modified();
                    dirty_path(node.path);
                }
                file->offset = offset += n;
                address += n;
                remaining -= n;
            }
        }
        // The filesystem grows the file through ubc_subr.c ubc_setsize_ex,
        // which posts NOTE_EXTEND by itself; kpi_vfs.c::VNOP_WRITE then
        // posts NOTE_WRITE. Two hints: a note sees the ones it asked for.
        if (node.size() > before) post_vnode(node, 4);
        if (total) post_vnode(node, 2);
        // vn_write submits the entire uio as one synchronous VNOP_WRITE.
        if (total && (file->flags & vnode_sync_flags) && !flush_volume(&node, true)) return fail(5);
        return done(total);
    }
    if (scalar_write) {
        // xnu-10002.81.5 bsd/kern/sys_generic.c write_internal checks
        // nbyte before looking up the fileproc for write / write_nocancel.
        const bool guarded = syscall == 485 || syscall == 486;
        std::optional<uint64_t> guard;
        if (guarded && !(guard = c.proc.mem.load<uint64_t>(c.x(1)))) return fail(14);
        const uint64_t count = c.x(guarded ? 3 : 2);
        if (count > INT32_MAX) return fail(22);
        const int fd = int(c.x(0));
        // sys_generic.c pwrite_nocancel rejects -1 before write_internal.
        // guarded_pwrite_np calls write_internal directly, even for -1.
        if (!guarded && (syscall == 154 || syscall == 415) && c.x(3) == UINT64_MAX) return fail(22);
        if (guarded) {
            if (int error = guard_error(fd, *guard)) return fail(error);
        }
        auto it = descriptors_.find(fd);
        if (it == descriptors_.end() || !(it->second.file->flags & 3)) return fail(9);
        if (!guarded && (it->second.guard_flags & 16)) return guard_fault(c, FdGuard::Write, fd);
        const bool positional = syscall == 154 || syscall == 415 || syscall == 486;
        const auto& opened = *it->second.file;
        if (positional && (!opened.node || opened.pipe)) return fail(29); // valid_for_random_access
        const std::array range{GuestIoVec{c.x(guarded ? 2 : 1), count}};
        if (opened.socket) return socket_write(*opened.socket, range, count);
        if (opened.node && opened.node->char_device) return write_device(opened.node->char_device, range);
        if (opened.pipe) {
            auto file = it->second.file;
            size_t transferred = 0;
            const int error = pipe_io(c, *file, true, c.x(guarded ? 2 : 1), count, transferred, lock);
            if (error == 32) return broken_pipe(c, lock);
            return error ? fail(error) : done(transferred);
        }
        if (opened.queue || opened.semaphore || opened.shm) return fail(6); // fo_no_write
        if (opened.node && opened.node->data_volume) {
            auto& f = *it->second.file;
            auto& node = *f.node;
            if (node.directory) return fail(21);
            uint64_t offset = positional ? c.x(guarded ? 4 : 3) : (f.flags & 0x8) ? node.size() : f.offset;
            if (int64_t(offset) < 0) return fail(22);
            if (!count) return done();
            std::vector<uint8_t> data(count);
            if (!c.proc.mem.read(c.x(guarded ? 2 : 1), data.data(), count)) return fail(14);
            const bool extended = offset + count > node.size();
            save_names_before_write(node);
            node.write_bytes(offset, data.data(), count);
            node.mark_modified();
            // ubc_setsize_ex posts NOTE_EXTEND when the file grew, then
            // kpi_vfs.c::VNOP_WRITE posts NOTE_WRITE (and dirties the path).
            if (extended) post_vnode(node, 4);
            post_vnode(node, 2);
            if (!positional) f.offset = offset + count;
            // xnu-10002.81.5 vfs_vnops.c::vn_write keeps IO_SYNC even for
            // FOF_OFFSET (only IO_APPEND is cleared). Commit the vnode's
            // payload and metadata before returning, also for O_DSYNC.
            if ((f.flags & vnode_sync_flags) && !flush_volume(&node, true)) return fail(5); // EIO
            return done(count);
        }
        return fail(9); // read-only mount vnode: no FWRITE
    }
    if (syscall == 54) {
        const int fd = int(c.x(0));
        if (!descriptors_.contains(fd)) return fail(9);
        // sys_generic.c ioctl(): FIONCLEX and FIOCLEX change FP_CLOEXEC of
        // any descriptor before fo_ioctl; clearing it on a guarded one raises
        // kGUARD_EXC_NOCLOEXEC as F_SETFD does.
        if (c.x(1) == 0x20006601 || c.x(1) == 0x20006602) {
            auto& descriptor = descriptors_.at(fd);
            if (c.x(1) == 0x20006602 && descriptor.guard_flags) return guard_fault(c, FdGuard::NoCloexec, fd);
            descriptor.fd_flags = c.x(1) == 0x20006601 ? descriptor.fd_flags | 1u : descriptor.fd_flags & ~1u;
            return done();
        }
        if (descriptors_.contains(fd) && descriptors_.at(fd).file->node && descriptors_.at(fd).file->node->char_device) {
            // random_ioctl accepts nonblocking/asynchronous flags only.
            if (c.x(1) != 0x8004667e && c.x(1) != 0x8004667d) return fail(19);
            auto value = c.proc.mem.load<int32_t>(c.x(2)); if (!value) return fail(14);
            const uint32_t bit = c.x(1) == 0x8004667e ? 4 : 0x40;
            auto& flags = descriptors_.at(fd).file->flags;
            flags = *value ? flags | bit : flags & ~bit;
            return done();
        }
        if (descriptors_.contains(fd) && (descriptors_.at(fd).file->semaphore || descriptors_.at(fd).file->shm ||
                                          descriptors_.at(fd).file->necp))
            return fail(25); // fo_no_ioctl
        if (descriptors_.contains(fd) && descriptors_.at(fd).file->pipe) {
            // xnu-10002.81.5 sys/filio.h, sys_pipe.c::pipe_ioctl.
            auto& file = *descriptors_.at(fd).file;
            if (c.x(1) == 0x4004667f) { // FIONREAD on this endpoint's buffer
                const int32_t available = file.flags & 3 ? 0 : int32_t(file.pipe->used);
                return c.proc.mem.store<int32_t>(c.x(2), available) ? done() : fail(14);
            }
            if (c.x(1) == 0x8004667e) { // FIONBIO
                const auto value = c.proc.mem.load<int32_t>(c.x(2));
                if (!value) return fail(14);
                file.flags = *value ? file.flags | 4u : file.flags & ~4u;
                file.pipe->changed.notify_all();
                return done();
            }
            return fail(25); // ENOTTY
        }
        if (descriptors_.at(fd).file->socket &&
            (c.x(1) == 0xc0206911 || c.x(1) == 0xc0206933 || c.x(1) == 0xc02069a0 ||
             c.x(1) == 0xc02069cc || c.x(1) == 0xc020699d || c.x(1) == 0xc02069ad)) {
            // xnu-10002.81.5 sys/sockio.h SIOCGIFFLAGS / SIOCGIFMTU,
            // net/if.c ifioctl_ifreq, ifunit_extract. net/if.h: only the
            // short flags or int MTU in the ifreq union is replaced.
            // net/if_private.h: SIOCGIFEXPENSIVE writes a u_int32_t boolean.
            const bool mtu = c.x(1) == 0xc0206933, cost = c.x(1) == 0xc02069a0;
            const bool constrained = c.x(1) == 0xc02069cc;
            const bool delegate = c.x(1) == 0xc020699d;
            const bool functional = c.x(1) == 0xc02069ad;
            struct Ifreq { char name[16]; union { uint16_t flags; uint32_t mtu, expensive, constrained, delegated, type; uint8_t bytes[16]; }; };
            static_assert(sizeof(Ifreq) == 32);
            auto req = c.proc.mem.load<Ifreq>(c.x(2));
            if (!req) return fail(14);
            req->name[15] = 0;
            if (c.proc.opts.trace_network) std::fprintf(stderr, "[network] %s fd=%d name=%s\n",
                                                       functional ? "SIOCGIFFUNCTIONALTYPE" : delegate ? "SIOCGIFDELEGATE" :
                                                       constrained ? "SIOCGIFCONSTRAINED" : cost ? "SIOCGIFEXPENSIVE" :
                                                       mtu ? "SIOCGIFMTU" : "SIOCGIFFLAGS", fd, req->name);
            std::string name(req->name);
            const size_t start = name.find_last_not_of("0123456789") + 1;
            if (!start || start == name.size()) return fail(6); // ENXIO
            unsigned unit = 0;
            for (size_t i = start; i < name.size(); ++i) {
                unit = unit * 10 + (name[i] - '0');
                if (unit > 1000000) return fail(6);
            }
            name = name.substr(0, start) + std::to_string(unit);
            lock.unlock();
            for (const auto& iface : attached_interfaces(c.proc.opts.network)) if (iface.name == name) {
                if (functional) {
                    // net/if.c if_functional_type(ifp,FALSE), net/if.h
                    // ifru_functional_type (no delegated interface lookup).
                    req->type = iface.functional_type;
                } else if (delegate) {
                    // net/if.c SIOCGIFDELEGATE, if_private.h ifru_delegated:
                    // no dlil delegation links between the projected ifnets.
                    req->delegated = 0;
                } else if (constrained) {
                    // if.c SIOCGIFCONSTRAINED reads only IFXF_CONSTRAINED.
                    // No privileged SIOCSIFCONSTRAINED writer in this guest
                    // domain: its virtual ifnets retain the initial clear bit.
                    // This is Save Data Mode, independent of metering.
                    req->constrained = 0;
                } else if (cost) {
                    const auto expensive = network_interface_expensive(iface);
                    if (!expensive) return unsupported("SIOCGIFEXPENSIVE unavailable for " + name);
                    req->expensive = *expensive;
                } else if (mtu) req->mtu = iface.mtu;
                else req->flags = uint16_t(iface.flags);
                return c.proc.mem.store(c.x(2), *req) ? done() : fail(14);
            }
            return fail(6);
        }
        if (descriptors_.at(fd).file->socket && c.x(1) == 0xc00c6924) {
            // xnu-10002.81.5 sys/sockio.h SIOCGIFCONF64, net/if.h packed
            // ifconf64 {int len; user64_addr_t buf;}, net/if.c ifioctl_ifconf.
            const auto len = c.proc.mem.load<int32_t>(c.x(2));
            const auto buf = c.proc.mem.load<uint64_t>(c.x(2) + 4);
            if (!len || !buf) return fail(14);
            lock.unlock();
            std::vector<uint8_t> rows;
            // Same device namespace as NET_RT_IFLIST: lo0 alone offline.
            try { rows = network_ifconf(size_t(*len), c.proc.opts.network); }
            catch (const std::exception& e) { c.fault(e.what(), c.pc()-4, 0); return true; }
            if (!rows.empty() && !c.proc.mem.write(*buf, rows.data(), rows.size())) return fail(14);
            if (!c.proc.mem.store<int32_t>(c.x(2), int32_t(rows.size())) ||
                !c.proc.mem.store<uint64_t>(c.x(2) + 4, *buf)) return fail(14);
            return done();
        }
        if (descriptors_.contains(fd) && descriptors_.at(fd).file->socket && c.x(1) == 0x8004667e) {
            // sys/filio.h FIONBIO; sys_generic.c::ioctl and sys_socket.c::soo_ioctl.
            const auto value = c.proc.mem.load<int32_t>(c.x(2));
            if (!value) return fail(14);
            auto& flags = descriptors_.at(fd).file->flags;
            flags = *value ? flags | 4u : flags & ~4u;
            return done();
        }
        if (auto& open = *descriptors_.at(fd).file; open.socket) {
            // sys_generic.c ioctl and sys_socket.c soioctl.
            auto& socket = *open.socket;
            const uint32_t command = uint32_t(c.x(1)), size = command >> 16 & 0x1fff;
            std::vector<uint8_t> data(std::max(size, 8u));
            if ((command & 0x80000000u) && size && !c.proc.mem.read(c.x(2), data.data(), size)) return fail(14);
            int32_t value = 0;
            std::memcpy(&value, data.data(), 4);
            switch (command) {
            case 0x8004667d: // FIOASYNC
                open.flags = value ? open.flags | 0x40u : open.flags & ~0x40u;
                return done();
            case 0x8004667c: case 0x80047308: // FIOSETOWN, SIOCSPGRP
                socket.process_group = value;
                return done();
            case 0x4004667b: case 0x40047309: // FIOGETOWN, SIOCGPGRP
                return c.proc.mem.store<int32_t>(c.x(2), socket.process_group) ? done() : fail(14);
            case 0x4004667f: case 0x40047307: // FIONREAD, SIOCATMARK: nothing is queued
                return c.proc.mem.store<int32_t>(c.x(2), 0) ? done() : fail(14);
            case 0x80047380: return fail(102); // SIOCSETOT, deprecated: EOPNOTSUPP
            }
            const int domain = socket.domain;
            lock.unlock();
            data.resize(size);
            int error = interface_ioctl(command, domain, data, c.proc.opts.network);
            if (error < 0) error = other_socket_ioctl(command, domain);
            if (error < 0) return unsupported("socket ioctl command " + std::to_string(command));
            if (error) return fail(error);
            return c.proc.mem.write(c.x(2), data.data(), data.size()) ? done() : fail(14);
        }
        if (!descriptors_.at(fd).file->node) {
            // kern_event.c: fo_ioctl of a kqueue is fo_no_ioctl.
            if (descriptors_.at(fd).file->queue) return fail(25);
            return unsupported("ioctl command " + std::to_string(c.x(1)));
        }
        if (const auto it = descriptors_.find(fd); it != descriptors_.end() && it->second.file->node &&
            !it->second.file->node->char_device && !it->second.file->node->symlink &&
            (c.x(1) == 0x8004667e || c.x(1) == 0x8004667d)) {
            // xnu-10002.81.5 sys_generic.c ioctl updates FNONBLOCK/FASYNC;
            // vfs_vnops.c vn_ioctl accepts both for VREG and VDIR without
            // posting SIGIO. The state belongs to the shared fileglob.
            const auto value = c.proc.mem.load<int32_t>(c.x(2));
            if (!value) return fail(14);
            const uint32_t bit = c.x(1) == 0x8004667e ? 4u : 0x40u;
            auto& flags = it->second.file->flags;
            flags = *value ? flags | bit : flags & ~bit;
            return done();
        }
        // vfs_vnops.c vn_ioctl: for VREG and VDIR FIONREAD is what is left of
        // the file, everything else ENOTTY (FIODTYPE and the terminal
        // commands too: the files here are regular files and directories, and
        // captured stdout and stderr are pipes).
        if (c.x(1) == 0x4004667f) {
            const auto& open = *descriptors_.at(fd).file;
            const int64_t left = int64_t(open.node->size()) - int64_t(open.offset);
            return c.proc.mem.store<int32_t>(c.x(2), int32_t(std::clamp<int64_t>(left, 0, INT32_MAX))) ? done() : fail(14);
        }
        return fail(25);
    }

    if (syscall == 197) {
        // xnu-10002.81.5 bsd/kern/kern_mman.c mmap(): rounding, offset
        // alignment, FREAD/FWRITE max protection and MAP_FIXED replacement.
        // Private mappings have their own bytes; shared read-only mappings
        // refer to immutable vnodes, so copying preserves their visible data.
        const uint64_t addr = c.x(0), length = c.x(1), offset = c.x(5);
        const uint32_t flags = mmap_flags;
        uint32_t prot = uint32_t(c.x(2));
        constexpr uint32_t shared = 1, priv = 2, fixed = 0x10, unix03 = 0x40000;
        // xnu-10002.81.5 bsd/sys/mman.h and kern_mman.c::mmap: media
        // resilience is invalid with ANON/JIT/TPRO and ignored with SHARED.
        // A successful page-in from our immutable vnode provides its actual
        // bytes in either mode. vm_fault.c::vm_fault only enters recovery on
        // VM_FAULT_MEMORY_ERROR. Unsupported pager cases still stop below.
        constexpr uint32_t resilient_media = 0x4000, tpro = 0x80000;
        constexpr uint32_t resilient_codesign = 0x2000;
        if ((flags & jit) && (!(flags & anon) || (flags & (fixed | shared | resilient_codesign | resilient_media | tpro))))
            return fail(22);
        if ((flags & (resilient_media | resilient_codesign)) && (flags & (anon | jit | tpro))) return fail(22);
        // kern_mman.c::mmap: a code-signing resilient mapping cannot be
        // executable (nor writable when shared); map_file_retry then limits
        // maxprot to prot. Its faults bypass page signature validation
        // (vm_map.c vme_resilient_codesign -> cs_bypass); pages that can
        // never be executable are not validated by this runner either.
        if ((flags & resilient_codesign) && (prot & ((flags & priv) ? kProtExec : kProtWrite | kProtExec)))
            return fail(1);
        // kern_mman.c lists MAP_RENAME, MAP_NORESERVE, MAP_NOEXTEND and
        // MAP_HASSEMAPHORE among the valid flags and does nothing with them.
        // MAP_RESERVED0080 is accepted there too, and MAP_TRANSLATED_ALLOW_EXECUTE is for
        // translated processes alone.
        constexpr uint32_t ignored = 0x20 | 0x40 | 0x80 | 0x100 | 0x200;
        // xnu-10002.81.5 bsd/sys/mman.h and vm_fault.c::vm_fault_enqueue_page:
        // anonymous (internal) pages explicitly clear no_cache before queueing.
        // External pages have a different page-cache policy.
        constexpr uint32_t nocache = 0x400;
        // For a file it lets the pages go first when memory is short; Windows decides that here.
        constexpr uint32_t known = shared | priv | fixed | anon | unix03 | resilient_media | resilient_codesign | ignored | nocache | jit;
        if (flags & (tpro | 0x20000)) return unsupported("mmap flags " + std::to_string(flags));
        if (flags & ~known) return fail(22); // processes linked with the SDK of fall 2020 or later
        prot &= 7; // VM_PROT_ALL
        if (prot & (kProtWrite | kProtExec)) prot |= kProtRead;
        if ((flags & unix03) && (!(flags & (shared | priv)) || !length || (offset & 16383))) return fail(22);
        if ((flags & shared) && (flags & priv)) return fail(22);
        if (int64_t(offset) < 0 || offset > UINT64_MAX - length || offset + length > UINT64_MAX - 16383) return fail(22);
        const uint64_t pageoff = offset & 16383;
        const uint64_t file_start = offset - pageoff;
        if (length > GuestMemory::kAddressLimit - pageoff) return fail(12);
        uint64_t size = GuestMemory::page_ceil(length + pageoff);
        if (flags & jit) {
            // kern_mman.c: this host has no separate code-signing monitor;
            // mac_proc_check_map_anon denial is translated to EINVAL.
            if (!c.proc.jit_entitled || c.proc.invalid_code_pages) return fail(22);
            const uint32_t fd = uint32_t(c.x(4));
            uint8_t alias = 0;
            if (fd != UINT32_MAX) {
                // kern_mman.c: an anonymous fd encodes VM flags including the alias.
                constexpr uint32_t alias_mask = 0xff000000, extra_flags = 0x70000 | 0x2 | 0x4;
                if (fd & ~(alias_mask | extra_flags)) return fail(22);
                if (fd & extra_flags) return unsupported("MAP_JIT anonymous VM flags " + std::to_string(fd));
                alias = uint8_t(fd >> 24);
            }
            if (!size) return done(addr);
            uint64_t mapped = 0;
            const int error = c.proc.mem.map_jit(size, layout::kMainImage, c.proc.map_limit(), int(prot), alias, mapped);
            return error ? fail(error) : done(mapped);
        }
        std::shared_ptr<Node> node;
        bool private_view = false;
        uint32_t maxprot = 7;
        if (!(flags & anon)) {
            const auto fd = descriptors_.find(int(c.x(4)));
            if (fd == descriptors_.end()) return fail(9);
            if (const auto shm = fd->second.file->shm) {
                // posix_shm.c pshm_mmap with kern_mman.c's rounded size and
                // page-aligned object offset: shared only, no write without
                // FWRITE, inside the length set by ftruncate.
                if (!size) return done(addr);
                if (!(flags & shared)) return fail(22);
                int max_shm = kProtRead | kProtWrite; // VM_PROT_DEFAULT
                if ((fd->second.file->flags & 3) == 0) {
                    if (prot & kProtWrite) return fail(1);
                    max_shm &= ~kProtWrite;
                }
                std::shared_ptr<MemoryEntryBacking> backing;
                {
                    std::lock_guard shm_lock(shm->mutex);
                    if (!shm->allocated || size > shm->length || file_start > shm->length - size || !shm->backing)
                        return fail(22);
                    backing = shm->backing;
                }
                if (flags & fixed) return unsupported("mmap of POSIX shared memory at a fixed address");
                if (prot & ~max_shm) return fail(13); // vm_map_enter_mem_object: KERN_PROTECTION_FAILURE
                uint64_t target = std::max(addr, layout::kMmapBase);
                std::string why;
                const int kr = c.proc.mem.map_memory_entry(target, size, backing, file_start, int(prot), max_shm, false, why,
                                                           true, false, 0, c.proc.map_limit());
                if (!why.empty()) return unsupported("mmap of POSIX shared memory: " + why);
                if (kr == 1 || kr == 3) return fail(12); // KERN_INVALID_ADDRESS, KERN_NO_SPACE
                if (kr == 2) return fail(13);            // KERN_PROTECTION_FAILURE
                if (kr) return fail(22);
                return done(target + pageoff);
            }
            node = fd->second.file->node;
            if (node && node->char_device) return fail(19); // random_cdevsw eno_mmap
            if (!node || node->directory || node->fifo) return fail(22); // kern_mman.c: DTYPE_SOCKET
            // xnu-10002.81.5 kern_mman.c::mmap grants FREAD for reads and
            // requires FWRITE for shared writes. Private writable copies
            // do not require FWRITE.
            const auto access = fd->second.file->flags & 3;
            maxprot = kProtExec | (access != 1 ? kProtRead : 0);
            if (!(flags & shared) || (node->data_volume && access != 0)) maxprot |= kProtWrite;
            if (prot & ~maxprot) return fail(13);
            if (flags & resilient_codesign) maxprot &= prot; // kern_mman.c map_file_retry
            // Registration alone does not validate pages (ubc_subr.c cs_validate_page).
            for (const auto& [base, sig] : node->signatures)
                if (!sig.detached_directory.empty() && file_start < base + sig.end_offset && base < file_start + size)
                    return unsupported("mmap detached signature page validation");
            // kern_mman.c mmap -> vm_map_enter_mem_object(copy=TRUE).
            // While read-only, a private mapping can fault against the
            // vnode itself. Do not materialize zeroes for pages past EOF.
            const auto end = GuestMemory::page_ceil(node->size());
            if (file_start > end || size > end - file_start) {
                private_view = node->data_volume && (flags & priv) && prot == kProtRead &&
                               !(flags & resilient_media) && node->signatures.empty();
                if (!private_view && !(node->data_volume && (flags & shared)))
                    return unsupported("mmap writable private or read-only volume beyond-EOF pager " + node->path);
            }
        }
        // MAP_ANON|MAP_SHARED: kern_mman.c mmap gives a fresh zero-filled
        // anonymous object and only changes the inheritance to
        // VM_INHERIT_SHARE, which matters across fork(); this runner
        // has no fork, so within the task it is ordinary anonymous memory.
        if (!size) return done(addr); // legacy non-UNIX03 zero-length mmap
        uint64_t start;
        const bool file_view = private_view || (node && node->data_volume && (flags & shared));
        const auto tag = node ? "mmap:" + node->path : "mmap:anonymous";
        const int initial_prot = node ? kProtRead | kProtWrite : int(prot);
        // kern_cs.c cs_invalid_page: admitting a tainted page affects the
        // process, not the fact that a vnode has an attached CodeDirectory.
        bool tainted = false;
        std::array<uint8_t, 20> image_id{};
        uint64_t image_offset = 0;
        if (node) for (const auto& [slice, sig] : node->signatures) {
            // Copy while holding the vnode lock. A universal file can
            // have several independently signed slices.
            // end_offset includes padding past the actual hashed bytes.
            if (prot == (kProtRead | kProtExec) && slice <= file_start && file_start - slice < sig.code_limit &&
                size <= sig.code_limit - (file_start - slice) && sig.mismatches.empty() && sig.detached_directory.empty()) {
                image_id = sig.history_id;
                image_offset = file_start - slice;
            }
            for (const auto& range : sig.mismatches) {
                const uint64_t first = slice + uint64_t(range.first_page) * range.page_size;
                const uint64_t end = first + uint64_t(range.count) * range.page_size;
                if (first < file_start + size && end > file_start) tainted = true;
            }
        }
        // The rest is the task's VM map, which has its own lock (vm_map_enter
        // takes the map lock, not a vnode or file-table lock). Anonymous memory
        // and the bytes of a read-only volume need nothing else here, so the
        // other threads use the file system meanwhile: malloc maps its large
        // allocations this way. A data-volume file is read under the lock.
        const bool immutable_source = !node || (node->mapped_bytes && !node->storage && !node->data_volume &&
                                                 node->shared_pages.empty());
        const bool track = node && image_id != std::array<uint8_t, 20>{} && !tainted && !node->data_volume &&
                           c.proc.foreground_application && !c.proc.opts.host_cache.empty() && bundle_ &&
                           below_path(node->path, mounted_root_);
        if (!file_view && immutable_source && lock.owns_lock()) lock.unlock();
        // MapMutex advances once per exclusive unlock. Count our own map,
        // optional successful defer, and protect. Any other writer (even
        // another mmap of this same path and address) cancels prediction.
        uint64_t expected = track ? c.proc.mem.map_version() + 2 : 0;
        // vm_fault pages in from the vnode when a page is first touched. The bytes of a read-only volume never change: a
        // large mapping takes each page from them then, not all of them now (dyld maps a whole framework of hundreds of
        // MiB, the App uses little). The pages of a read-only mapping would each be a view of its own besides: 100 MiB of
        // them keep the lock of the task's map for a tenth of a second.
        constexpr uint64_t kDeferredCopy = uint64_t{1} << 20;
        const bool deferrable = node && size >= kDeferredCopy && file_start < node->size() && node->mapped_bytes &&
                                !node->storage && node->shared_pages.empty() && !node->data_volume;
        const auto file_bytes = [&] { return std::shared_ptr<const uint8_t>(node, node->mapped_bytes); };
        bool deferred = false;
        int vm_error = 3; // KERN_NO_SPACE (mach/kern_return.h)
        // The lowest free range from a hint, below an end.
        const auto allocate = [&](uint64_t hint, uint64_t end = UINT64_MAX) -> std::optional<uint64_t> {
            vm_error = 3;
            const uint64_t limit = std::min({end, c.proc.map_limit(), file_view ? GuestMemory::kFileViewEnd : UINT64_MAX});
            // Check before rounding/searching, including UINT64_MAX hints.
            if (hint >= limit || size > limit - hint) return {};
            if (deferrable) {
                const auto free = c.proc.mem.find_free(size, hint);
                if (free && *free < limit && size <= limit - *free &&
                    c.proc.mem.map_file_copy(*free, size, initial_prot, tag, maxprot, file_bytes(), file_start, node->size())) {
                    deferred = true;
                    ++expected; // find_free
                    return free;
                }
            }
            if (!file_view)
                return c.proc.mem.map_anywhere(size, hint, GuestMemory::kPage, limit,
                                              initial_prot, tag, maxprot, 0, false, false, &vm_error);
            const auto free = c.proc.mem.find_free(size, hint);
            if (!free || *free >= limit || size > limit - *free) return {};
            return free;
        };
        // XNU 10002.81.5 kern_mman.c map_anon_retry/map_file_retry: only
        // KERN_NO_SPACE with a nonzero, non-fixed hint retries once from the
        // bottom of the map. Keep this in BSD mmap; Mach map calls must still
        // return KERN_NO_SPACE for the same high hint. Without a hint the
        // search starts at the bottom, 4 GiB in arm64's app map. What is left
        // below the shared region (one submap entry without holes) is used
        // here last. File views only prefer their part of the map.
        const auto search = [&] {
            auto free = allocate(std::max(addr, file_view ? GuestMemory::kFileViewBase : layout::kMmapBase));
            if (!free && vm_error == 3 && (addr || file_view)) free = allocate(layout::kMmapBase);
            if (!free && vm_error == 3) free = allocate(layout::kMainImage, GuestMemory::kCacheBase);
            return free;
        };
        if (flags & fixed) {
            if (addr < pageoff || ((addr - pageoff) & 16383) || addr - pageoff >= GuestMemory::kAddressLimit ||
                size > GuestMemory::kAddressLimit - (addr - pageoff)) return fail(22);
            start = addr - pageoff;
        } else {
            const auto free = search();
            if (!free) return fail(12);
            start = *free;
        }
        // kern_mman.c mmap -> vm_map_enter, limited by vm_map_max(map).
        if (start >= c.proc.map_limit() || size > c.proc.map_limit() - start) return fail(12);
        if (file_view) {
            // The 21D61 vnode pager maps a common memory object at file_start.
            // File I/O and every guest alias use the same host-backed pages.
            if (!GuestMemory::accepts_file_view(start, size))
                return unsupported("mmap shared data file outside host file-view area");
            std::vector<std::shared_ptr<FilePage>> pages;
            try {
                pages.reserve(size / GuestMemory::kPage);
                for (uint64_t off = file_start; off < file_start + size; off += GuestMemory::kPage) {
                    auto it = node->shared_pages.find(off);
                    if (it == node->shared_pages.end()) {
                        auto page = std::make_shared<FilePage>();
                        if (off < node->size())
                            node->read_bytes(off, page->data(), std::min(GuestMemory::kPage, node->size() - off));
                        it = node->shared_pages.emplace(off, std::move(page)).first;
                    }
                    pages.push_back(it->second);
                }
                if (!node->eof) node->eof = std::make_shared<std::atomic<uint64_t>>(node->size());
            } catch (const std::bad_alloc&) { return fail(12); }
            // Anonymous mmap and Mach allocations do not take this lock: one
            // of them can take the free range found above before it is mapped.
            // Look for another then, as vm_map_enter would have found it.
            bool mapped = c.proc.mem.map_file_pages(start, pages, prot, maxprot, "mmap:" + node->path, node->eof, file_start,
                                                    (flags & fixed) != 0, private_view); // VM_FLAGS_OVERWRITE
            for (int retry = 0; !mapped && !(flags & fixed) && retry < 16; ++retry) {
                const auto free = search();
                if (!free) return fail(12);
                start = *free;
                mapped = c.proc.mem.map_file_pages(start, pages, prot, maxprot, "mmap:" + node->path, node->eof, file_start, false, private_view);
            }
            if (!mapped) return fail(12);
            if (!private_view && node->picked && (maxprot & kProtWrite)) node->picked_write_mapping = true;
            if (volume_) {
                std::erase_if(mapped_files_, [](const auto& weak) { return weak.expired(); });
                if (std::none_of(mapped_files_.begin(), mapped_files_.end(), [&](const auto& weak) {
                    return weak.lock() == node;
                })) mapped_files_.push_back(node);
            }
            return done(start + pageoff);
        }
        if ((flags & fixed) && !c.proc.mem.map(start, size, initial_prot, tag, true, maxprot)) return fail(12);
        if (!deferred && deferrable && c.proc.mem.defer_file_copy(start, size, file_bytes(), file_start, node->size())) {
            deferred = true;
            ++expected;
        }
        if (node && !deferred && file_start < node->size())
            node->read_bytes(file_start, c.proc.mem.ptr(start), std::min(size, node->size() - file_start));
        if (node && !c.proc.mem.protect(start, size, prot)) return fail(12);
        if (tainted) c.proc.invalid_code_pages = true;
        if (track) try {
            auto stable = c.proc.mem.lock_map_version(expected);
            if (stable) {
                c.proc.translations.track_image(start, size, image_id, image_offset,
                    [&mem = c.proc.mem, tag](uint64_t pc, uint32_t* words, size_t count) {
                        return mem.fetch_image_instructions(pc, words, count, tag);
                    });
            }
        } catch (const std::bad_alloc&) {} // the optional callback may copy a long path
        // Only after the VM operation and all its permission checks. The
        // bundle owns the read-only host view, including during teardown.
        if (node && immutable_source && prot == (kProtRead | kProtExec) &&
            !c.proc.opts.host_cache.empty() && bundle_ && below_path(node->path, mounted_root_) &&
            file_start < node->mapped_size && size <= node->mapped_size - file_start) {
            c.proc.translations.mapped_image(start, size,
                std::shared_ptr<const uint8_t>(bundle_, node->mapped_bytes + file_start),
                [&mem = c.proc.mem](uint64_t pc, uint32_t* words, size_t count) {
                    return mem.fetch_instructions(pc, words, count);
                });
        }
        return done(start + ((flags & anon) ? 0 : pageoff));
    }

    if (syscall == 191 || syscall == 192) {
        // xnu-10002.81.5 vfs_syscalls.c::pathconf follows the path, then
        // vfs_vnops.c::vn_pathconf answers 13 to 25 itself and leaves the rest
        // to VNOP_PATHCONF: apfs.kext of 21D61, 0x31d9000 of its kernelcache.
        const int name = int(c.x(1));
        std::shared_ptr<Node> node;
        if (syscall == 191) {
            const auto path = resolved(path_arg(c.x(0), -2), true);
            if (!path) return true;
            node = lookup(c.proc, *path);
            if (!node) return fail(2);
        } else {
            const auto it = descriptors_.find(int(c.x(0)));
            if (it == descriptors_.end()) return fail(9);
            const auto& file = *it->second.file;
            node = file.node;
            if (!node) return name == 6 && (file.pipe || file.socket) ? done(Pipe::atomic_write) : fail(22);
        }
        // fifo_vnops.c fifo_pathconf knows three names.
        if (node->fifo && (name < 13 || name > 25) && name != 1 && name != 6 && name != 7) return fail(22);
        switch (name) {
        case 1: return done(32767);                                  // _PC_LINK_MAX
        case 4: case 10: return done(255);                           // _PC_NAME_MAX, _PC_NAME_CHARS_MAX
        case 5: return done(1024);                                   // _PC_PATH_MAX
        case 6: return done(512);                                    // _PC_PIPE_BUF
        case 7: case 8: return done(200112);                         // _PC_CHOWN_RESTRICTED, _PC_NO_TRUNC
        case 11: case 12: case 13: case 15: case 16: case 17: return done(1); // case, ACLs, symbolic links, AIO
        case 18: case 26: return done(56);                           // _PC_FILESIZEBITS, _PC_XATTR_SIZE_BITS
        case 14: case 19: case 25: return done(0);
        case 20: case 22: case 23: case 27: return done(4096);       // _PC_MIN_HOLE_SIZE: the block of the volume
        case 21: return done(65536);
        case 24: return done(255);
        default: return fail(22);
        }
    }

    if (syscall == 165) {
        // xnu-10002.81.5 vfs_syscalls.c::quotactl resolves the mount first.
        // kpi_vfs.c::VFS_QUOTACTL returns ENOTSUP when there is no quota
        // provider. Q_QUOTASTAT and Q_GETQUOTA copy out only on success.
        auto path = resolved(path_arg(c.x(0), -2), true);
        if (!path) return true;
        if (!lookup(c.proc, *path)) return fail(2);
        switch (uint32_t(c.x(1)) >> 8) {
        case 0x700: case 0x300: return fail(45);
        default: return unsupported("quotactl command " + std::to_string(c.x(1)));
        }
    }
    // xnu-10002.81.5 vfs_subr.c::vnode_authattr, vnode_authorize and the
    // POSIX fallback for WRITE_ATTRIBUTES. The guest data volume has no ACLs
    // or immutable files. Nonowners may set the current time with write access.
    auto timestamp_error = [&](const Node& node, bool current_time_allowed) {
        const auto euid = c.proc.audit_token[1], egid = c.proc.audit_token[2];
        const bool owner = euid == 0 || node.uid == euid;
        if (!owner && !current_time_allowed) return 13; // EACCES in vnode_authattr
        if (!node.data_volume) return 30; // EROFS in vnode_authorize
        if (node.immutable()) return 1;
        if (!owner && !(node.posix_mode() & (node.gid == egid ? 0020 : 0002))) return 13;
        return 0;
    };
    auto timestamps_changed = [&](Node& node, bool explicit_birth = false, bool any_time = true) {
        // 21D61 APFS 0xfffffff02a1e95ac..95bc: when creation time is not
        // explicitly supplied, bound it by mtime using an unsigned comparison
        // of the stored nanoseconds. Unsigned arithmetic preserves negative
        // timestamps' two's-complement representation without signed overflow.
        if (any_time && !explicit_birth) {
            const auto birth = node.birth_time.value_or(node.stat_time());
            const auto modified = node.modification_time.value_or(node.stat_time());
            const auto encoded = [](const std::array<int64_t, 2>& t) {
                return uint64_t(t[0]) * 1000000000u + uint64_t(t[1]);
            };
            if (encoded(modified) < encoded(birth)) node.birth_time = modified;
        }
        node.changed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        post_vnode(node, 0x08); // kpi_vfs.c::VNOP_SETATTR, NOTE_ATTRIB
        return done();
    };
    if (syscall == 138 || syscall == 139) {
        // xnu-10002.81.5 vfs_syscalls.c::{utimes,futimes,getutimes,setutimes}.
        // Path lookup precedes copyin for utimes; fd lookup follows it for futimes.
        std::shared_ptr<Node> node;
        if (syscall == 138) {
            auto path = resolved(path_arg(c.x(0), -2), true);
            if (!path) return true;
            node = lookup(c.proc, *path);
            if (!node) return fail(2);
        }
        struct Timeval { int64_t seconds; int32_t micros; int32_t padding; };
        static_assert(sizeof(Timeval) == 16); // bsd/sys/_types/_user64_timeval.h
        std::array<Timeval, 2> times;
        const bool use_now = c.x(1) == 0;
        if (use_now) {
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            times.fill({us / 1000000, int32_t(us % 1000000), 0});
        } else if (!c.proc.mem.read(c.x(1), times.data(), sizeof times)) return fail(14);
        if (syscall == 139) {
            const auto fd = int(c.x(0));
            auto it = descriptors_.find(fd);
            if (it == descriptors_.end()) return fail(9);
            node = it->second.file->node;
            if (!node) return fail(22); // file_vnode_withvid: non-vnode fd
        }
        if (int error = timestamp_error(*node, use_now))
            return fail(!use_now && error == 13 ? 1 : error); // setutimes maps explicit EACCES to EPERM
        // getutimes at 0xfffffff027fc4f58 sign-extends tv_usec and multiplies
        // in 64 bits. It does not reject a rounded Foundation value of 1000000.
        node->access_time = apfs_file_time(times[0].seconds, int64_t(times[0].micros) * 1000);
        node->modification_time = apfs_file_time(times[1].seconds, int64_t(times[1].micros) * 1000);
        return timestamps_changed(*node);
    }
    if (syscall == 221 || syscall == 229 || syscall == 524) {
        // xnu-10002.81.5 bsd/vfs/vfs_attrlist.c::setattrlist resolves the
        // vnode before setattrlist_internal copies in and validates attrlist.
        const auto arg = [&](int i) { return c.x(i + (syscall == 524)); }; // setattrlistat has a directory first
        const auto options = arg(4);
        std::shared_ptr<Node> node;
        if (syscall == 229) {
            const auto it = descriptors_.find(int(arg(0)));
            if (it == descriptors_.end()) return fail(9);
            node = it->second.file->node;
            if (!node) return fail(22);
        } else {
            const auto path = resolved(path_arg(arg(0), syscall == 524 ? int(c.x(0)) : -2), !(options & 0x801), options & 0x800);
            if (!path) return true;
            node = lookup(c.proc, *path);
            if (!node) return fail(2);
        }
        std::array<uint32_t, 6> attrs;
        if (!c.proc.mem.read(arg(1), attrs.data(), sizeof attrs)) return fail(14);
        // bsd/sys/attr.h: bitmapcount, followed by common, volume, directory,
        // file and fork bitmaps. The upper half of the first word is reserved.
        if ((attrs[0] & 0xffff) != 5) return fail(22);
        constexpr uint32_t volume_info = 0x80000000, create_time = 0x200;
        const auto common = attrs[1], volume = attrs[2];
        if (volume) {
            if ((volume & ~0x80002000u) || (common & ~0x6700u) || attrs[4] || attrs[5])
                return fail(22);
        } else if ((common & ~0x51c7ff00u) || attrs[3] || (attrs[4] & ~0x20u) || attrs[5]) {
            return fail(22);
        }
        if (!common && !(volume & ~volume_info) && !attrs[3] && !attrs[4] && !attrs[5])
            return done();
        // ATTR_MAX_BUFFER; copyin covers the whole payload, including trailing
        // bytes, before ATTR_UNPACK_TIME checks the fixed field length.
        if (arg(3) > 8192) return fail(12);
        std::vector<uint8_t> payload(static_cast<size_t>(arg(3)));
        if (!payload.empty() && !c.proc.mem.read(arg(2), payload.data(), payload.size())) return fail(14);
        constexpr uint32_t times = 0x1600, owner = 0x8000, group = 0x10000, access = 0x20000; // CRTIME, MODTIME, ACCTIME
        constexpr uint32_t protection = 0x40000000; // ATTR_CMN_DATA_PROTECT_FLAGS
        constexpr uint32_t file_flags = 0x40000, finder = 0x4000;
        // CHGTIME is advisory and ignored. These mounts keep no backup or added
        // time either: VNOP_SETATTR leaves those unsupported, and the call succeeds.
        constexpr uint32_t dropped = 0x800 | 0x2000 | 0x10000000;
        if (common && !(common & ~(times | owner | group | access | protection | file_flags | finder | dropped)) && !volume && !attrs[3] && !attrs[4] && !attrs[5]) {
            // The fields are in the order of their bits.
            size_t at = 0;
            const auto take = [&](auto& value) {
                if (payload.size() - at < sizeof value) return false;
                std::memcpy(&value, &payload[at], sizeof value);
                at += sizeof value;
                return true;
            };
            std::array<std::optional<std::array<int64_t, 2>>, 3> found; // user64_timespec
            for (const uint32_t bit : {0x200u, 0x400u, 0x800u, 0x1000u, 0x2000u})
                if (common & bit) {
                    std::array<int64_t, 2> time;
                    if (!take(time)) return fail(22);
                    if (!(bit & dropped)) found[bit == create_time ? 0 : bit == 0x400 ? 1 : 2] = apfs_file_time(time[0], time[1]);
                }
            std::array<uint8_t, 32> finder_info{};
            if ((common & finder) && !take(finder_info)) return fail(22);
            uint32_t new_flags = node->flags;
            std::array<int64_t, 2> added;
            uint32_t uid = node->uid, gid = node->gid, mode = node->posix_mode();
            uint32_t protection_class = 0;
            if (((common & owner) && !take(uid)) || ((common & group) && !take(gid)) || ((common & access) && !take(mode)) ||
                ((common & file_flags) && !take(new_flags)) || ((common & 0x10000000) && !take(added)) ||
                ((common & protection) && !take(protection_class))) return fail(22);
            new_flags &= ~0xc0000000u; // SF_SYNTHETIC
            const bool flags_change = new_flags != node->flags;
            const uint32_t locked = node->flags;
            if (flags_change) node->flags = 0; // KAUTH_VNODE_NOIMMUTABLE for the whole request
            const auto refused = [&]() -> int {
                if (common & times)
                    if (int error = timestamp_error(*node, options & 0x400)) return error; // FSOPT_UTIMES_NULL
                if (common & (owner | group | access | file_flags)) {
                    if (!node->data_volume) return 30;
                    if ((node->uid != c.proc.euid() && c.proc.euid() != 0) || uid != node->uid || gid != node->gid) return 1;
                    if ((mode & 07777) != node->mode && node->immutable()) return 1;
                }
                if (common & finder) { // KAUTH_VNODE_WRITE_EXTATTRIBUTES
                    if (!node->data_volume) return 30;
                    if (node->immutable(true)) return 1;
                    if (!(access_bits(c.proc, *node) & 2)) return 13;
                }
                return 0;
            }();
            node->flags = locked;
            if (refused) return fail(refused);
            if (flags_change)
                if (int error = flags_error(*node, new_flags)) return fail(error);
            if (common & access) node->mode = mode & 07777;
            if (common & file_flags) node->flags = stored_flags(*node, new_flags);
            if (common & finder) {
                if (std::all_of(finder_info.begin(), finder_info.end(), [](uint8_t b) { return b == 0; }))
                    node->xattrs.erase("com.apple.FinderInfo");
                else node->xattrs.insert_or_assign("com.apple.FinderInfo", std::vector<uint8_t>(finder_info.begin(), finder_info.end()));
            }
            if (found[0]) node->birth_time = found[0];
            if (found[1]) node->modification_time = found[1];
            if (found[2]) node->access_time = found[2];
            // vnode_setattr refuses a read-only mount. These mounts have no
            // file protection: VNOP_SETATTR leaves va_dataprotect_class
            // unsupported, vnode_setattr_fallback handles only ACLs, and
            // setattrlist succeeds (getattrlist and F_GETPROTECTIONCLASS
            // still report no class).
            if (!(common & ~(protection | dropped))) return node->data_volume ? done() : fail(30);
            return timestamps_changed(*node, found[0].has_value(), common & times);
        }
        std::ostringstream detail;
        detail << "setattrlist " << node->path << std::hex << " common=0x" << attrs[1]
               << " vol=0x" << attrs[2] << " dir=0x" << attrs[3] << " file=0x" << attrs[4]
               << " fork=0x" << attrs[5] << " options=0x" << options;
        return unsupported(detail.str());
    }
    if (syscall == 220 || syscall == 228 || syscall == 476) {
        // xnu-10002.81.5 vfs_attrlist.c getvolattrlist(): if a requested
        // filesystem attribute is unavailable and ATTR_CMN_RETURNED_ATTRS
        // was not requested, return EINVAL before packing any output.
        // Our process-local ipa-rofs has no persistent volume UUID. It must
        // not claim APFS/persistent object IDs or manufacture a volume UUID.
        const auto arg = [&](int i) { return c.x(i + (syscall == 476)); }; // getattrlistat has a directory first
        std::shared_ptr<Node> node;
        if (syscall == 228) {
            // vfs_attrlist.c fgetattrlist obtains and retains the open vnode
            // before copying the request. A rename/unlink cannot retarget it.
            auto it = descriptors_.find(int(arg(0)));
            if (it == descriptors_.end()) return fail(9);
            node = it->second.file->node;
            if (!node) return fail(22); // fp_get_ftype(DTYPE_VNODE, EINVAL)
        }
        uint32_t attrs[6]; // attr.h attrlist: uint16 bitmapcount/reserved + 5 bitmaps
        if (!c.proc.mem.read(arg(1), attrs, sizeof attrs)) return fail(14);
        if ((attrs[0] & 0xffff) != 5) return fail(22);
        if (!node) {
            // FSOPT_NOFOLLOW 1, FSOPT_NOFOLLOW_ANY 0x800
            const auto path = resolved(path_arg(arg(0), syscall == 476 ? int(c.x(0)) : -2), (arg(4) & 0x801) == 0, arg(4) & 0x800);
            if (!path) return true;
            node = observed_pick ? observed_pick : lookup(c.proc, *path);
            if (!node) return fail(2);
        }
        if (arg(3) < 4) return fail(34); // getattrlist_internal: ERANGE
        if (attrs[2]) {
            const bool returned = (attrs[1] & 0x80000000u) != 0;
            if (attrs[3] || attrs[4] || (attrs[5] && !(arg(4) & 0x20))) return fail(22);
            if (!returned && ((arg(4) & 8) || (attrs[1] & 0x200) || (attrs[2] & 0x30042f00))) return fail(22);
            const auto flags = mount_flags(node->device == 1 && !node->data_volume, node->data_volume);
            // The same mounts as getfsstat below.
            const VolumeIdentity identity = node->data_volume ? VolumeIdentity{2, 16384, "/private/var", "guest-memory", "ipa-memfs"}
                : node->device == 1 ? VolumeIdentity{1, 16384, "/", "bundle-and-exec", "ipa-rofs"}
                : VolumeIdentity{1, 16384, "/System/Library/Caches/com.apple.dyld", "local-dyld-cache", "ipa-rofs"};
            VolumeSpace space;
            if (attrs[2] & 0x80001c) { // SIZE, SPACEFREE, SPACEAVAIL, SPACEUSED
                const auto found = volume_space(c.proc, node->data_volume, node->device == 1);
                if (!found) return fail(5);
                space = *found;
            }
            auto packed = volume_attributes(node->device, flags, attrs, arg(4), arg(3), space, identity);
            if (!packed.empty()) {
                const size_t count = std::min<uint64_t>(packed.size(), arg(3));
                if (!c.proc.mem.write(arg(2), packed.data(), count)) return fail(14);
                return done();
            }
        }
        if (attrs[1] == 0x08000000 && !attrs[2] && !attrs[3] && !attrs[4] && !attrs[5] && !arg(4)) {
            // xnu-10002.81.5 bsd/vfs/vfs_attrlist.c ATTR_CMN_FULLPATH:
            // build_path, attrlist_pack_string, getattrlist_internal. The
            // offset is relative to the reference, length includes NUL and
            // the variable section is rounded to four bytes before copyout.
            const uint32_t length = uint32_t(node->path.size() + 1);
            std::vector<uint8_t> packed(12 + ((length + 3) & ~3u));
            const uint32_t fields[] = {uint32_t(packed.size()), 8, length};
            std::memcpy(packed.data(), fields, sizeof fields);
            std::memcpy(packed.data() + 12, node->path.c_str(), length);
            const size_t count = std::min<uint64_t>(packed.size(), arg(3));
            if (count && !c.proc.mem.write(arg(2), packed.data(), count)) return fail(14);
            return done();
        }
        if (!attrs[2]) {
            // getattrlist_internal: an unknown attribute, or without
            // RETURNED_ATTRS one that the volume does not have, is EINVAL.
            auto packed = vnode_attributes(c.proc, *node, attrs, arg(4), arg(3));
            if (packed.empty()) return fail(22);
            const size_t count = std::min<uint64_t>(packed.size(), arg(3));
            if (count && !c.proc.mem.write(arg(2), packed.data(), count)) return fail(14);
            return done();
        }
        if (arg(4) || (attrs[1] & ~6u) || (attrs[2] & ~0x80060000u) || attrs[3] || attrs[4] || attrs[5]) {
            std::ostringstream detail;
            detail << "getattrlist " << node->path << std::hex << " common=0x" << attrs[1]
                   << " vol=0x" << attrs[2] << " dir=0x" << attrs[3] << " file=0x" << attrs[4]
                   << " fork=0x" << attrs[5] << " options=0x" << arg(4);
            return unsupported(detail.str());
        }
        if ((attrs[2] & 0x80040000u) == 0x80040000u) return fail(22);
        return unsupported("getattrlist attribute packing");
    }

    if (syscall == 345 || syscall == 346 || syscall == 347 || syscall == 157 || syscall == 158) {
        // xnu-10002.81.5 vfs_syscalls.c getfsstat64[_callback]() and
        // bsd/sys/mount.h __DARWIN_STRUCT_STATFS64 (2168 bytes). Enumerate
        // the mounts backing this namespace: read-only bundle/exec tree and
        // the read-only cache files. Counts/sizes come from their contents;
        // zero free blocks/inodes reflect that these mounts cannot allocate.
        const uint64_t data_index = c.proc.cache ? 2 : 1;
        const uint64_t count = data_index + bool(c.proc.rootfs);
        uint64_t first = 0, output_count = 1, output = c.x(1);
        if (syscall == 347) {
            if (!c.x(0)) return done(count);
            output_count = std::min<uint64_t>(count, uint32_t(c.x(1)) / 2168);
            output = c.x(0);
        } else {
            // vfs_syscalls.c::statfs64 uses namei(FOLLOW), fstatfs64 uses
            // file_vnode. Both export the same mount through vfs_get_statfs64.
            std::shared_ptr<Node> node;
            if (syscall == 345 || syscall == 157) {
                auto path = resolved(path_arg(c.x(0), -2), true);
                if (!path) return true;
                node = lookup(c.proc, *path);
                if (!node) return fail(2);
            } else {
                auto it = descriptors_.find(int(c.x(0)));
                if (it == descriptors_.end()) return fail(9);
                node = it->second.file->node;
                if (!node) return fail(22);
            }
            first = node->data_volume ? data_index : (node->device == 1 ? 0 : 1);
        }
        for (uint64_t i = 0; i < output_count; ++i) {
            const auto index = first + i;
            uint8_t st[2168] = {};
            auto put = [&](size_t at, auto value) { std::memcpy(st + at, &value, sizeof value); };
            const auto space = volume_space(c.proc, index == data_index, !index);
            if (!space) return fail(5);
            uint32_t device = 1;
            const char* type_name = "ipa-rofs";
            const char* mount_path = "/";
            const char* source = "bundle-and-exec";
            if (index == data_index) {
                device = data_device;
                mount_path = "/private/var";
                source = "guest-memory";
                type_name = "ipa-memfs";
            } else if (index) {
                device = uint32_t(c.proc.cache->files().front().fs_id);
                mount_path = "/System/Library/Caches/com.apple.dyld";
                source = "local-dyld-cache";
            }
            put(0, uint32_t(16384)); put(4, int32_t(16384));
            put(8, (space->size + 16383) / 16384); put(16, space->free / 16384); put(24, space->free / 16384); put(32, space->files);
            put(48, device); put(52, uint32_t(0)); put(56, uint32_t(501));
            put(60, uint32_t(index == data_index ? 2 : 1)); // local registered FS type
            put(64, mount_flags(!index, index == data_index));
            if (index == data_index) put(2136, uint32_t(1)); // mount.h MNT_EXT_ROOT_DATA_VOL
            std::memcpy(st + 72, type_name, std::strlen(type_name) + 1);
            std::memcpy(st + 88, mount_path, std::strlen(mount_path) + 1);
            std::memcpy(st + 1112, source, std::strlen(source) + 1);
            if (syscall == 157 || syscall == 158) {
                // statfs/fstatfs -> statfs_internal -> munge_statfs(is_64_bit,
                // partial_copy): struct user64_statfs (bsd/sys/mount_internal.h,
                // kernel MNAMELEN 90) without f_reserved3/f_reserved4, 303 of
                // its 336 bytes. f_otype/f_oflags stay zero; names go through
                // strlcpy into MFSNAMELEN (15) and MNAMELEN (90) bytes.
                uint8_t old[336] = {};
                auto set = [&](size_t at, auto value) { std::memcpy(old + at, &value, sizeof value); };
                auto get32 = [&](size_t at) { uint32_t v; std::memcpy(&v, st + at, 4); return v; };
                auto get64 = [&](size_t at) { uint64_t v; std::memcpy(&v, st + at, 8); return v; };
                set(8, int64_t(get32(0))); set(16, int64_t(int32_t(get32(4))));
                for (size_t k = 0; k < 5; ++k) set(24 + 8 * k, get64(8 + 8 * k));
                std::memcpy(old + 64, st + 48, 8);                 // f_fsid
                set(72, get32(56));                                // f_owner
                set(76, int16_t(get32(68)));                       // f_reserved1 = f_fssubtype
                set(78, int16_t(get32(60)));                       // f_type = vfc_typenum
                set(80, int64_t(get32(64)));                       // f_flags & MNT_VISFLAGMASK
                auto copy_name = [&](size_t at, const char* text, size_t room) {
                    std::memcpy(old + at, text, std::min(std::strlen(text), room - 1));
                };
                copy_name(104, type_name, 15);
                copy_name(119, mount_path, 90);
                copy_name(209, source, 90);
                if (!c.proc.mem.write(output, old, 303)) return fail(14);
                continue;
            }
            if (!c.proc.mem.write(output + i * sizeof st, st, sizeof st)) return fail(14);
        }
        return done(syscall == 347 ? output_count : 0);
    }

    std::optional<std::string> by_id;
    if (syscall == 427 || syscall == 217 || syscall == 479) {
        // xnu-10002.81.5 vfs_syscalls.c vfs_context_can_open_by_id:
        // check platform status (as in CS_OPS_STATUS) or the entitlement
        // before touching either user pointer, even for uid 0.
        const bool opening = syscall == 479;
        if (opening && c.proc.static_trust != true && c.proc.cryptex_trust != true) {
            const auto& sig = c.proc.executable_signature;
            if (!sig || !signed_boolean_entitlement(*sig, "com.apple.private.vfs.open-by-id").value_or(false))
                return fail(1);
        }
        // xnu-10002.81.5 bsd/sys/fsgetpath.h, fsgetpath_extended:
        // validate before copyin. No firmlinks or volume groups on these
        // mounts, so NOFIRMLINKPATH and ISREALFSID use the same namespace.
        if (syscall == 217 && (uint32_t(c.x(4)) & ~0x280u)) return fail(22);
        // xnu-10002.81.5 vfs_syscalls.c fsgetpath_extended/internal(): fsid_t
        // is two int32s; mount lookup uses val[0]; return length includes NUL.
        const auto fsid = c.proc.mem.load<uint64_t>(c.x(opening ? 0 : 2));
        if (!fsid) return fail(14);
        uint64_t object = c.x(3);
        if (opening) {
            const auto id = c.proc.mem.load<uint64_t>(c.x(1));
            if (!id) return fail(14);
            object = *id;
        } else if (!c.x(1) || c.x(1) > 8192) return fail(22); // FSGETPATH_MAXBUFLEN
        std::shared_ptr<Node> match;
        bool mount = uint32_t(*fsid) == 1 || (c.proc.rootfs && uint32_t(*fsid) == data_device);
        if (c.proc.cache) for (const auto& file : c.proc.cache->files()) {
            if (uint32_t(*fsid) != uint32_t(file.fs_id)) continue;
            mount = true;
            if (object == file.file_id) match = lookup(c.proc, cache_path(file));
        }
        for (const auto& [_, node] : nodes_)
            if (node->device == uint32_t(*fsid) && node->inode == object && (!node->picked || !walk_picked(c.proc, node->path))) match = node;
        if (!mount) return fail(45); // mount_lookupby_volfsid -> ENOTSUP
        // fsgetpath_internal uses VFS_ROOT for object 2 without volume
        // groups, irrespective of the backing root's own inode number.
        const std::string root = uint32_t(*fsid) == 1 ? "/" : uint32_t(*fsid) == data_device ?
                                 "/private/var" : "/System/Library/Caches/com.apple.dyld";
        // Older virtual volumes could already have a live file numbered
        // 2. Preserve that identity rather than opening the wrong vnode.
        if (!match && object != 2 && uint32_t(*fsid) == 1) {
            // Directory enumeration can assign an id before lookup. The
            // index spans mounts; validate the vnode before returning it.
            std::string candidate;
            for (const auto& [path, ino] : inode_numbers_) {
                if (ino == object) { candidate = path; break; }
            }
            if (!candidate.empty()) {
                auto node = lookup(c.proc, candidate);
                if (node && node->device == 1 && node->inode == object) match = std::move(node);
            }
        }
        const std::string* found = match ? &match->path : object == 2 ? &root : nullptr;
        if (!found) return fail(2); // VFS_VGET: no such vnode
        if (!opening) {
            if (found->size() + 1 > c.x(1)) return fail(28); // build_path -> ENOSPC
            if (!c.proc.mem.write(c.x(0), found->c_str(), found->size() + 1)) return fail(14);
            return done(found->size() + 1);
        }
        // openbyid_np retries fsgetpath_internal in MAXPATHLEN increments,
        // then calls openat_internal on the kernel path with mode zero.
        if (found->size() >= 8192) return fail(22);
        by_id = *found;
    }

    // bsd/vfs/vfs_syscalls.c open1/openat_nocancel, with a read-only namespace.
    if (syscall == 5 || syscall == 398 || syscall == 463 || syscall == 464 ||
        syscall == 216 || syscall == 218 || syscall == 441 || syscall == 484 || by_id) {
        const bool at = syscall == 463 || syscall == 464 || syscall == 218;
        const bool guarded = syscall == 441 || syscall == 484;
        const uint32_t flags = uint32_t(c.x(guarded ? 3 : (at || by_id) ? 2 : 1));
        Descriptor descriptor{};
        if (guarded) {
            // bsd/kern/kern_guarded.c::guarded_open_np requires O_CLOEXEC
            // and GUARD_DUP, validates the guard before performing namei, and
            // forces close-on-fork. This process model has no fork operation.
            descriptor.guard_flags = uint32_t(c.x(2));
            if (!(flags & 0x1000000) || !(descriptor.guard_flags & 2) || (descriptor.guard_flags & ~31u)) return fail(22);
            auto guard = c.proc.mem.load<uint64_t>(c.x(1));
            if (!guard) return fail(14);
            if (!*guard) return fail(22);
            descriptor.guard = *guard;
        }
        // xnu-10002.81.5 kern_guarded.c guarded_open_dprotected_np,
        // vfs_syscalls.c openat_dprotected_internal: no class metadata on
        // these mounts. The guarded entry examines only the two raw bits.
        const uint32_t dp = syscall == 484 ? uint32_t(c.x(5)) & 3 :
                            syscall == 218 ? uint32_t(c.x(4)) & 7 : syscall == 216 ? uint32_t(c.x(3)) & 7 : 0;
        if ((dp & 4) && (syscall == 216 || (flags & 0x200))) return fail(22);
        if (dp && (flags & 3)) return fail(22);
        // vfs_vnops.c vn_open_auth: the last VATTR_SET wins. A secure
        // kernel denies RAWUNENCRYPTED after lookup and authorization.
        // RAWENCRYPTED retains FENCRYPTED for F_GETFL and reads the stored
        // bytes (no encryption transform on these unprotected mounts).
        const uint32_t encrypted = dp == 1 ? 0x02000000u : 0;
        // FSIOC_AUTH_FS reaches vfs_support.c err_ioctl on our mounts.
        const int dp_error = dp & 4 ? 45 : dp & 2 ? 1 : 0;
        descriptor.fd_flags = ((flags & 0x1000000) ? 1 : 0) | ((guarded || (flags & 0x8000000)) ? 2 : 0);
        // vfs_syscalls.c open1: O_EXEC (O_SEARCH with O_DIRECTORY) opens
        // without FREAD or FWRITE, so it cannot carry an access mode.
        constexpr uint32_t open_exec = 0x40000000;
        if ((flags & 3) == 3 || ((flags & 3) && (flags & open_exec))) return fail(22);
        if (next_fd() < 0) return fail(24); // open1 calls falloc before vn_open_auth and O_TRUNC
        // vfs_syscalls.c open1at obtains authvp before namei, even if
        // VA_DP_AUTHENTICATE is absent. fp_getfvp rejects non-vnodes.
        if (syscall == 218 && int32_t(c.x(6)) != -1) {
            const auto auth = descriptors_.find(int32_t(c.x(6)));
            if (auth == descriptors_.end()) return fail(9);
            if (!auth->second.file->node) return fail(45);
            if (dp && !(dp & 4)) return fail(22);
        }
        // O_NOFOLLOW (0x100): a final symlink is not followed and the open fails
        // with ELOOP; O_NOFOLLOW_ANY (0x20000000): any symlink fails (vfs_lookup.c).
        // xnu-10002.81.5 vfs_vnops.c::vn_open_auth clears FOLLOW on the
        // final component for O_SYMLINK, and rejects conflicting NOFOLLOW_ANY.
        constexpr uint32_t open_symlink = 0x00200000;
        if ((flags & 0x20000000) && (flags & (open_symlink | 0x100))) return fail(22);
        const auto path = resolved(by_id ? std::move(by_id) : path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2),
                                   (flags & (0x100 | open_symlink)) == 0, (flags & 0x20000000) != 0);
        if (!path) return true;
        const int mode_arg = syscall == 484 ? 6 : syscall == 218 ? 5 : guarded || syscall == 216 ? 4 : at ? 3 : 2;
        const uint32_t create_mode = syscall == 479 ? 0 :
            uint32_t(c.x(mode_arg)) & (guarded || syscall == 216 || syscall == 218 ? 0777 : 07777);
        constexpr uint32_t creat = 0x200, trunc = 0x400, excl = 0x800, append = 0x8;
        auto existing = observed_pick ? observed_pick : lookup(c.proc, *path);
        if ((flags & open_exec) && (flags & (creat | trunc)))
            return unsupported("O_EXEC with O_CREAT or O_TRUNC");
        // vfs_subr.c vn_authorize_open_existing: O_EXEC of a directory needs
        // O_DIRECTORY (O_SEARCH) and search permission; of anything else, a
        // regular file with execute permission.
        auto exec_error = [&](const Node& node) -> int {
            if (!(flags & open_exec)) return 0;
            if (node.directory) return (flags & 0x100000) ? ((access_bits(c.proc, node) & 1) ? 0 : 13) : 21;
            if (flags & 0x100000) return 20;
            if (node.symlink || node.char_device) return 13;
            if (node.fifo) return 13;
            return (access_bits(c.proc, node) & 1) ? 0 : 13;
        };
        if (existing && existing->char_device) {
            if (flags & 0x100000) return fail(20);
            if (int error = exec_error(*existing)) return fail(error);
            if ((flags & (creat | excl)) == (creat | excl)) return fail(17);
            // O_NOCTTY only suppresses terminal acquisition; random is not a tty.
            if (flags & ~(3u | 4u | 8u | creat | trunc | excl | 0x100u | 0x20000u | 0x1000000u | 0x8000000u))
                return unsupported("random device open flags " + std::to_string(flags));
            if (dp_error) return fail(dp_error == 45 ? 19 : dp_error); // random_ioctl, mmioctl: ENODEV
            descriptor.file = std::make_shared<OpenFile>(OpenFile{existing, 0, (flags & 0x800fu) | encrypted});
            int fd = allocate_fd(std::move(descriptor)); return fd < 0 ? fail(24) : done(fd);
        }
        if (c.proc.opts.trace_network && (path->starts_with("/private/etc/") || path->starts_with("/etc/")))
            std::fprintf(stderr, "[network-vfs] %s exists=%d\n", path->c_str(), existing != nullptr);
        const auto parent_path = path->substr(0, std::max<size_t>(1, path->rfind('/')));
        auto parent = existing ? nullptr : lookup(c.proc, parent_path);
        if ((existing && existing->data_volume) || (!existing && parent && parent->data_volume)) {
            // vfs_syscalls.c open1 -> vn_open_auth on the writable data volume:
            // O_CREAT|O_EXCL on an existing name is EEXIST, a missing name
            // without O_CREAT is ENOENT, creation needs a writable parent;
            // the new mode is mode & ~CMASK (022); O_TRUNC empties it.
            // open1 retains FASYNC. Regular files/directories have no SIGIO
            // notifications (vfs_vnops.c vn_ioctl's FIOASYNC no-op).
            constexpr uint32_t shared_lock = 0x10, exclusive_lock = 0x20; // O_SHLOCK, O_EXLOCK
            constexpr uint32_t supported = 3 | append | creat | trunc | excl | 0x100 | 0x100000 | 0x1000000 | 0x4 | 0x40 |
                                           open_symlink | 0x20000000 | 0x8000000 | 0x8000 /* O_EVTONLY */ |
                                           shared_lock | exclusive_lock | open_exec | vnode_sync_flags;
            if (flags & ~supported) return unsupported("open flags " + std::to_string(flags));
            const bool write = (flags & 3) != 0;
            bool truncate = false;
            if (existing) {
                if ((flags & (creat | excl)) == (creat | excl)) return fail(17);
                if (existing->symlink && !(flags & open_symlink)) return fail(62);
                if (existing->socket) return fail(102); // vn_open_auth
                if ((flags & 0x100000) && !existing->directory) return fail(20);
                if (existing->directory && write) return fail(21); // EISDIR
                if (int error = exec_error(*existing)) return fail(error);
                if (write && !existing->fifo && existing->immutable((flags & (append | trunc)) == append)) return fail(1);
                const uint32_t bits = access_bits(c.proc, *existing);
                if ((write && !(bits & 2)) || ((flags & 3) != 1 && !(flags & open_exec) && !(bits & 4))) return fail(13);
                truncate = (flags & trunc) && write && !existing->fifo;
            } else {
                if (!(flags & creat)) return fail(2);
                if (!parent->directory) return fail(20);
                if (parent->immutable(true)) return fail(1);
                const uint32_t bits = access_bits(c.proc, *parent);
                if ((bits & 3) != 3) return fail(13);
                if (parent->picked) {
                    if (int e = open_picked(c.proc, *parent, *path, true, false)) return fail(e);
                    post_vnode(*parent, 2); // xnu-10002.81.5 kpi_vfs.c VNOP_CREATE: NOTE_WRITE
                } else add_node(*path, {});
                existing = nodes_[*path];
                existing->data_volume = true;
                existing->device = data_device;
                existing->mode = create_mode & 07777 & ~creation_mask_;
                existing->uid = c.proc.euid(), existing->gid = c.proc.egid();
                dirty_path(existing->path);
            }
            if (dp_error) return fail(dp_error);
            if (!existing->fifo) prepare_file(*existing);
            if ((flags & 0x40) && existing->symlink) return unsupported("async symlink open");
            descriptor.file = std::make_shared<OpenFile>(OpenFile{existing, 0, (flags & vnode_status_flags) | encrypted});
            // kern_cs.c csvnode_invalidate_flags, vfs_subr.c vnode_rele_internal,
            // ubc_cs_free_and_vnode_unlock: invalid blobs remain discoverable
            // until inactive. Reap at the next open after all fileglobs left.
            if (!existing->active_files) existing->active_files = std::make_shared<uint8_t>();
            if (existing->signatures_invalid && existing->active_files.use_count() == 1) {
                existing->signatures.clear();
                existing->signatures_invalid = false;
            }
            descriptor.file->vnode_use = existing->active_files;
            // vfs_vnops.c vn_open_auth_finish, 21D61 AMFI mpo_vnode_notify_open
            // 0xfffffff029047bf4: FWRITE (not the subsequent write syscall).
            if (write && !existing->signatures.empty()) {
                existing->signatures_invalid = true;
                for (auto& [base, sig] : existing->signatures) sig.flags &= ~1u; // CS_VALID
            }
            if (existing->fifo)
                if (const int error = open_fifo(c, *descriptor.file, lock)) return fail(error);
            if (flags & (shared_lock | exclusive_lock)) {
                // vfs_syscalls.c open1: an flock of the new open file, taken
                // before the truncation; O_NONBLOCK makes it not wait. A file
                // this open created stays when the lock fails.
                auto& file = *descriptor.file;
                if (const int error = whole_file_lock(c, file, (flags & exclusive_lock ? 2u : 1u) | (flags & 4 ? 4u : 0u), lock)) {
                    if (file.pipe) file.pipe->close_end(file.flags);
                    return fail(error == wait_aborted ? 4 : error);
                }
            }
            if (truncate) {
                save_names_before_write(*existing);
                if (!existing->resize_bytes(0)) {
                    release_file_locks(*descriptor.file, descriptor.file.get());
                    return unsupported("O_TRUNC: host could not detach a shared file view");
                }
                existing->mark_modified();
                post_vnode(*existing, 0x08); // vn_open_auth truncation via vnode_setattr
            }
            auto opened = descriptor.file;
            const int fd = allocate_fd(std::move(descriptor));
            if (fd < 0) {
                release_file_locks(*opened, opened.get());
                return fail(24);
            }
            if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[vfs] open %s flags=%#x -> %d (data)\n", path->c_str(), flags, fd);
            return done(fd);
        }
        if ((syscall == 216 || syscall == 218) && !existing && !(flags & creat)) return fail(2);
        // vfs_lookup.c lookup: a missing directory on the way is ENOENT (and a
        // non-directory ENOTDIR) before the read-only mount answers EROFS for
        // creating the last component.
        if (!existing && !parent) return fail(2);
        if (!existing && !parent->directory) return fail(20);
        if (flags & (3 | 0x200 | 0x400 | 0x8)) return fail(30); // EROFS
        // O_EVTONLY (0x8000) as on the data volume: kept on the open file for
        // vnode watches; a read-only mount has no unmount to hold back.
        constexpr uint32_t supported = open_symlink | 0x100 | 0x100000 | 0x1000000 | 0x8000000 | 0x4 | 0x40 | 0x20000000 |
                                       0x8000 | open_exec | vnode_sync_flags;
        if (flags & ~supported) return unsupported("open flags " + std::to_string(flags));
        auto node = observed_pick ? observed_pick : lookup(c.proc, *path);
        if (!node) return fail(2);
        if (node->symlink && !(flags & open_symlink)) return fail(62);
        if ((flags & 0x100000) && !node->directory) return fail(20);
        if (int error = exec_error(*node)) return fail(error);
        if ((flags & 0x40) && node->symlink) return unsupported("async symlink open");
        if (dp_error) return fail(dp_error);
        descriptor.file = std::make_shared<OpenFile>(OpenFile{node, 0, (flags & vnode_status_flags) | encrypted});
        const int fd = allocate_fd(std::move(descriptor));
        if (fd < 0) return fail(24);
        if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[vfs] open %s -> %d\n", path->c_str(), fd);
        return done(fd);
    }
    // xnu-10002.81.5 kern_guarded.c::change_fdguard_np: add, replace or
    // remove a descriptor guard. fd_flags bit 0 is FP_CLOEXEC, bit 1 FP_CLOFORK.
    if (syscall == 444) {
        uint64_t old_guard = 0, new_guard = 0;
        uint32_t new_fd_flags = 0;
        const uint64_t guard_at = c.x(1), new_guard_at = c.x(3), flags_at = c.x(5);
        const uint32_t guard_flags = uint32_t(c.x(2)), new_guard_flags = uint32_t(c.x(4));
        if (guard_at) {
            auto value = c.proc.mem.load<uint64_t>(guard_at);
            if (!value) return fail(14);
            old_guard = *value;
        }
        if (new_guard_at) {
            auto value = c.proc.mem.load<uint64_t>(new_guard_at);
            if (!value) return fail(14);
            new_guard = *value;
        }
        if (flags_at) {
            auto value = c.proc.mem.load<uint32_t>(flags_at);
            if (!value) return fail(14);
            new_fd_flags = *value;
        }
        auto it = descriptors_.find(int(c.x(0)));
        if (it == descriptors_.end()) return fail(9);
        Descriptor& d = it->second;
        if (flags_at) {
            const uint32_t old_flags = (d.fd_flags & 1 ? 1u : 0u) | (d.fd_flags & 2 ? 2u : 0u); // FD_CLOEXEC 1, FD_CLOFORK 2
            if (!c.proc.mem.store<uint32_t>(flags_at, old_flags)) return fail(14);
        }
        if (d.guard_flags) {
            if (!guard_at || !guard_flags) return fail(22);
            if (!old_guard) return fail(1);
        } else if (guard_at || guard_flags) {
            return fail(22);
        }
        constexpr uint32_t required = 2, all = 31; // GUARD_DUP; GUARD_CLOSE..GUARD_WRITE
        if (new_guard_at) {
            if (!new_guard || (new_guard_flags & required) != required || (new_guard_flags & ~all)) return fail(22);
            if (d.guard_flags) {
                if (old_guard != d.guard || guard_flags != d.guard_flags) return fail(1);
                if (d.guard_flags & 1) d.fd_flags &= ~2u;
                d.guard = new_guard;
                d.guard_flags = new_guard_flags;
                if ((new_guard_flags & 1) || (new_fd_flags & 2)) d.fd_flags |= 2u;
            } else {
                const auto& file = *d.file;
                // DTYPE_VNODE, DTYPE_PIPE, DTYPE_SOCKET, DTYPE_KQUEUE, DTYPE_NETPOLICY
                if (!file.node && !file.pipe && !file.socket && !file.queue && !file.necp) return fail(45);
                d.guard = new_guard;
                d.guard_flags = new_guard_flags;
                if (new_guard_flags & 1) d.fd_flags |= 2u;
                d.fd_flags |= 1u;
            }
        } else {
            if (!d.guard_flags) return fail(22);
            if (new_guard_flags) return fail(22);
            if (old_guard != d.guard || guard_flags != d.guard_flags) return fail(1);
            d.guard = 0;
            d.guard_flags = 0;
            d.fd_flags = (new_fd_flags & 2 ? 2u : 0u) | (new_fd_flags & 1 ? 1u : 0u);
        }
        return done();
    }
    // bsd/kern/kern_descrip.c close_internal(); descriptor ceases to exist.
    if (syscall == 6 || syscall == 399 || syscall == 442 || syscall == 90) {
        if (syscall == 442) {
            auto guard = c.proc.mem.load<uint64_t>(c.x(1));
            if (!guard) return fail(14);
            if (int error = guard_error(int(c.x(0)), *guard)) return fail(error);
        }
        int fd = int(c.x(0));
        Descriptor replacement{};
        if (syscall == 90) {
            // kern_descrip.c dup2: reserve the target while closing its previous fileproc.
            const auto src = descriptors_.find(fd);
            if (src == descriptors_.end()) return fail(9);
            if (src->second.guard_flags & 2) return guard_fault(c, FdGuard::Dup, int(c.x(0)));
            const int target = int(c.x(1));
            if (target < 0 || uint64_t(target) >= std::min<uint64_t>(max_files_per_process, nofile_limits_[0]))
                return fail(9);
            if (fd == target) return done(fd);
            replacement = {src->second.file, src->second.file->confined ? 2u : 0u};
            if (!descriptors_.contains(target)) {
                const int allocated = allocate_fd(std::move(replacement), target);
                return allocated < 0 ? fail(24) : done(allocated);
            }
            prepare_descriptor(replacement);
            fd = target;
        }
        auto it = descriptors_.find(fd);
        if (it == descriptors_.end()) return fail(9);
        if (syscall != 442 && (it->second.guard_flags & 1)) return guard_fault(c, FdGuard::Close, fd);
        if (!aio_.empty()) cancel_aio(fd, 0); // kern_aio.c::_aio_close before fd reuse (also dup2)
        const bool watched = it->second.read_source || it->second.vnode_token || it->second.file->pipe || it->second.socket_token;
        if (volume_ && it->second.file->node && it->second.file->node->data_volume &&
            (it->second.file->flags & 3) && !flush_volume(it->second.file->node.get(), false) && syscall != 90)
            return fail(5); // dup2 ignores the close error, as in kern_descrip.c::dup2

        // xnu-10002.81.5 bsd/vfs/vfs_vnops.c::vn_closefile drops OFD
        // locks at the last fileglob close, including after unlink/rename.
        auto& file = it->second.file;
        if (c.proc.opts.trace_network && file->socket && file->socket->host)
            std::fprintf(stderr, "[network] close fd=%d\n", it->first);
        // kern_descrip.c fp_close_and_unlock: detach the closing fileproc before the
        // last alias can publish EOF to the opposite end.
        it->second.pipe_token.reset();
        // xnu-10002.81.5 kern_descrip.c fileproc_drain calls soo_drain
        // only for outstanding I/O on the fileproc being closed. Closing
        // an idle dup must not abort another descriptor's socket wait.
        if (!it->second.socket_waiters.expired()) file->socket->draining = true;
        const bool exported = file->pipe && file->pipe->exported;
        if (exported) {
            it->second.pipe_fds.reset();
            file->close_exported_pipe();
        } else if (file->pipe && !(file->in_flight && *file->in_flight) &&
            std::none_of(descriptors_.begin(), descriptors_.end(), [&](const auto& other) {
                return other.first != it->first && other.second.file == file;
            })) {
            file->pipe->close_end(file->flags); // the last alias; wakes its peer
        }
        release_file_locks(*file, this); // kern_descrip.c closef_locked: any close drops the process's locks
        if (file.use_count() == 1) release_file_locks(*file, file.get());
        const bool draining = it->second.file.use_count() == 1 && it->second.file->queue;
        if (draining) {
            // kern_event.c kqueue_drain: wake a blocked scanner before close.
            it->second.file->queue->draining = true;
        }
        if (replacement.file) it->second = std::move(replacement);
        else descriptors_.erase(it);
        ++readiness_generation_;
        file_locks_changed_.notify_all();
        lock.unlock(); // kqueue registration acquires the kernel lock before the fd table
        if (exported) c.proc.kernel.peer_files_closed();
        else if (watched) c.proc.kernel.file_events_changed(c);
        else if (draining) c.proc.kernel.interrupt_waits();
        return done(syscall == 90 ? fd : 0);
    }
    if (syscall == 65 || syscall == 405) {
        // xnu-10002.81.5 kern_mman.c msync_nocancel: MS_ASYNC 1, MS_INVALIDATE 2,
        // MS_KILLPAGES 4, MS_DEACTIVATE 8, MS_SYNC 16. Unless ASYNC or
        // page advice is specified the default is synchronous, even flags=0.
        const uint64_t address = c.x(0), size = GuestMemory::page_ceil(c.x(1));
        const auto flags = uint32_t(c.x(2));
        // vm_map_range_overflows also catches a wrapping rounded end.
        if (!size || (address & (GuestMemory::kPage - 1)) || size < c.x(1) ||
            size > UINT64_MAX-address || (flags & 0x11) == 0x11) return fail(22);
        const uint64_t end = address + size;
        if (flags & 4) {
            const auto freed = c.proc.mem.free_pages(address,end);
            if (!freed) return unsupported("msync MS_KILLPAGES backing or host reset");
            return *freed ? done() : fail(12);
        }
        // VM_SYNC_DEACTIVATE preserves contents, as in MADV_DONTNEED.
        if ((flags & 8) || !volume_)
            return c.proc.mem.check(address,size,kProtNone) ? done() : fail(12);
        // xnu-10002.81.5 osfmk/vm/vm_map.c vm_map_msync walks even past
        // holes before returning KERN_INVALID_ADDRESS. Internal/private
        // objects have no pager to sync. Snapshot both coverage and file
        // identity under one VM lock. File aliases (including remaps) carry
        // the same eof object, independent of fd lifetime, VA or pathname.
        uint64_t next = address;
        bool hole = false;
        for (const auto& r : c.proc.mem.regions(address,end)) {
            const auto lo = std::max(address,r.start), hi = std::min(end,r.start+r.size);
            if (next != lo) hole = true;
            next = hi;
            if (!r.file_eof || r.private_vnode) continue;
            for (const auto& weak : mapped_files_) {
                auto n = weak.lock();
                if (!n || n->eof != r.file_eof) continue;
                // memory_object.c vm_object_sync: ASYNC returns dirty
                // data without IO_SYNC. INVALIDATE never changes file data;
                // all live aliases here share the same FilePage, with no
                // separate per-view copy to invalidate.
                if (!flush_volume(n.get(), !(flags & 1), lo-r.object_origin, hi-r.object_origin))
                    return fail(5);
                break;
            }
        }
        return hole || next != end ? fail(12) : done();
    }
    if (syscall == 93 || syscall == 407 || syscall == 394 || syscall == 395 || syscall == 230 || syscall == 417)
        return poll_call(c, syscall, lock);
    if (syscall == 131) { // flock
        const auto it = descriptors_.find(int(c.x(0)));
        if (it == descriptors_.end()) return fail(9);
        auto file = it->second.file;
        const int error = whole_file_lock(c, *file, uint32_t(c.x(1)), lock);
        if (file.use_count() == 1) release_file_locks(*file, file.get());
        return error ? fail(error) : done();
    }
    if (syscall == 58 || syscall == 473 || syscall == 551) {
        // xnu-10002.81.5 vfs_syscalls.c readlink/readlinkat -> readlinkat_internal:
        // namei without FOLLOW, EINVAL unless VLNK, copy at most bufsize bytes
        // without a terminating NUL, return the byte count.
        const bool at = syscall == 473;
        std::shared_ptr<Node> link;
        if (syscall == 551) { // freadlink, of a descriptor with O_SYMLINK
            const auto it = descriptors_.find(int(c.x(0)));
            if (it == descriptors_.end()) return fail(9);
            link = it->second.file->node;
            if (!link) return fail(22);
        } else {
            const auto path = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), false);
            if (!path) return true;
            link = lookup(c.proc, *path);
        }
        if (!link) return fail(2);
        if (!link->symlink) return fail(22);
        const uint64_t n = std::min<uint64_t>(link->link.size(), c.x(at ? 3 : 2));
        if (n && !c.proc.mem.write(c.x(at ? 2 : 1), link->link.data(), size_t(n))) return fail(14);
        return done(n);
    }
    std::shared_ptr<Node> node;
    Descriptor* descriptor = nullptr;
    if (syscall == 461) {
        // xnu-10002.81.5 vfs_attrlist.c getattrlistbulk / readdirattr fallback:
        // skip dot entries and vanished names, consume only entire records.
        auto it = descriptors_.find(int(c.x(0)));
        if (it == descriptors_.end()) return fail(9);
        auto& d = *it->second.file;
        if (!d.node) return fail(45);
        if ((d.flags & 3) == 1 || (d.flags & 0x40000000u)) return fail(9); // no FREAD
        if (!d.node->directory) return fail(20);
        uint32_t attrs[6];
        if (!c.proc.mem.read(c.x(1), attrs, sizeof attrs)) return fail(14);
        if ((attrs[0] & 0xffff) != 5 || attrs[2] || (attrs[1] & 0x80000001u) != 0x80000001u) return fail(22);
        if (c.x(4) & 0x40) return unsupported("getattrlistbulk of the snapshots");
        if (d.entries.empty()) list_directory(c.proc, d);
        const auto prefix = d.node->path == "/" ? d.node->path : d.node->path + "/";
        uint64_t bytes = 0, count = 0;
        while (d.offset < d.entries.size()) {
            const auto& entry = d.entries[d.offset];
            if (entry.name == "." || entry.name == "..") { ++d.offset; continue; }
            auto child = lookup(c.proc, prefix + entry.name);
            if (!child) { ++d.offset; continue; }
            const auto left = c.x(3) - bytes;
            auto record = vnode_attributes(c.proc, *child, attrs, c.x(4) | 0x24, left);
            if (record.empty()) return fail(22);
            if (record.size() > left) return count ? done(count) : fail(34);
            const size_t aligned = (record.size() + 7) & ~size_t(7);
            if (aligned <= left) record.resize(aligned);
            const uint32_t length = uint32_t(record.size());
            std::memcpy(record.data(), &length, sizeof length);
            if (c.x(2) > UINT64_MAX - bytes || !c.proc.mem.write(c.x(2) + bytes, record.data(), length)) return fail(14);
            ++count;
            ++d.offset;
            bytes += length;
        }
        return done(count);
    }
    if (syscall == 344) {
        // xnu-10002.81.5 vfs_syscalls.c getdirentries64/getdirentries_common,
        // kern_descrip.c fp_getfvp; bsd/sys/dirent.h __DARWIN_STRUCT_DIRENTRY.
        const int fd = int(c.x(0));
        auto it = descriptors_.find(fd);
        if (it == descriptors_.end()) return fail(9);
        auto& d = *it->second.file;
        if (!d.node) return fail(45); // ENOTSUP, non-vnode fd
        if (!d.node->directory) return fail(22);
        if (d.entries.empty()) list_directory(c.proc, d);
        const auto start = d.offset, total = c.x(2), buf = c.x(1);
        const bool extended = total >= 1024;
        const auto usable = total - (extended ? 4 : 0);
        const auto capacity = std::min<uint64_t>(usable, 128u << 20);
        uint64_t bytes = 0;
        while (d.offset < d.entries.size()) {
            const auto& e = d.entries[size_t(d.offset)];
            if (e.name.size() >= 1024) return fail(63);
            const uint16_t len = uint16_t(e.name.size());
            // DIRENT64_LEN in vnode_readdir64, sizeof(struct direntry)=1048.
            const uint16_t reclen = uint16_t((25u + len + 7u) & ~7u);
            if (reclen > capacity - bytes) {
                if (!bytes) return fail(22);
                break;
            }
            uint8_t record[1048]{};
            std::memcpy(record, &e.inode, 8);
            std::memcpy(record + 16, &reclen, 2);
            std::memcpy(record + 18, &len, 2);
            record[20] = e.fifo ? 1 : e.socket ? 12 : e.symlink ? 10 : e.directory ? 4 : 8; // DT_FIFO / DT_SOCK / DT_LNK / DT_DIR / DT_REG
            std::memcpy(record + 21, e.name.data(), len);
            if (buf > UINT64_MAX - bytes || !c.proc.mem.write(buf + bytes, record, reclen)) return fail(14);
            ++d.offset;
            bytes += reclen;
        }
        if (!c.proc.mem.store<uint64_t>(c.x(3), start)) return fail(14);
        if (extended && (buf > UINT64_MAX - usable ||
            !c.proc.mem.store<uint32_t>(buf + usable, d.offset == d.entries.size() ? 1 : 0))) return fail(14);
        return done(bytes);
    }
    // vfs_syscalls.c fstatat_internal: AT_SYMLINK_NOFOLLOW 0x20, AT_REALDEV 0x200
    // (no other device here), AT_FDONLY 0x400, AT_SYMLINK_NOFOLLOW_ANY 0x800.
    if (syscall == 470 && (uint32_t(c.x(3)) & ~0xe20u)) return fail(22);
    // sys_generic.c readv_uio copies the vectors before it looks at the
    // descriptor; dofileread makes one vector of the arguments of read.
    const bool scatter = syscall == 120 || syscall == 411;
    const bool positional = syscall == 153 || syscall == 414;
    const bool reads = syscall == 3 || syscall == 396 || positional || scatter;
    std::vector<GuestIoVec> into;
    uint64_t wanted = 0;
    if (scatter) {
        const auto count = uint32_t(c.x(2));
        if (!count || count > 1024) return fail(22); // UIO_MAXIOV
        into.resize(count);
        if (!c.proc.mem.read(c.x(1), into.data(), count * sizeof(GuestIoVec))) return fail(14);
        for (const auto& v : into) {
            if (v.size > INT64_MAX - wanted) return fail(22);
            wanted += v.size;
        }
    } else if (reads) {
        into.push_back({c.x(1), c.x(2)});
        wanted = c.x(2);
        if (wanted > INT32_MAX) return fail(22);
    }
    if (syscall == 338 || syscall == 340 || syscall == 470) {
        // stat64/lstat64, and vfs_syscalls.c fstatat64 -> fstatat_internal:
        // relative to dirfd, AT_SYMLINK_NOFOLLOW (0x20, fcntl.h) like lstat.
        const bool at = syscall == 470;
        const uint32_t at_flags = at ? uint32_t(c.x(3)) : 0;
        if (at_flags & 0x400) {
            const auto it = descriptors_.find(int(c.x(0)));
            if (it == descriptors_.end()) return fail(9);
            node = it->second.file->node;
            if (!node) return fail(22);
        } else {
            const bool follow = at ? !(at_flags & 0x820) : syscall == 338; // lstat64 does not follow
            const auto path = resolved(path_arg(c.x(at ? 1 : 0), at ? int(c.x(0)) : -2), follow, at_flags & 0x800);
            if (!path) return true;
            node = observed_pick ? observed_pick : lookup(c.proc, *path);
            if (!node) return fail(2);
        }
    } else {
        auto it = descriptors_.find(int(c.x(0)));
        if (it == descriptors_.end()) return fail(9);
        descriptor = &it->second;
        node = descriptor->file->node;
        if ((descriptor->file->necp || descriptor->file->queue) && reads) return fail(positional ? 29 : 6); // fo_no_read
        if ((descriptor->file->semaphore || descriptor->file->shm) && reads && !positional)
            return fail((descriptor->file->flags & 3) == 1 ? 9 : 6); // FREAD check then fo_no_read
        if (descriptor->file->pipe && reads) {
            auto file = descriptor->file;
            if (positional) return fail(29);
            if (file->pipe->fifo ? (file->flags & 3) == 1 : (file->flags & 3) != 0) return fail(9);
            size_t transferred = 0;
            const int error = pipe_io(c, *file, false, c.x(1), wanted, transferred, lock,
                                      scatter ? std::span<const GuestIoVec>(into) : std::span<const GuestIoVec>());
            return error ? fail(error) : done(transferred);
        }
        if (!node && !(syscall == 339 && (descriptor->file->pipe || descriptor->file->socket || descriptor->file->queue ||
                                         descriptor->file->shm)) &&
            syscall != 92 && syscall != 406 && syscall != 199) {
            const char* kind = descriptor->file->semaphore ? "POSIX semaphore" : descriptor->file->shm ? "POSIX shared memory" :
                               descriptor->file->queue ? "kqueue" : descriptor->file->necp ? "NECP" : "socket";
            return unsupported(std::string(kind) + " descriptor syscall " + std::to_string(syscall));
        }
    }
    if (syscall == 199) {
        // xnu-10002.81.5 vfs_syscalls.c lseek(): SEEK_SET 0 / SEEK_CUR 1 / SEEK_END 2
        // Non-vnode descriptors and FIFOs are ESPIPE before whence validation.
        if (!node || node->fifo) return fail(29);
        const int64_t offset = int64_t(c.x(1));
        int64_t base;
        switch (int(c.x(2))) {
        case 0: base = 0; break;
        case 1: base = int64_t(descriptor->file->offset); break;
        case 2: base = int64_t(node->size()); break;
        case 3: case 4:
            // SEEK_HOLE/SEEK_DATA call VNOP_IOCTL directly: vfs_support.c
            // err_ioctl on mounts without extent queries; randomdev.c
            // random_ioctl and mem.c mmioctl reject these with ENODEV.
            return fail(node->char_device ? 19 : 45);
        default: return fail(22);
        }
        if (offset > 0 && base > INT64_MAX - offset) return fail(84); // EOVERFLOW
        if (base + offset < 0) return fail(22);
        descriptor->file->offset = uint64_t(base + offset);
        return done(descriptor->file->offset);
    }
    if (reads) {
        // bsd/kern/sys_generic.c dofileread(): pread preserves descriptor
        // offset. A descriptor without FREAD (O_WRONLY, O_EXEC) is EBADF.
        if ((descriptor->file->flags & 3) == 1 || (descriptor->file->flags & 0x40000000u)) return fail(9);
        if (node->directory) return fail(21);
        const uint64_t offset = positional ? c.x(3) : descriptor->file->offset;
        if (int64_t(offset) < 0) return fail(22);
        if (node->char_device) {
            if ((descriptor->file->flags & 3) == 1) return fail(9);
            if (node->char_device == 3) return done(0); // mmrw: end of file
            if (node->char_device == 4) {
                static constexpr std::array<uint8_t, 4096> zeros{};
                for (const auto [address, count] : into)
                    for (uint64_t at = 0; at < count; at += zeros.size())
                        if (!c.proc.mem.write(address + at, zeros.data(), std::min<uint64_t>(zeros.size(), count - at))) return fail(14);
                return done(wanted);
            }
            // random_read generates at most 512 bytes per uiomove. Use the
            // Windows system CSPRNG, never a PRNG seed or cached file content.
            std::array<uint8_t, 512> bytes;
            for (const auto [address, count] : into) {
                for (uint64_t at = 0; at < count;) {
                    const size_t n = std::min<uint64_t>(bytes.size(), count - at);
                    if (BCryptGenRandom(nullptr, bytes.data(), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return fail(5);
                    if (!c.proc.mem.write(address + at, bytes.data(), n)) return fail(14);
                    at += n;
                }
            }
            return done(wanted);
        }
        const uint64_t size = node->size();
        uint64_t moved = 0;
        for (const auto [address, count] : into) {
            const uint64_t at = offset + moved, n = at >= size ? 0 : std::min<uint64_t>(count, size - at);
            if (n) {
                if (!c.proc.mem.check(address, n, kProtWrite)) return fail(14);
                node->read_bytes(at, c.proc.mem.ptr(address), n);
            }
            moved += n;
            if (n < count) break;
        }
        if (!positional) descriptor->file->offset += moved;
        return done(moved);
    }
    if (syscall == 338 || syscall == 339 || syscall == 340 || syscall == 470) {
        // bsd/sys/stat.h __DARWIN_STRUCT_STAT64; 144 bytes, 8-byte alignment.
        uint8_t stat[144] = {};
        auto put = [&](size_t at, auto value) { std::memcpy(stat + at, &value, sizeof value); };
        if (descriptor && descriptor->file->socket) {
            // xnu-10002.81.5 sys_socket.c::soo_stat: pending data excludes
            // ancillary messages. A half-closed reader remains readable while
            // it can still drain data. Other fields start at zero.
            auto& socket = *descriptor->file->socket;
            bool read_closed = false, write_closed = false;
            int64_t bytes = 0;
            int32_t block_size = socket.buffer_bytes[0];
            if (socket.domain == 1) {
                // uipc_usrreq.c::uipc_sense: one inode per endpoint. The stream's
                // configured capacity includes bytes charged to its peer queue.
                if (!socket.local_inode) socket.local_inode = next_inode_++;
                put(0, int32_t(-1)); // NODEV
                put(8, socket.local_inode);
                if (socket.local) {
                    const auto state = socket.local->state();
                    bytes = state.bytes;
                    read_closed = state.eof;
                    write_closed = state.broken;
                    block_size = int32_t(socket.local->capacity(true));
                }
            } else if (socket.domain == 2 || socket.domain == 30) {
                // uipc_socket2.c::pru_sense_null reports the send high-water mark.
                if (socket.host) {
                    const auto state = socket.host->state();
                    bytes = state.bytes;
                    read_closed = state.read_closed;
                    write_closed = state.write_closed;
                    if (socket.protocol != 6)
                        if (int error = socket.host->option(false, 0xffff, 0x1001, block_size)) return fail(error);
                }
            } else {
                return unsupported("fstat for socket domain " + std::to_string(socket.domain));
            }
            const uint16_t mode = 0140000 | ((!read_closed || bytes) ? 0444 : 0) | (write_closed ? 0 : 0222);
            put(4, mode);
            put(16, socket.uid); put(20, socket.gid);
            put(96, bytes); put(112, block_size);
        } else if (descriptor && descriptor->file->queue) {
            // xnu-10002.81.5 kern_event.c kqueue_stat (fstat64 only reaches it
            // through vn_stat's DTYPE_KQUEUE case): zeroed, S_IFIFO without
            // permission bits, st_size = kq_count, st_blksize = the latched
            // event ABI size (kevent_qos_s 72, kevent64_s 48, user64_kevent 32).
            // Kqueues belong to the kernel lock, taken before the fd table.
            auto queue = descriptor->file->queue;
            lock.unlock();
            const auto [pending, block] = c.proc.kernel.kqueue_stat(*queue);
            put(4, uint16_t(0010000));
            put(96, pending); put(112, block);
            return c.proc.mem.write(c.x(1), stat, sizeof stat) ? done() : fail(14);
        } else if (descriptor && descriptor->file->shm) {
            // xnu-10002.81.5 posix_shm.c pshm_stat: a zeroed stat64 with the
            // object's permission bits (no file type), owner and length.
            auto& shm = *descriptor->file->shm;
            std::lock_guard shm_lock(shm.mutex);
            put(4, uint16_t(shm.mode));
            put(16, shm.uid); put(20, shm.gid);
            put(96, int64_t(shm.length));
        } else if (!node) {
            // xnu-10002.81.5 sys_pipe.c pipe_stat: both ends report the reader's buffer.
            const auto& file = *descriptor->file;
            const auto& pipe = *file.pipe;
            put(4, uint16_t(0010660)); // S_IFIFO and user/group read/write
            put(8, file.pipe_inode);
            put(16, c.proc.euid()); put(20, c.proc.egid()); // pipe_stat: the caller's credential
            put(32, (file.flags & 3) ? pipe.created : pipe.read_time);
            put(48, pipe.write_time); put(64, pipe.write_time);
            const size_t size = pipe.reader_open ? pipe.used : 0;
            put(96, int64_t(size)); put(104, int64_t((size + pipe.bytes.size() - 1) / pipe.bytes.size()));
            put(112, int32_t(pipe.bytes.size()));
        } else {
            put(0, node->device);
            // Root-volume vnodes report the archive's type, permissions, owner and
            // mtime (S_IFLNK 0120000 for lstat of a link); others keep this mount's defaults.
            put(4, uint16_t(node->posix_mode()));
            put(6, uint16_t(node->directory ? 1 : node->links)); put(8, node->inode);
            put(16, node->uid); put(20, node->gid);
            // random_init allocates a major dynamically. This virtual devfs
            // assigns major 6 to its random driver, with XNU's minors 0 and 1.
            // The memory device is major 3 with minors 2 and 3.
            if (node->char_device) put(24, node->char_device > 2 ? (3u << 24) | (node->char_device - 1)
                                                                 : (6u << 24) | (node->char_device - 1));
            put(32, node->access_time.value_or(node->stat_time()));
            put(48, node->modification_time.value_or(node->stat_time()));
            put(64, node->stat_time(true));
            put(80, node->birth_time.value_or(node->stat_time())); // st_birthtimespec
            const uint64_t bytes = node->data_length();
            put(96, int64_t(bytes)); put(104, int64_t((bytes + 511) / 512));
            put(112, int32_t(16384));
            put(116, node->flags);
        }
        if (short_stat) { // sys/stat.h user64_stat: a 32-bit inode number and no birth time
            uint8_t old[120] = {};
            std::memcpy(old, stat, 4);
            std::memcpy(old + 4, stat + 8, 4);
            std::memcpy(old + 8, stat + 4, 4);
            std::memcpy(old + 12, stat + 16, 12);
            std::memcpy(old + 24, stat + 32, 48);
            std::memcpy(old + 72, stat + 96, 28);
            return c.proc.mem.write(c.x(syscall == 470 ? 2 : 1), old, sizeof old) ? done() : fail(14);
        }
        if (!c.proc.mem.write(c.x(syscall == 470 ? 2 : 1), stat, sizeof stat)) return fail(14);
        return done();
    }
    // bsd/kern/kern_descrip.c fcntl: descriptor and file-status flags, vnode path.
    const int cmd = int(c.x(1));
    if (cmd == 77 || cmd == 79) {
        // xnu-10002.81.5 kern_descrip.c F_GETPROTECTIONLEVEL and
        // F_GETDEFAULTPROTLEVEL require DTYPE_VNODE then VNOP_IOCTL
        // with fflag 0. fifo_ioctl returns without contacting either end,
        // random_ioctl/mmioctl reject unknown commands, and the mounts
        // without file protection use vfs_support.c err_ioctl.
        if (!node) return fail(9);
        if (node->fifo) return done(0);
        return fail(node->char_device ? 19 : 45);
    }
    if (cmd == 63 || cmd == 64) {
        // xnu-10002.81.5 kern_descrip.c F_{GET,SET}PROTECTIONCLASS:
        // only vnodes qualify. These mounts supply no va_dataprotect_class
        // or encryption keys (see getattrlist ATTR_CMN_DATA_PROTECT_FLAGS).
        if (!node) return fail(9);
        if (cmd == 64) {
            if (!node->data_volume || !(access_bits(c.proc, *node) & 2)) return fail(9);
        }
        return fail(45); // ENOTSUP on volumes without file protection.
    }
    if (cmd == 51 || cmd == 85) {
        // F_FULLFSYNC (51) persists; F_BARRIERFSYNC (85) only orders writes,
        // which the host file system already keeps (see fsync above).
        if (volume_ && node && node->data_volume) return flush_volume(node.get(), cmd == 51) ? done() : fail(5);
        // xnu-10002.81.5 kern_descrip.c F_BARRIERFSYNC retries F_FULLFSYNC
        // after VNOP_IOCTL returns ENOTSUP. Both use vfs_support.c::err_ioctl
        // on these virtual mounts, which have no block device to flush.
        return fail(node ? 45 : 9);
    }
    if ((cmd >= 90 && cmd <= 94) || (cmd >= 7 && cmd <= 10) || cmd == 66) {
        auto file = descriptor->file; // hold while sleeping, even after close/reuse
        const int error = record_lock(c, *file, cmd, lock);
        if (file.use_count() == 1) release_file_locks(*file, file.get());
        return error ? fail(error) : done();
    }
    if (cmd == 59 || cmd == 97 || cmd == 98) {
        // kern_descrip.c fcntl_nocancel: F_ADDSIGS and F_ADDFILESIGS_RETURN
        // copy in the 24-byte user_fsignatures prefix. No FREAD/FWRITE test.
        if (!node || (cmd == 98 && node->directory)) return fail(9);
        uint64_t args[3];
        if (!c.proc.mem.read(c.x(2), args, sizeof args)) return fail(14);
        const auto slice = args[0];
        auto& blobs = node->signatures;
        auto verified = cmd == 98 ? blobs.find(slice) : blobs.end();
        if (cmd != 98) {
            // ubc_cs_blob_get(CPU_TYPE_ANY): coverage, not equality, before
            // checking the size or touching fs_blob_start. -1 disables lookup.
            auto next = blobs.upper_bound(slice);
            if (slice != UINT64_MAX && next != blobs.begin()) {
                auto prev = std::prev(next);
                if (slice - prev->first < prev->second.end_offset) verified = prev;
            }
            if (verified == blobs.end() && args[2] > 40 * 1024 * 1024) return fail(7); // CS_MAX_BLOB_SIZE
            if (cmd == 59) {
                if (verified != blobs.end()) return done(); // no copyout for F_ADDSIGS
                std::vector<uint8_t> bytes;
                try { bytes.resize(args[2]); } catch (const std::bad_alloc&) { return fail(12); }
                if (args[2] && !c.proc.mem.read(args[1], bytes.data(), bytes.size())) return fail(14);
                VerifiedCode code{};
                std::string stop;
                const auto error = check_detached_signature(bytes, c.proc.static_trust_path,
                                                           c.proc.cryptex_trust_path, code, stop);
                if (!error) return unsupported("F_ADDSIGS: " + stop);
                if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[codesign] F_ADDSIGS %s offset=%llu size=%zu policy=%d\n",
                    node->path.c_str(), (unsigned long long)slice, bytes.size(), *error);
                if (*error) return fail(*error);
                // ubc_cs_blob_add: MAC precedes signed off_t coverage, UBC
                // existence and signer/overlap checks under the vnode lock.
                if (!code.end_offset || slice > INT64_MAX - code.end_offset) return fail(22);
                if (node->directory || node->symlink || node->char_device) return fail(2);
                if (next != blobs.end() && next->first < slice + code.end_offset) return fail(37); // EALREADY
                for (const auto& [base, other] : blobs)
                    if (other.detached_directory.empty()) return unsupported("F_ADDSIGS mixed embedded signer comparison");
                if (!node->shared_pages.empty()) return unsupported("F_ADDSIGS on shared file pages");
                blobs.emplace(slice, std::move(code));
                return done();
            }
            if (verified == blobs.end()) {
                if (node->directory) return fail(9);
                for (const auto& [base, other] : blobs)
                    if (!other.detached_directory.empty()) return unsupported("F_ADDFILESIGS_RETURN mixed detached signer comparison");
                if (node->mapped_bytes && node->path.starts_with(cache_directory))
                    return unsupported("adding a signature to a shared cache vnode");
                // Root-volume and unpacked bundle files are parsed in place
                // (mapped_bytes); written files are read into a copy.
                std::vector<uint8_t> signature_bytes;
                std::span<const uint8_t> file_bytes;
                if (node->storage || !node->shared_pages.empty()) {
                    signature_bytes.resize(node->size());
                    node->read_bytes(0, signature_bytes.data(), node->size());
                    file_bytes = signature_bytes;
                } else file_bytes = {node->data(), size_t(node->size())};
                // fs_file_start selects the slice of a universal file (ubc_cs_blob_add).
                auto parsed = macho::parse(file_bytes, true, slice);
                if (!parsed.image || parsed.image->slice_off != slice ||
                    parsed.image->code_signature.off != args[1] || parsed.image->code_signature.size != args[2])
                    return fail(85); // ubc_subr.c cs_validate_csblob -> EBADEXEC
                std::string why;
                // Hashing every page of a large framework takes 100 ms. The
                // bytes are a read-only volume's or this copy: the other
                // threads use the file system meanwhile (vnode lock only).
                const auto policy = c.proc.opts.signature_policy;
                const auto holder = node;
                lock.unlock();
                auto signature = verify_image_signature(*parsed.image, why, policy);
                lock.lock();
                if (const auto added = holder->signatures.find(slice); added != holder->signatures.end()) {
                    verified = added; // another thread attached the same blob meanwhile
                } else {
                    if (!signature) {
                        std::fprintf(stderr, "[codesign] %s: %s\n", holder->path.c_str(), why.c_str());
                        return fail(85);
                    }
                    verified = holder->signatures.emplace(slice, std::move(*signature)).first;
                    report_signature_pages(holder->path, verified->second);
                    if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[codesign] %s: %s %u pages\n",
                        holder->path.c_str(), verified->second.mismatches.empty() ? "verified" : "checked", verified->second.pages);
                }
            }
            if (!c.proc.mem.store<uint64_t>(c.x(2), verified->second.end_offset)) return fail(14);
            return done();
        }
        if (verified != blobs.end() && !verified->second.detached_directory.empty())
            return unsupported("F_CHECK_LV for a detached platform signature");
        // security/mac_file.c mac_file_check_library_validation dispatches to
        // 21D61 AMFI mpo_file_check_library_validation at 0xfffffff029043cf0.
        // Ordinary non-platform processes/libraries: a valid target csblob,
        // non-empty Team IDs and equality at 0xfffffff029043c40. No rights
        // or platform privileges inferred from a CMS with an unverified chain.
        // xnu-10002.81.5 kern_cs.c cs_require_lv combines global LV and
        // process CS_REQUIRE_LV. In the development profile both are disabled.
        if (c.proc.opts.signature_policy == SignaturePolicy::Development) return done();
        const char* why = nullptr;
        if (verified == node->signatures.end()) why = "mapped file has no verified CodeDirectory";
        else if (verified->second.team.empty()) why = "mapped file has no Team ID";
        else if (!c.proc.executable_signature || c.proc.executable_signature->team.empty())
            why = "mapping process has no Team ID";
        else if (verified->second.team != c.proc.executable_signature->team)
            why = "mapping process and mapped file have different Team IDs";
        if (why) {
            if (args[1] && args[2]) {
                std::string message(why);
                message.resize(std::min<uint64_t>(message.size(), args[2] - 1));
                if (!c.proc.mem.write(args[1], message.c_str(), message.size()+1)) return fail(14);
            }
            return fail(1); // 21D61 policy returns EPERM
        }
        return done();
    }
    if (cmd == 95) {
        // xnu-10002.81.5 kern_descrip.c::fcntl_nocancel F_SETCONFINED.
        // FG_CONFINED is immutable and lives on the shared fileglob.
        if (!int32_t(c.x(2))) return fail(1);
        if (!descriptor->file->confined) {
            if (descriptor->file.use_count() != 1) return fail(35); // EAGAIN before FP_CLOFORK
            if (!(descriptor->fd_flags & 2)) return fail(9);
            descriptor->file->confined = true;
        }
        return done();
    }
    if (cmd == 96) return done(descriptor->file->confined);
    if (cmd == 1) return done(descriptor->fd_flags & 1); // kern_descrip.c F_GETFD exposes FP_CLOEXEC
    if (cmd == 2) {
        if (descriptor->guard_flags && !(c.x(2) & 1)) return guard_fault(c, FdGuard::NoCloexec, int(c.x(0)));
        descriptor->fd_flags = (descriptor->fd_flags & ~1u) | (uint32_t(c.x(2)) & 1);
        return done();
    }
    if (cmd == 3) return done(descriptor->file->flags);
    if ((cmd == 5 || cmd == 6) && descriptor->file->socket) {
        // kern_descrip.c F_GETOWN/F_SETOWN use so_pgid, initially zero.
        // uipc_socket2.c sowakeup only sends SIGIO for a nonzero owner.
        if (cmd == 6 && int32_t(c.x(2)) != 0) return unsupported("socket SIGIO owner delivery");
        return done();
    }
    if (cmd == 4 && (node || descriptor->file->socket || descriptor->file->pipe || descriptor->file->queue)) {
        // kern_descrip.c::fcntl_nocancel (F_SETFL) replaces only FCNTLFLAGS.
        // An async socket with so_pgid=0 has no SIGIO recipient. Nonzero owner
        // registration remains explicit until signal delivery is implemented.
        constexpr uint32_t mutable_flags = 4 | 8 | 0x40 | vnode_sync_flags;
        if ((c.x(2) & 0x40) && descriptor->file->pipe) return unsupported("pipe fcntl FASYNC");
        auto& flags = descriptor->file->flags;
        flags = (flags & ~mutable_flags) | (uint32_t(c.x(2)) & mutable_flags);
        if (descriptor->file->pipe) descriptor->file->pipe->changed.notify_all();
        // vn_ioctl accepts FIONBIO for files, and kqueue_ioctl has no commands.
        return descriptor->file->queue ? fail(25) : done();
    }
    switch (cmd) {
    case 44: case 45: case 48: case 55: case 62: case 70: case 76: case 101:
        // F_RDADVISE, F_RDAHEAD, F_NOCACHE, F_GLOBAL_NOCACHE, F_NODIRECT, F_SETBACKINGSTORE,
        // F_SINGLE_WRITER, F_SPECULATIVE_READ only change how a file is cached.
        return node ? done() : fail(9);
    case 84: // F_RECYCLE: a release kernel refuses a process that has not asked for rapid aging (kern.rage_vnode)
        return fail(1);
    case 42: { // F_PREALLOCATE, fstore_t. The space is taken when it is written.
        struct { uint32_t flags; int32_t mode; int64_t offset, length, allocated; } store;
        if (!node) return fail(9);
        if (!c.proc.mem.read(c.x(2), &store, sizeof store)) return fail(14);
        if (!(descriptor->file->flags & 3)) return fail(9);
        if (node->directory || (store.mode != 3 && store.mode != 4)) return fail(22);
        if (store.offset || store.length < 0) return fail(22);
        const auto space = data_volume_space(volume_directory_);
        store.allocated = 0;
        if (space && uint64_t(store.length) > space->free) return c.proc.mem.write(c.x(2), &store, sizeof store) ? fail(28) : fail(14);
        store.allocated = (store.length + 4095) & ~int64_t(4095);
        return c.proc.mem.write(c.x(2), &store, sizeof store) ? done() : fail(14);
    }
    case 99: { // F_PUNCHHOLE, fpunchhole_t
        struct { uint32_t flags, reserved; int64_t offset, length; } hole;
        if (!node) return fail(9);
        if (!c.proc.mem.read(c.x(2), &hole, sizeof hole)) return fail(14);
        if (!(descriptor->file->flags & 3)) return fail(9);
        if (node->directory || hole.flags || hole.reserved || hole.offset < 0 || hole.length <= 0 || ((hole.offset | hole.length) & 4095)) return fail(22);
        const std::vector<uint8_t> zero(1 << 16);
        const uint64_t end = std::min<uint64_t>(uint64_t(hole.offset) + uint64_t(hole.length), node->size());
        prepare_file(*node);
        save_names_before_write(*node);
        for (uint64_t at = uint64_t(hole.offset); at < end; at += zero.size())
            node->write_bytes(at, zero.data(), std::min<uint64_t>(zero.size(), end - at));
        post_vnode(*node, 2);
        return done();
    }
    case 73: case 74: { // F_SETNOSIGPIPE, F_GETNOSIGPIPE
        auto& flag = descriptor->file->socket ? descriptor->file->socket->no_sigpipe : descriptor->file->no_sigpipe;
        if (cmd == 74) return done(flag);
        flag = int32_t(c.x(2)) != 0;
        return done();
    }
    }
    if (cmd == 50 || cmd == 102) { // F_GETPATH, F_GETPATH_NOFIRMLINK
        if (!node) return fail(9); // kern_descrip.c F_GETPATH requires DTYPE_VNODE
        if (!c.proc.mem.write(c.x(2), node->path.c_str(), node->path.size() + 1)) return fail(14);
        return done();
    }
    return unsupported("fcntl command " + std::to_string(cmd));
} catch (const DataFile::PickError& e) {
    result(c, e.error, true);
    return true;
} catch (const std::exception& e) {
    c.fault("descriptor syscall " + std::to_string(syscall) + ": " + e.what(), c.pc() - 4, 0);
    return true;
}
}
