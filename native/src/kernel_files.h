// Kernel vnodes and descriptor table for the route B guest filesystem.
#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <set>
#include <span>
#include <stop_token>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "code_signature.h"
#include "kqueue.h"
#include "necp_client.h"
#include "host_network.h"
#include "socket_info.h"
#include "local_stream.h"
#include "dns_service.h"
#include "data_file.h"
namespace ipa {
// Darwin user64_iovec in bsd/sys/uio_internal.h.
struct GuestIoVec { uint64_t address, size; };
class Cpu;
class FilePage;
struct Port;
struct Process;
struct MemoryEntryBacking;
// xnu-10002.81.5 bsd/kern/posix_shm.c pshm_info: a named shared memory
// object (IpcDomain::posix_shm), retained by its name until shm_unlink and by
// open descriptors.
struct PosixShm {
    uint32_t mode = 0, uid = 0, gid = 0;
    std::mutex mutex;
    bool allocated = false; // PSHM_ALLOCATED: the one ftruncate sized it
    uint64_t length = 0;
    std::shared_ptr<MemoryEntryBacking> backing;
};
class KernelFiles {
public:
    // A task started on behalf of another one (an XPC service, a launchd
    // job) lives in the file system of that task: `shared` is its files.
    explicit KernelFiles(KernelFiles* shared = nullptr);
    ~KernelFiles();
    // Run `install` once for this file system; later callers get its result.
    bool install_system_files(const std::function<bool()>& install);
    bool has_file(const std::string& path);
    // xnu-10002.81.5 kern_descrip.c fileports: a Mach port that holds an open
    // file (the fileglob) of this file system. `file` and `space` are that
    // open file and its file system, kept by the port.
    // fileport_reference: errno, or -1 for a descriptor guarded against it.
    int fileport_reference(int fd, std::shared_ptr<void>& file, std::shared_ptr<void>& space, std::string& unsupported);
    int fileport_descriptor(const std::shared_ptr<void>& file, const std::shared_ptr<void>& space, int& fd,
                            std::string& unsupported);
    // Drops a reference from any thread, whatever locks it holds.
    static void fileport_release(std::shared_ptr<void> file, const std::shared_ptr<void>& space);
    bool open_data_volume(Process&, const std::filesystem::path&, std::string& home, std::string& error);
    bool save_data_volume();
    // Retain the vnode behind a readable fd. The reader keeps working after
    // close/unlink and performs bounded positional reads under the VFS lock.
    std::function<bool(uint64_t, std::span<uint8_t>)> file_reader(int fd, uint64_t& size);
    bool handle(Cpu&, int64_t syscall);
    std::string bundle_root, executable_path;
    std::string working_directory(); // chdir; launchd starts a process in /
    // The file mode creation mask (umask) a new process starts with: its
    // parent's, or a launchd job's Umask.
    void set_creation_mask(uint32_t mask) { creation_mask_ = mask & 07777; }
    // A launchd job's RLIMIT_NOFILE, set by root before the job runs. False
    // when setrlimit would refuse it (soft above hard: EINVAL).
    bool set_launch_nofile_limits(std::optional<uint64_t> soft, std::optional<uint64_t> hard);
    // Sandbox policy call 12 (sandbox_passthrough_access): the errno of
    // vnode_authorize on the descriptor's vnode, or on its parent.
    int passthrough_access(Process&, uint64_t fd, uint64_t flags);
    struct ExtensionFile {
        std::string path;
        uint32_t device;
        uint64_t inode;
        bool exists;
    };
    int canonical_extension_path(Cpu&, const std::string& path, ExtensionFile&);
    // proc_info.h vnode_info_path of a file. False: no such file.
    static constexpr size_t kPathInfo = 1176;
    bool path_information(Process&, const std::string& path, uint8_t* out);
    void add_file(std::string path, std::vector<uint8_t> bytes, const VerifiedCode* signature = nullptr,
                  uint64_t slice_offset = 0);
    bool add_system_symlink(const std::string& path, std::string target);
    bool set_system_file_mode(const std::string& path, uint32_t mode, uint32_t owner, uint32_t group);
    std::optional<std::vector<uint8_t>> read_system_executable(Process&, const std::string& path, std::string& resolved);
    void record_system_signature(const std::string& resolved, const VerifiedCode&, uint64_t slice_offset);
    std::shared_ptr<Kqueue> get_kqueue(int fd);
    int get_necp_read_source(uint64_t fd, std::shared_ptr<NecpReadSource>& source);
    int get_pipe_token(uint64_t fd, std::shared_ptr<uint8_t>& token);
    struct PipeEvent { int64_t bytes; bool eof, ready; uint64_t sequence; };
    std::optional<PipeEvent> pipe_event(uint64_t fd, const std::shared_ptr<uint8_t>& token,
                                        bool writing, int64_t watermark);
    int watch_vnode(uint64_t fd, uint32_t mask, std::shared_ptr<VnodeWatch>& watch);
    int descriptor_capacity();
    struct FdInfo { int32_t fd; uint32_t type; }; // bsd/sys/proc_info.h proc_fdinfo
    // Only 'output' holds a completed ABI payload. The other fields are diagnostics.
    struct ProcFdSocketInfoSnapshot {
        uint32_t open_flags, status, guard_flags;
        int domain, type, protocol;
        bool bound, host;
        std::optional<HostSocket::State> transport;
        std::optional<socket_abi::FdInfo> output;
        std::array<int16_t, 2> timeout_ticks; // send, receive
    };
    int proc_fd_socketinfo_snapshot(int32_t fd, ProcFdSocketInfoSnapshot& snapshot);
    bool watches_routes() const { return route_watch_.load(); }
    bool descriptor_list(size_t limit, std::vector<FdInfo>& result);
    int descriptor_limit();
    void stop_lock_waits() { file_wait_stop_.request_stop(); }
    void stop_network();
    int get_socket_token(const Process&, uint64_t fd, std::shared_ptr<uint8_t>& token,
                         std::shared_ptr<uint8_t>* new_read_note = nullptr);
    struct SocketEvent { int64_t bytes; bool eof, ready; uint64_t sequence; int error; };
    std::optional<HostSocket::State> socket_state(uint64_t fd, const std::shared_ptr<uint8_t>& token);
    std::optional<SocketEvent> socket_event(uint64_t fd, const std::shared_ptr<uint8_t>& token,
                                          bool writing, int64_t watermark);
    static constexpr int max_files_per_process = 1024;
    // access: the O_ACCMODE of oflag. The descriptor is close-on-exec.
    int open_shm(const std::shared_ptr<PosixShm>&, uint32_t access);
    int open_semaphore(const std::shared_ptr<Port>& port, uint32_t access);
    std::shared_ptr<Port> semaphore_fd(int fd, bool close);
private:
    struct OpenFile;
    struct Node;
    struct VolumeStore;
    struct ResolvedParent { std::string path, target; int links = 0; };
    // One file system: the names, their vnodes and the data volume, under
    // one lock. Every task of it has its own descriptors and directory.
    struct Namespace {
        Namespace();
        ~Namespace();
        std::mutex mutex;
        std::condition_variable_any changed;
        std::vector<std::weak_ptr<OpenFile>> route_listeners;
        std::map<uint32_t, std::weak_ptr<OpenFile>> control_units;
        uint64_t next_socket_object = 1;
        // tcp_cache.c mptcp_version_cache_key_src_init: address, not port.
        std::map<std::vector<uint8_t>, std::shared_ptr<std::chrono::steady_clock::time_point>> mp_retry;
        uint64_t route_generation = 0;
        std::map<std::string, std::shared_ptr<Node>> nodes;
        std::set<std::string> paths;
        bool system_symlinks = false;
        ResolvedParent resolved_parent;
        std::vector<std::weak_ptr<Node>> mapped_files;
        std::map<std::string, uint64_t> inode_numbers;
        uint64_t next_inode = 1;
        std::unique_ptr<VolumeStore> volume;
        std::filesystem::path volume_directory;
        std::mutex system_mutex;
        std::optional<bool> system_files;
        // Open files whose last reference went while the lock was not
        // available; the next system call finishes their close.
        std::mutex retired_mutex;
        std::vector<std::shared_ptr<OpenFile>> retired;
        std::atomic<bool> has_retired{false};
        void finish_close(std::shared_ptr<OpenFile> file); // lock held
    };
    std::shared_ptr<Namespace> namespace_;
    std::unique_ptr<VolumeStore>& volume_ = namespace_->volume;
    std::filesystem::path& volume_directory_ = namespace_->volume_directory;
    // add_file with the lock held.
    void finish_retired(); // lock held
    void add_node(std::string path, std::vector<uint8_t> bytes, const VerifiedCode* signature = nullptr,
                  uint64_t slice_offset = 0);
    void dirty_path(const std::string&);
    // Marks every name of a vnode with several (hard links) for saving.
    void dirty_names(const Node&);
    // A name of a vnode went away: count it, and move the primary name.
    void drop_name(const std::shared_ptr<Node>&, const std::string& removed);
    bool flush_volume(Node* only = nullptr, bool durable = true);
    void remove_unused(bool has_backup);
    struct FileLock {
        uint64_t begin, end; // half-open; UINT64_MAX for an open-ended range
        const void* owner; // the open description (OFD locks, flock), or the process (POSIX locks)
        int32_t pid;
        int16_t type;
    };
    struct Node {
        std::string path;
        std::string payload;
        std::shared_ptr<DataFile> storage;
        std::vector<uint8_t> bytes;
        std::map<uint64_t, std::shared_ptr<FilePage>> shared_pages;
        // The size MAP_SHARED views fault against (ubc_setsize_ex), from the
        // first shared mapping on.
        std::shared_ptr<std::atomic<uint64_t>> eof;
        const uint8_t* mapped_bytes = nullptr;
        uint64_t mapped_size = 0;
        uint64_t inode = 0, created_ns = 0, changed_ns = 0;
        std::optional<std::array<int64_t, 2>> birth_time; // explicit ATTR_CMN_CRTIME (user64_timespec)
        std::optional<std::array<int64_t, 2>> access_time, modification_time;
        uint32_t device = 1;
        bool directory = false;
        uint8_t random_device = 0; // devfs random=1, urandom=2
        // Root volume (rootfs.tar) metadata; mode 0 = this mount's defaults (0444/0555, 501:501).
        bool symlink = false;
        std::string link;
        uint32_t mode = 0, uid = 501, gid = 501;
        int64_t mtime = 0;
        bool from_root = false;
        bool from_system_image = false; // supplemental regular file with verified APFS permissions
        bool data_volume = false; // writable data volume (/private/var); mode/uid/gid are real
        // Names of this vnode (link(2) on the data volume); every name maps
        // to this node, and path is one of them (the primary).
        uint16_t links = 1;
        std::vector<FileLock> locks;
        std::map<std::string, std::vector<uint8_t>> xattrs;
        std::vector<std::weak_ptr<VnodeWatch>> watchers;
        std::map<uint64_t, VerifiedCode> signatures; // UBC blobs, keyed by slice base
        bool signatures_invalid = false;
        std::shared_ptr<uint8_t> active_files; // one reference per data-volume fileglob
        const uint8_t* data() const { return mapped_bytes ? mapped_bytes : bytes.data(); }
        void read_bytes(uint64_t offset, uint8_t* out, uint64_t length) const;
        void write_bytes(uint64_t offset, const uint8_t* in, uint64_t length);
        bool resize_bytes(uint64_t length);
        uint64_t size() const { return storage ? storage->size() : mapped_bytes ? mapped_size : bytes.size(); }
        uint32_t posix_mode() const;
        uint64_t data_length() const { return symlink ? link.size() : size(); }
        std::array<int64_t, 2> stat_time(bool change = false) const;
        void mark_modified();
    };
    void prepare_file(Node&);
    struct Socket {
        Socket(int family, int kind, const Process&);
        void update_owner(const Process&);
        int domain, type;
        uint32_t uid, gid; // so_cred at socket creation
        int protocol = -1; // selected Internet protocol, including socket(..., 0)
        // tcp_usrreq.c tcp_attach and uipc_socket2.c soreserve. Offline and host
        // sockets share these guest thresholds, never the Winsock defaults.
        std::array<int32_t, 2> tcp_low{2048, 1};
        std::array<bool, 2> tcp_user_size{};
        uint64_t local_inode = 0;
        std::shared_ptr<HostSocket> host;
        std::shared_ptr<Multipath> mp;
        std::shared_ptr<LocalStream> local;
        std::shared_ptr<NecpSocketFlow> necp; // SO_NECP_CLIENTUUID
        bool bound = false;                   // by the app, not by connect
        int route_protocol = 0;
        uint32_t route_bytes = 0; // queued data, excluding route_src (sb_cc - sb_ctl)
        std::unique_ptr<ControlEndpoint> control;
        uint64_t control_sequence = 0;
        std::deque<std::vector<uint8_t>> control_replies;
        uint32_t options = 0;
        bool defunct_ok = domain != 1; // uipc_socket.c::socreate_internal marks PF_LOCAL SOF_NODEFUNCT
        bool no_delay = false, no_sigpipe = false, dont_fragment = false;
        // uipc_usrreq.c::unp_attach uses different limits for local datagrams.
        std::array<int32_t, 2> buffer_bytes{domain != 1 ? 131072 : type == 2 ? 2048 : 8192,
                                            domain != 1 ? 131072 : type == 2 ? 4096 : 8192};
        std::array<std::array<int64_t, 2>, 2> timeouts{};    // send, receive: user64_timeval
        std::array<int32_t, 2> linger{};                     // struct linger
        std::map<std::pair<int, int>, int32_t> other_options; // keepalive timing and IPv6, kept for getsockopt
        uint8_t tos = 0, ttl = 64; // tcp_subr.c::tcp_newtcpcb, netinet/ip.h IPDEFTTL
        // uipc_socket.c: last owner is independent of so_cred and SOF_DELEGATED.
        struct Owner {
            uint32_t pid;
            uint64_t unique_id;
            std::array<uint8_t, 16> uuid;
        };
        Owner last;
        std::optional<Owner> delegate;
        uint32_t persona = UINT32_MAX; // sys/persona.h PERSONA_ID_NONE
    };
    struct DirectoryEntry { std::string name; uint64_t inode; bool directory; bool symlink = false; };
    struct Pipe {
        // xnu-10002.81.5 sys_pipe.c::choose_pipespace and bsd/sys/pipe.h.
        static constexpr size_t capacity = 16384, max_capacity = 65536, atomic_write = 512;
        std::vector<uint8_t> bytes = std::vector<uint8_t>(capacity);
        static std::array<int64_t, 2> now();
        std::array<int64_t, 2> created = now(), read_time = created, write_time = created;
        size_t head = 0, used = 0;
        bool reader_open = true, writer_open = true;
        uint64_t sequence = 0;
        std::condition_variable_any changed;
    };
    // R_OK 4, W_OK 2, X_OK 1 of the node's permission bits for the process's
    // credentials (vnode_authorize's POSIX fallback), before mount checks.
    static uint32_t access_bits(const Process&, const Node&);
    // The same with the mounts applied: only the data volume is writable.
    static uint32_t user_access(const Process&, const Node&);
    std::vector<uint8_t> vnode_attributes(const Process&, const Node&, const uint32_t* attrs, uint64_t options,
                                          uint64_t capacity);
    struct OpenFile {
        std::shared_ptr<Node> node;
        uint64_t offset = 0;
        uint32_t flags = 0;
        std::shared_ptr<Kqueue> queue;
        std::vector<DirectoryEntry> entries;
        std::shared_ptr<Port> semaphore;
        std::shared_ptr<PosixShm> shm; // flags & 3 is then the O_ACCMODE of shm_open
        std::shared_ptr<NecpDescriptor> necp;
        bool confined = false, no_sigpipe = false;
        std::optional<Socket> socket;
        std::shared_ptr<Pipe> pipe;
        int output_stream = 0; // host capture destination, survives guest dup and redirection
        uint64_t pipe_inode = 0;
        std::shared_ptr<uint8_t> vnode_use;
    };
    struct Descriptor {
        std::shared_ptr<OpenFile> file;
        uint32_t fd_flags = 0;
        std::shared_ptr<NecpReadSource> read_source;
        uint64_t guard = 0;
        uint32_t guard_flags = 0;
        std::shared_ptr<uint8_t> vnode_token;
        std::shared_ptr<uint8_t> pipe_token;
        std::shared_ptr<uint8_t> socket_token;
    };
    int record_lock(Cpu&, OpenFile&, int command, std::unique_lock<std::mutex>&);
    int whole_file_lock(Cpu&, OpenFile&, uint32_t operation, std::unique_lock<std::mutex>&);
    bool broken_pipe(Cpu&, std::unique_lock<std::mutex>&);
    int pipe_io(Cpu&, OpenFile&, bool writing, uint64_t address, size_t length,
                  size_t& transferred, std::unique_lock<std::mutex>&, std::span<const GuestIoVec> vectors = {});
    void release_file_locks(OpenFile&, const void* owner);
    int ready_events(int fd, const Process* poll_owner = nullptr) const;
    int wait_ready(const std::function<int()>& scan, int64_t timeout_ns, std::unique_lock<std::mutex>&, int& error);
    bool poll_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&);
    bool socket_attribution(Cpu&, bool set, std::unique_lock<std::mutex>&);
    bool network_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&,
                      std::optional<uint32_t> accept_capacity);
    bool local_socket_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&);
    bool route_socket_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&);
    bool control_socket_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&);
    void fill_control_info(const Descriptor&, ProcFdSocketInfoSnapshot&) const;
    void ensure_network(Process&);
    std::unique_ptr<HostNetwork> network_;
    std::unique_ptr<DnsService> dns_;
    std::atomic<bool> route_watch_{false};
    uint64_t readiness_generation_ = 0;
    std::condition_variable_any& file_locks_changed_ = namespace_->changed;
    std::stop_source file_wait_stop_;
    std::string directory_ = "/";
    uint32_t creation_mask_ = 022;
    bool extended_call(Cpu&, int64_t syscall);
    int next_fd(int minimum = 0) const; // caller holds mutex_
    static void prepare_descriptor(Descriptor&);
    int allocate_fd(Descriptor descriptor, int minimum = 0);
    std::mutex& mutex_ = namespace_->mutex;
    std::map<std::string, std::shared_ptr<Node>>& nodes_ = namespace_->nodes;
    std::set<std::string>& namespace_paths_ = namespace_->paths; // the keys of nodes_ that do not come from the root volume
    bool& has_system_symlinks_ = namespace_->system_symlinks;
    // The directory resolve() walked to last, until something changes the names.
    ResolvedParent& resolved_parent_ = namespace_->resolved_parent;
    std::vector<std::weak_ptr<Node>>& mapped_files_ = namespace_->mapped_files;
    std::map<int, Descriptor> descriptors_;
    // xnu bsd/sys/filedesc.h NDFILE at exec. Written under mutex_; read
    // without it by proc_pidinfo of another process (pbi_nfiles).
    std::atomic<int> descriptor_capacity_ = 25;
    std::array<uint64_t, 2> nofile_limits_{256, INT64_MAX}; // soft and hard at exec
    std::map<std::string, uint64_t>& inode_numbers_ = namespace_->inode_numbers;
    uint64_t& next_inode_ = namespace_->next_inode;
    uint64_t inode_for(const std::string&);
    std::map<std::string, DirectoryEntry> directory_children(const Process&, const std::string& path);
    void list_directory(Process&, OpenFile&);
    std::shared_ptr<Node> lookup(Process&, const std::string& path);
    // xnu namei-style resolution through root-volume symlinks. Returns the
    // canonical path, or errno via `error` (ENOENT, ENOTDIR, ELOOP).
    std::optional<std::string> resolve(Process&, const std::string& path, bool follow_last, bool deny_links, int& error);
    bool virtual_owns(Process&, const std::string& path);
    int map_with_linking(Cpu&, std::string& stop);
};
}
