// Darwin kernel layer for route B (real system libraries in the guest).
//
// The guest enters the kernel with `svc #0x80`: signed w16 >= 0 is a BSD syscall,
// w16 < 0 a Mach trap. Only what has been implemented and checked against
// xnu-10002 is handled; everything else fails explicitly (Cpu::CallSVC).
//
// Mach IPC model (per-task name space, shared port queues):
//   - a port name maps to an Entry holding rights on a Port: receive,
//     send references, send-once references, or a port set;
//   - Ports keep a FIFO message queue; receivers block with a timeout and
//     wake on send or process exit;
//   - messages to kernel-object ports (task, host, thread) are handled as
//     MIG requests on the host (mig.cpp) and the reply is queued on the
//     reply port, as xnu's ipc_kobject_server does.
#pragma once

#include <array>
#include "../guest/shim/slot_bridge.h"
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include "ipc_mutex.h"
#include <optional>
#include <set>
#include <string>
#include <future>
#include <thread>
#include <vector>
#include "guest_memory.h"
#include "launchd_domain.h"
#include "wait_set.h"
#include "kqueue.h"
#include "exception_action.h"
#include "surface_memory.h"
#include "shared_event.h"
#include "../guest/shim/pointer_bridge.h"
#include "../guest/shim/gamepad_bridge.h"
#include "../guest/shim/text_bridge.h"

namespace ipa {

// XNU 10002.81.5 mach/arm/thread_status.h get_saved_state_svc_number:
// only the first word of x16 counts; never rewrite the saved register.
inline int32_t arm64_svc_number(uint64_t x16) { return int32_t(uint32_t(x16)); }


// kern/host.c host_kernel_version and bsd/kern/kern_sysctl.c KERN_VERSION.
inline constexpr char kKernelVersion[] = "Darwin Kernel Version 23.3.0: ipa-runner";

class Cpu;
class GuestThread;
class HostSchedule;
class HostLoan;
class GuestMemory;
struct MemoryEntryBacking;
struct PosixShm;
struct WorkInterval;
struct DeviceTreeEntry;
class DeviceTree;
class Kernel;
struct Process;

// Optional workloop diagnostics shared by kevent and the worker/lifecycle
// paths.  The context is inert unless IPA_TRACE_WORKLOOP=1; it carries no
// guest data; queue state is sampled only while Kernel::mutex_ is held.
struct WorkloopTraceContext {
    uint64_t call_id = 0;
    uint32_t pid = 0;
    uint64_t id = 0;
    uint32_t raw_flags = 0;
    bool enabled = false;
    bool dump = false;
};

enum class WorkloopTraceKind : uint8_t {
    lookup, change, wait_begin, wait_end, map_insert, map_erase,
    call_enter, call_exit, create, destroy, bind, unbind
};
void trace_workloop_lifecycle(WorkloopTraceKind kind, uint32_t pid, uint64_t id,
                              const Kqueue* queue, uint64_t tid,
                              uint32_t index = 0, int result = 0);

enum class PortKind { Task, Host, Thread, Receive, Reply, Clock, Semaphore, Bootstrap, Voucher, Timer, MainDevice, IOIterator, IOSurfaceRoot, IOSurfaceConnection, BackBoardDisplay, PowerSources, TaskName, MemoryEntry, TaskIdentityToken, IOSurfaceSendRight, IOAccelerator, VideoToolboxDriver, VideoToolboxConnection, WorkInterval, FilePort,
                      RegistryEntry, IOAudio2Device, IOAudio2Connection, MobileFramebuffer,
                      MobileFramebufferConnection, IOMedia, IOSurfaceSharedEvent, KeyStore, KeyStoreConnection, CaptureDriver,
                      IOSurfaceMemoryPool };
// A PortKind::Host port whose object is this is the host_priv port
// (IKOT_HOST_PRIV); host_t routines take either (convert_port_to_host).
constexpr uint64_t kHostPrivObject = 1;

// xnu-10002.81.5 kern/task_ident.c: proc_ident is a value snapshot; an
// identity token deliberately does not retain the task or BSD process.
struct TaskIdentity { uint64_t unique_id; uint32_t pid, pid_version; };

// 21D61 IOSurface is shared by IOSurfaceClient mappings and independent
// IOSurfaceSendRight wrappers. No object field is a pointer into one task.
struct SurfaceObject {
    std::shared_ptr<SurfaceStorage> storage;
    std::array<uint8_t, 0xa68> description{};
    uint32_t id = 0, seed = 0, write_unlocks = 0;
    uint32_t device_map_cache_attribute = 0, purgeable = 0, ledger_owner = 0;
    uint32_t ycbcr_matrix = 0; // 21D61 IOSurface +0xbc (selector 5)
    std::optional<TaskIdentity> ledger_owner_identity;
    int32_t ledger_tag = 0;
    bool no_footprint = false;
    std::string name;
    uint32_t attachment_generation = 0;
    struct Attachment {
        std::vector<uint8_t> bytes;
        std::vector<size_t> references;
        size_t object_count;
    };
    std::map<std::string, Attachment> attachments;
    uint32_t attachments_size = 8;
};

struct SurfaceSendRight {
    std::shared_ptr<SurfaceObject> surface;
    bool holds_use = false;
    ~SurfaceSendRight();
};

struct Port;
class VideoToolboxConnection;
class IOAudio2Device;
struct SendPossibleRequest {
    uint32_t name;
    std::shared_ptr<Port> notify;
    bool armed;
    bool dead_name_uref = false;
    // MACH_NOTIFY_DEAD_NAME (no IPR_SOR_SPREQ_MASK): fires only on port death.
    bool dead_name_only = false;
};
// xnu-10002.81.5 bank/bank_types.h: immutable proc_persona_info captured at
// bank_task_alloc_init. Objects retained in a message outlive the sender.
struct BankTask {
    uint64_t unique_pid;
    int32_t pid;
    uint32_t flags, pid_version, persona_id, uid, gid;
    std::array<uint8_t, 16> uuid;
};
static_assert(sizeof(BankTask) == 48);
using BankTaskRef = std::shared_ptr<const BankTask>;
struct BankValue {
    // No holder = BANK_DEFAULT_TASK_VALUE; a single task in all five roles
    // represents BANK_TASK. Other tuples identify a BANK_ACCOUNT.
    BankTaskRef holder, merchant, originator, proximate, group;
    bool operator==(const BankValue&) const = default;
    bool is_task() const {
        return holder && holder == merchant && holder == originator && holder == proximate && holder == group;
    }
};
// A managed receive right belongs to the check-in reply while in transit,
// then to its name in the guest space. Discarding either ends the check-in.
struct ServiceCheckin {};
struct MigCall;
struct MachMessage {
    // xnu-10002.81.5 ipc_kmsg_init_trailer(TASK_NULL), mach/message.h
    // KERNEL_{AUDIT,SECURITY}_TOKEN_VALUE. User sends replace both on copyin.
    std::array<uint32_t, 8> audit{};
    std::array<uint32_t, 2> security{0, 1};
    struct PortDescriptor { size_t offset; std::shared_ptr<Port> port; std::shared_ptr<HostLoan> loan; };
    std::vector<PortDescriptor> rights;
    std::shared_ptr<Port> header_reply; // ordinary user message, right in transit
    // Normal send rights in a user message live until copyout or disposal.
    bool holds_destination_send = false, holds_reply_send = false;
    // The header's reply right is a send-once right (destroying it notifies).
    bool holds_reply_once = false;
    bool preallocated = false; // the one message that a timer port has
    std::shared_ptr<Port> voucher;
    std::shared_ptr<Port> service_right; // descriptor at offset 28 in a launchd reply or kernel PD notification
    std::shared_ptr<ServiceCheckin> service_checkin;
    std::vector<uint8_t> bytes;  // header (receiver view) + body; msgh_size = bytes.size()
    std::vector<uint8_t> aux; // ipc_kmsg auxiliary header and opaque payload
    struct Ool {
        size_t descriptor_offset;  // descriptor whose address is set on receive
        std::vector<uint8_t> data;
    };
    std::vector<Ool> ool;
    std::shared_ptr<HostLoan> loan; // from the thread that waits for the reply (host_schedule.h)
};

// IORegistryEntry.cpp numbers the entries from kIORegistryIDReserved (1 << 32, and 255) on. MTLDevice.registryID is the
// number of the accelerator, so the Metal bridge gives it too.
inline constexpr uint64_t kAcceleratorRegistryID = (1ull << 32) + 0x100;

struct Port {
    uint64_t registry_id = 0; // of an IOKit object, once asked for (mig.cpp registry_entry_id())
    Kernel* receiver = nullptr; // ipc_port.ip_receiver, under the domain lock
    uint32_t receiver_name = 0;
    std::optional<std::weak_ptr<Port>> destroyed_notify; // ip_pdrequest send-once right
    std::weak_ptr<Port> in_transit_to; // ip_destination of an in-transit receive right
    bool active = true;
    bool special_reply = false;
    uint32_t service_job_pid = 0; // launchd's declared owner of this service
    bool non_launching = false; // the endpoint can queue messages without demanding its job
    std::shared_ptr<std::vector<uint8_t>> launchd_bootstrap;
    struct PendingInstance {
        LaunchdServiceBundle definition;
        uint32_t creator_pid;
        uint64_t creator_id;
    };
    std::shared_ptr<const PendingInstance> pending_instance;
    unsigned service_crashes = 0;
    bool system_domain = false;   // the owner is a daemon of the system domain
    bool checked_in_dynamically = false; // created by its job's check-in (launchd flag bit 4), not declared
    bool was_checked_in = false; // launchd handed out this endpoint's receive right
    bool host_service_port() const { return service_job_pid || non_launching || launchd_bootstrap || kind == PortKind::BackBoardDisplay || kind == PortKind::PowerSources; }
    std::weak_ptr<ServiceCheckin> service_checkin;
    PortKind kind = PortKind::Receive;
    bool counts_send_rights() const {
        return kind == PortKind::Receive || kind == PortKind::Reply ||
               kind == PortKind::MemoryEntry || kind == PortKind::TaskIdentityToken || kind == PortKind::Semaphore ||
               kind == PortKind::WorkInterval || kind == PortKind::FilePort ||
               kind == PortKind::IOSurfaceSendRight || kind == PortKind::IOSurfaceConnection ||
               kind == PortKind::IOSurfaceSharedEvent || kind == PortKind::IOSurfaceMemoryPool ||
               kind == PortKind::VideoToolboxConnection || kind == PortKind::IOAudio2Connection;
    }
    std::optional<TaskIdentity> task_identity;
    std::shared_ptr<WorkInterval> work_interval; // IKOT_WORK_INTERVAL kobject
    // An IORegistryIterator over the IODeviceTree plane: the entries in the
    // order getNextObject returns them (the plane does not change).
    std::vector<const DeviceTreeEntry*> io_registry_walk;
    size_t io_registry_next = 0;
    const DeviceTreeEntry* registry_entry = nullptr; // an IODeviceTree entry; the domain keeps the tree
    std::shared_ptr<void> fileport_file, fileport_space; // IKOT_FILEPORT: the fileglob and its file system (KernelFiles)
    std::vector<std::shared_ptr<Port>> io_iterator_matches; // the services an iterator has, in order
    size_t io_iterator_next = 0;
    bool io_connection_closed = false;
    bool io_client_open = false; // AppleKeyStoreUserClient: selector 0 has opened the provider
    bool io_iterator_notification = false;      // IOServiceUserNotification, not IOUserIterator
    std::shared_ptr<Port> io_notification_wake; // its wake_port send right
    struct IOSurfaceListener { std::shared_ptr<Port> wake_port; uint64_t callback; };
    std::map<uint64_t, IOSurfaceListener> io_surface_listeners; // keyed by callback refcon
    struct Surface : SurfaceMemory {
        Surface() = default;
        Surface(const SurfaceMemory& memory, std::shared_ptr<SurfaceObject> value)
            : SurfaceMemory(memory), object(std::move(value)) {}
        Surface(const Surface&) = delete;
        Surface& operator=(const Surface&) = delete;
        Surface(Surface&&) noexcept = default;
        Surface& operator=(Surface&&) noexcept;
        ~Surface();
        std::shared_ptr<SurfaceObject> object;
        uint32_t readers = 0, writers = 0;
        bool released = false;
        std::array<uint32_t, 2> uses{};
    };
    uint32_t io_owner_pid = 0;
    std::map<uint32_t, Surface> surfaces;
    std::map<uint32_t, std::deque<Surface>> retired_surfaces;
    std::shared_ptr<SurfaceSendRight> surface_send_right;
    std::shared_ptr<SharedEvent> shared_event; // shared_event.h: the port of an IOSurfaceSharedEvent
    std::shared_ptr<SurfacePool> surface_pool;
    std::map<std::shared_ptr<SharedEventPage>, SharedRegion> shared_event_pages; // of a user client: where it reads them
    std::shared_ptr<VideoToolboxConnection> video_toolbox; // vt_paravirt.h, its user client
    std::shared_ptr<IOAudio2Device> io_audio;              // ioaudio2.h: the service and its user client
    std::unique_ptr<BankValue> bank;
    uint64_t object = 0;  // kernel object (thread: pthread_t; host: kHostPrivObject for host_priv)
    uint64_t memory_size = 0; uint32_t memory_prot = 0; // vm_named_entry extent and protection
    uint64_t memory_data_offset = 0;
    std::shared_ptr<MemoryEntryBacking> memory_backing; // survives source unmap and address reuse
    std::weak_ptr<GuestThread> thread_object; // retains identity across IPC transfers and pthread address reuse
    std::deque<MachMessage> queue;
    bool timer_message_in_transit = false;
    std::list<std::weak_ptr<SendPossibleRequest>> send_possible_requests;
    // xnu-10002.81.5 osfmk/mach/port.h and ipc/ipc_mqueue.c.
    static constexpr uint32_t default_limit = 5, max_limit = 1024, kernel_limit = 65534;
    uint32_t queue_limit = default_limit, reserved_slots = 0;
    struct Sender { GuestThread& thread; bool granted = false; };
    std::list<Sender*> send_waiters;
    uint32_t seqno = 0;
    uint32_t send_rights = 0, make_send_count = 0; // ipc_port.ip_{srights,mscount}
    std::optional<std::weak_ptr<Port>> no_senders_notify;
    uint64_t context = 0;
    bool guarded = false, strict_guard = false, immovable_receive = false;
    uint32_t construct_flags = 0;
    std::set<uint32_t> port_sets; // waitq links in this receiver's IPC space
    int64_t sem_count = 0;     // semaphore value
    bool sem_active = true, sem_lifo = false;
    std::optional<TaskIdentity> sem_owner;
    struct SemaphoreWaiter { GuestThread& thread; WaitSet::Grant granted; };
    std::list<SemaphoreWaiter*> sem_waiters; // pending grants under mutex_
};

struct ReceiveWait;
struct PortEntry {
    ~PortEntry();
    std::weak_ptr<HostLoan> reply_loan; // only for a distinct send-once name
    std::shared_ptr<HostLoan> take_reply_loan();
    uint32_t right_types() const;
    std::shared_ptr<SendPossibleRequest> send_possible;
    std::shared_ptr<Port> port;  // null for port sets
    std::shared_ptr<ServiceCheckin> service_checkin;
    bool receive = false;
    uint32_t send_refs = 0;
    uint32_t send_once = 0;
    bool is_pset = false;
    uint64_t receive_id = 0; // this binding of a receive right or port set in this space
    ReceiveWait* receivers = nullptr; // blocked on this binding, under the IPC lock
    std::set<uint32_t> members;  // port set: member receive-right names
    std::vector<uint32_t> ready_members; // ordered preposts in this set
    void unlink_member(uint32_t name) {
        members.erase(name);
        std::erase(ready_members, name);
    }
};

struct IpcDomain;

// IPA_TRACE_STALLS: of the time that the main thread of the App does not come back to its run loop, the part inside calls
// of the kernel and of the shim's bridge: how many, how long they took, how much of that the thread ran, and the longest.
// What is left of a stall is translated code; where that did not run, the thread waited for a processor or for a page.
struct MainStallCalls {
    static inline const bool on = std::getenv("IPA_TRACE_STALLS") != nullptr;
    static inline thread_local uint64_t count = 0, ns = 0, ticks = 0, longest_ns = 0;
    static inline thread_local int64_t longest = 0;
    struct Kind { int64_t number; uint64_t count, ns; };
    static inline thread_local std::array<Kind, 32> kinds{}; // the first 32 different calls of a stall
    static inline thread_local size_t kinds_used = 0;
    static inline thread_local bool idle = false; // the call that ends now was the wait of the run loop itself
    GuestThread* thread = nullptr;
    int64_t number = 0;
    std::chrono::steady_clock::time_point began;
    uint64_t ran = 0;
    MainStallCalls(GuestThread& t, int64_t number);
    ~MainStallCalls();
    static void reset() { count = ns = ticks = longest_ns = 0; longest = 0; kinds_used = 0; idle = true; }
};
void sample_load_average(IpcDomain&, uint64_t now); // bsd.cpp; the caller holds the domain's lock
// The boot session of the kernel: kern.bootsessionuuid (IOPMrootDomain::initializeBootSessionUUID) and the salt of
// executable_boothash (kern_exec.c exe_boothash_salt). bsd.cpp; takes the lock of the session itself.
struct BootSession { std::array<char, 37> uuid{}; uint32_t salt = 0; };
BootSession boot_session(IpcDomain&, std::string& error);
enum class HostEvent : uint8_t { Alert, PhotoAccess, PhotoFolder, Count };
class SystemAlerts;
class PhotoLibrary;
class Microphone;
class Camera;
struct LocalPorts;
std::shared_ptr<LocalPorts> make_local_ports(); // host_network.h
struct IpcDomain {
    const std::shared_ptr<LocalPorts> local_ports = make_local_ports(); // tcbinfo and udbinfo of this device
    std::shared_ptr<SystemAlerts> alerts; // both set by main.cpp before a guest runs
    std::shared_ptr<PhotoLibrary> photos; // none when the App may not even ask for it
    // IOPMrootDomain::initializeBootSessionUUID: one identity for this virtual
    // boot, shared by every task. Lazy initialization is guarded by boot_mutex.
    std::optional<BootSession> boot_session;
    std::mutex boot_mutex;
    std::optional<std::array<char, 13>> sandbox_sentinel; // 21D61 boot-scoped .sb-%08x namespace
    std::optional<std::array<uint8_t, 64>> sandbox_signing_key; // protected by mutex, virtual boot lifetime
    std::shared_ptr<class SandboxUserStates> sandbox_user_states; // protected by mutex, created on first use
    int32_t sandbox_audio_active = 0; // security.mac.sandbox.audio_active, under mutex
    // 21D61 AMFI security.mac.amfi.launch_env_logging (__DATA, zero at boot; root may set).
    int32_t amfi_launch_env_logging = 0;
    // bsd/kern/kern_synch.c averunnable (FSCALE fixed point) and the
    // compute_averunnable entry of osfmk sched_average.c; under mutex.
    std::array<uint32_t, 3> load_average{};
    std::array<uint32_t, 3> mach_load{}, mach_factor{}; // osfmk avenrun and mach_factor, LOAD_SCALE 1000
    uint64_t load_average_deadline = 0, mach_load_deadline = 0; // counter ticks
    struct NamedSemaphore { uint32_t mode, uid, gid; std::shared_ptr<Port> object; };
    std::mutex named_semaphore_mutex; // separate from the Mach lock while allocating an fd
    std::map<std::string, NamedSemaphore> named_semaphores;
    // posix_shm.c pshm cache: shm_open names, under the same lock.
    std::map<std::string, std::shared_ptr<PosixShm>> posix_shm;
    IpcMutex mutex;
    WaitSet changed;
    std::map<std::string, std::shared_ptr<Port>> services;
    // Jobs this runner launched (it plays launchd), by PID: what launchd's
    // job attributes (routine 712) report for them.
    struct Job {
        std::string label, bundle_id, program;
        std::array<uint32_t, 8> audit_token{};
        std::vector<LaunchdEvent> events;
        bool system_job = false;
    };
    std::map<uint32_t, Job> jobs;
    // itk_task_ports[TASK_FLAVOR_NAME] per task (object = pid), created on
    // first task_name_for_pid.
    std::map<uint32_t, std::shared_ptr<Port>> task_names;
    std::shared_ptr<Port> bootstrap;
    std::shared_ptr<Port> main_device;
    std::shared_ptr<Port> surface_root;
    std::shared_ptr<Port> key_store; // AppleKeyStore, key_store.h
    // The IODeviceTree plane (device_tree.h), when the runner has the tree;
    // one kernel object port per entry, made on first lookup.
    std::shared_ptr<const DeviceTree> device_tree;
    // The verified tree with another virtual panel or board. Only the audio hardware
    // description is used, never the firmware display or the full plane.
    std::shared_ptr<const DeviceTree> audio_tree;
    std::map<const DeviceTreeEntry*, std::shared_ptr<Port>> registry_entries;
    std::shared_ptr<DeviceTreeEntry> virtual_platform; // IOService:/ without a device tree
    std::shared_ptr<DeviceTreeEntry> virtual_product;  // IODeviceTree:/product without a device tree
    std::shared_ptr<DeviceTreeEntry> virtual_chosen;   // IODeviceTree:/chosen without a device tree
    // The D3D12-backed GPU, published as an IOAcceleratorES service when the
    // runner supplies its Metal driver bundle (see mig.cpp accelerator()).
    std::shared_ptr<Port> accelerator;
    bool metal_driver = false;
    uint64_t last_registry_id = kAcceleratorRegistryID;
    std::map<uint64_t, std::weak_ptr<Port>> registry_ids; // the services among those given out
    // AppleVideoToolboxParavirtualizationDriver, published when the host has
    // a video decoder (see mig.cpp video_toolbox_driver()).
    std::shared_ptr<Port> video_toolbox_driver;
    std::shared_ptr<Port> capture_driver;
    std::shared_ptr<Port> disk; // the IOMedia of disk0 (see mig.cpp matching_services())
    // The speaker amplifier's IOAudio2Device, published when the device tree
    // has its node (see mig.cpp audio_devices()).
    std::vector<std::shared_ptr<Port>> audio_devices;
    bool audio_devices_made = false;
    std::shared_ptr<Camera> camera; // only with --camera or --camera-pattern and a declared purpose
    std::shared_ptr<Microphone> microphone; // with --microphone; set by main.cpp before a guest runs
    // The display pipes' AppleCLCD2 services (IOMobileFramebuffer), one for
    // each display node of the device tree (see mig.cpp display_services()).
    std::vector<std::shared_ptr<Port>> display_services;
    bool display_services_made = false;
    std::optional<LaunchdLibraryTree> library_tree;
    struct ServiceInstance {
        std::shared_ptr<Port> listener = std::make_shared<Port>();
        bool preparing = true;
        std::string error;
    };
    using ServiceKey = std::pair<std::string, std::optional<std::array<uint8_t, 16>>>;
    std::map<std::string, LaunchdServiceBundle> system_bundles;
    std::map<ServiceKey, ServiceInstance> system_instances;
    // LaunchDaemons by Mach service name, read on the first lookup that
    // misses the registry; their jobs by label (under mutex).
    std::optional<LaunchdDaemonIndex> daemons;
    std::vector<std::shared_ptr<const LaunchdDaemon>> loaded_daemons; // with daemons, plist order
    // xpc_event_publisher streams claimed by a job (routine 403), by stream
    // (under mutex): the publishing job's label and the reply right of its
    // armed poll (routine 406), answered when its subscriptions change.
    struct EventPublisher {
        std::string label;
        std::shared_ptr<Port> poll;
        bool changed = false;
    };
    std::map<std::string, EventPublisher> event_publishers;
    // A launchd job survives its individual processes. Keep both static and
    // dynamic subscriptions for the next instance of each loaded daemon.
    std::map<std::string, std::vector<LaunchdEvent>> daemon_events;
    // The endpoints (label, stream) that got an event while their job had no
    // process. The next instance of the job checks them in.
    std::map<std::pair<std::string, std::string>, std::shared_ptr<Port>> event_endpoints;
    uint64_t next_event_token = 1;
    uint64_t allocate_event_token() {
        const auto token = next_event_token++;
        if (!next_event_token) next_event_token = 1;
        return token;
    }
    std::vector<LaunchdEvent>& events_for(Job& job) {
        return job.system_job ? daemon_events.at(job.label) : job.events;
    }
    struct DaemonJob {
        bool preparing = true;
        std::string error;
        std::shared_ptr<const LaunchdDaemon> daemon;
        // Its process ended (Kernel::daemon_exited) and launchd has not
        // started it again; its MachServices keep their queued requests.
        bool exited = false, relaunch_requested = false;
        unsigned crashes = 0;
    };
    std::map<std::string, DaemonJob> daemon_jobs;
    // Called under mutex, must neither block nor take it: start an exited
    // job again (launchd's on-demand or KeepAlive respawn).
    std::function<void(std::shared_ptr<const LaunchdDaemon>)> relaunch_daemon;
    // Called outside the Mach lock. Starts the daemon in its own task after
    // declaring its MachServices for check-in.
    std::function<std::string(Process&, const LaunchdDaemon&)> start_daemon;
    // Called under the Mach lock: the App looked up a service of this daemon (service_history.h).
    std::function<void(const std::string& label)> daemon_used;
    // Called outside the Mach lock. Maps a discovered service in a separate
    // task and starts its initial thread with the supplied check-in port.
    std::function<std::string(Process&, const LaunchdServiceBundle&, const std::shared_ptr<Port>&)> start_service;
    // Render-server slots that hold a CAImageQueue's shared memory, by slot
    // number (guest shim slot_bridge.h). The registry keeps one send right to
    // each memory entry; under mutex.
    struct RenderSlot { std::shared_ptr<Port> memory; uint64_t size = 0; uint32_t pid = 0; };
    std::map<uint32_t, RenderSlot> render_slots;
    struct RemotePlane { uint32_t owner; IPARemotePlane plane; };
    std::map<uint32_t, RemotePlane> remote_planes;
    std::vector<std::weak_ptr<Port>> surface_connections;
    std::vector<std::weak_ptr<SurfaceObject>> surface_objects; // includes port-only objects
    uint32_t next_surface_id = 1;
    uint64_t next_surface_pool = 1;
    std::map<uint64_t, std::weak_ptr<SurfacePool>> surface_pools;
    std::vector<std::shared_ptr<SharedEventPage>> shared_event_pages; // shared_event.h
    uint64_t shared_event_id = 0;
    std::vector<std::weak_ptr<Port>> bank_vouchers; // ipc_voucher.c iv_dedup, shared across tasks
    // xnu-10002.81.5 bsd/kern/kern_persona.c all_personas (newest first, as
    // LIST_INSERT_HEAD leaves it) and g_next_persona_id: the personas made
    // since this virtual boot by PERSONA_OP_ALLOC/PALLOC; under mutex.
    struct Persona {
        uint32_t id, uid;
        int32_t type;
        std::string login; // pna_login, at most MAXLOGNAME bytes
        std::optional<std::string> path; // pna_path (PALLOC)
    };
    std::list<Persona> personas;
    // Set before the first process starts: this boot runs the shipped lsd and the services it needs, to build the
    // LaunchServices database (main.cpp --build-launch-services).
    bool builds_launch_services = false;
    bool installed_app_store = false; // LaunchServices enumerated this client at installation
    uint32_t next_persona_id = 501; // FIRST_PERSONA_ID
    // Shared by the scene, client and services. Initialized once at boot.
    std::shared_ptr<struct CommPages> commpages;
    std::shared_ptr<class Quiescence> quiescence;
    uint32_t nspace_resolver = 0; // vfs_syscalls.c nspace_resolver_proc: the pid that wrote vfs.nspace.resolver, protected by mutex
    uint32_t cpu_checkin_interval_us = 5000; // smr.c CPU_CHECKIN_MIN_INTERVAL_US, protected by mutex
    // realhost's host and host_priv ports (IKOT_HOST, IKOT_HOST_PRIV), one
    // each per boot, made on first use; under mutex.
    std::array<std::shared_ptr<Port>, 2> host_ports;
    std::atomic<uint32_t> next_task{0};
    std::map<uint32_t, Process*> live_tasks; // protected by the IPC domain mutex
    uint64_t retired_zero_fills = 0, retired_purges = 0;
    struct HostStatisticsCache {
        std::chrono::steady_clock::time_point window;
        unsigned requests = 0, limit = 0;
        std::array<uint32_t, 38> words{};
        bool valid = false;
    };
    // Acquire before mutex, never wait for this while holding IPC. Serializes
    // VM scans and their per-revision caches. Also pins the snapshot's maps
    // through Kernel destruction; the Process destroys mem after kernel.
    std::mutex vm_sampling;
    // Same order/lifetime as vm_sampling. A wire-only query neither
    // consumes the host_statistics cache nor waits for residency walks.
    std::mutex vm_wire_sampling;
    bool count_wired(uint64_t& wired);
    std::array<HostStatisticsCache, 5> vm_stats_cache;
    HostStatisticsCache cpu_stats_cache; // HOST_CPU_LOAD_INFO, shared by host_statistics and host_statistics64
    std::mutex vm_statistics; // vm_stats_cache; before vm_sampling
    bool count_vm(std::array<uint64_t, 15>& counts, uint64_t& external, const GuestMemory& caller);
    bool walk_vm(std::array<uint64_t, 15>& counts, uint64_t& external, const GuestMemory* caller);
    // The last walk over all tasks, see count_vm.
    struct VmSample {
        std::array<uint64_t, 15> counts{};
        uint64_t external = 0;
        size_t tasks = 0;
        uint64_t working_set = 0; // of this Windows process, then
        std::chrono::steady_clock::time_point time;
    };
    static constexpr size_t kManyTasks = 8;
    void renew_vm_sample(const GuestMemory* caller); // on another thread; holds vm_sample_mutex
    std::mutex vm_sample_mutex; // held only to look at the next two
    VmSample vm_sample;
    bool vm_sample_renewing = false;
    uint64_t next_activity_id = 1;
    // host_notify.c owns one send-once reservation per request, including
    // duplicate registrations. Drop reservations immediately on port death.
    std::array<std::list<std::shared_ptr<Port>>, 2> calendar_requests;
    std::set<Kernel*> continuous_timer_owners; // guarded by mutex, removed during process teardown
    std::shared_ptr<class HostCalendarListener> calendar_listener;
    std::future<void> vm_sample_task; // last: waits for a walk that uses the members above
};

// kern_sig.c siginit/setsigvec; sys/signalvar.h sigprop.
bool signal_ignored(unsigned signal, uint64_t handler);
// A JSON array with IOAudio2Device::report() of each audio device the domain
// published, for the run's report. Call it once the guest has stopped.
std::string audio_devices_report(const IpcDomain&);
std::string power_sources_property_list();

class Kernel {
public:
    Kernel(Process& process, std::shared_ptr<IpcDomain> domain, std::optional<LaunchdMemoryLimits> limits);
    ~Kernel();
    bool map_commpage(std::string& error);
    // Offline equivalent of dyld's untagged vm_allocate(VM_FLAGS_ANYWHERE).
    bool reserve_image(Cpu& cpu, uint64_t& address, uint64_t size) {
        return vm_allocate_address(cpu, address, size, 1) == 0;
    }
    std::shared_ptr<Quiescence> quiescence() const { return domain_->quiescence; }
    std::optional<uint32_t> resident_pid_version(uint64_t pid);
    // With service_stays launchd keeps the listener of this XPC service and starts it again for the next message.
    bool terminate_space(bool service_stays = false);
    // The service to start now, when messages came to its listener while it was ending.
    std::shared_ptr<const Port::PendingInstance> take_service_demand();
    void discard_service_listener();
    // IPA_TRACE_SERVICE_STOP: every port whose owner waits to hear that its
    // last sender is gone, and who still has a send right to it.
    static void trace_senders(IpcDomain& domain);
    // launchd removing an exited job while it stops (shutdown): the service
    // ports it holds for the job are destroyed rather than kept for a relaunch.
    // pid 0: every job that is no longer running.
    void remove_job_services(uint32_t pid);
    // A LaunchDaemon's process ended outside shutdown. Returns false when
    // it crashed once too often to be started again (see kernel.cpp).
    // killed: by a signal or a trap, whoever sent it.
    bool daemon_exited(const LaunchdDaemon&, uint32_t pid, bool crashed, bool killed);
    void daemon_running(const std::string& label); // its new process checked in its endpoints
    bool start_daemon_ahead(const std::string& label); // false: nothing to start
    bool daemon_checked_in(const std::string& label);  // one started ahead has taken an endpoint, or is gone
    void attach_service(const LaunchdServiceBundle&, const std::shared_ptr<Port>&,
                        const std::array<uint32_t, 8>& creator, uint64_t creator_id);
    bool subscribe_pointer(uint32_t port);
    bool subscribe_drop(uint32_t port);
    void wake_drop();
    void post_pointer(const IPAPointerEvent& event);
    bool next_pointer(IPAPointerEvent& event);
    bool prepare_gamepads();
    bool subscribe_gamepad(uint32_t port);
    void post_gamepads(const std::array<IPAGamepadEvent, IPAGamepadCount>& events, bool reset);
    bool next_gamepad(IPAGamepadEvent& event);
    void set_gamepad_motors(uint32_t slot, uint32_t speeds);
    // What the App wants of each motor (gamepad_bridge.h). The thread of the window alone drives them, and only while
    // the window is in front. The window may be gone already, as with text_window.
    std::array<std::atomic<uint32_t>, IPAGamepadCount> gamepad_motors{};
    std::atomic<void*> gamepad_window{nullptr};
    // The keyboard and the input method of the PC (text_bridge.h, text_input.cpp).
    struct TextEvent {
        IPATextEvent head{};
        std::u16string text;
    };
    struct TextFocus {
        uint32_t flags = 0;
        IPATextCaret caret{};
    };
    bool subscribe_text(uint32_t port);
    void post_text(uint32_t kind, uint32_t usage, uint32_t flags, std::u16string text = {});
    // The first event if it fits into `room` bytes; the size of the next one either way, 0 when none waits.
    size_t next_text(size_t room, TextEvent& event);
    void set_text_focus(const TextFocus&);
    TextFocus text_focus();
    struct CopiedPicture { // rows of B, G, R, X, the top one first, and the same as a PNG file
        uint32_t width = 0, height = 0;
        std::vector<uint8_t> pixels, png;
    };
    // What the App copied last: a text or a picture.
    void set_copied(std::u16string text, CopiedPicture picture = {});
    std::pair<std::u16string, CopiedPicture> copied();
    // The window that hears about both; it may be gone already. Set by the thread of the window.
    std::atomic<void*> text_window{nullptr};
    // The port that hears when the user has answered a file dialog (picker_bridge.h, file_picker.cpp).
    bool subscribe_picker(uint32_t port);
    void wake_picker();
    // The other answers and changes that a thread of the PC has for a guest (photo_bridge.h).
    bool subscribe_host_event(HostEvent event, uint32_t port);
    void wake_host_event(HostEvent event);
    IpcDomain& domain() { return *domain_; }
    // Returns true if the trap/syscall was handled (registers updated).
    bool handle(Cpu& cpu, int64_t number);

    // BSD syscalls (bsd.cpp); called without the Mach lock held.
    bool bsd(Cpu& cpu, int64_t number);
    void interrupt_waits();
    void file_events_changed(Cpu&);
    // kern_event.c kqueue_stat: queued event count and event ABI size.
    std::pair<int64_t, int32_t> kqueue_stat(Kqueue& q);
    void async_file_events_changed(const char* source) { async_events_changed(source, EventSource::All); }
    void network_events_changed() { async_events_changed("network", EventSource::Network); }
    void route_events_changed(Cpu&);
    // proc_find of a task that runs (not exiting) and its executable UUID
    // (proc_getexecutableuuid), for socket delegation.
    struct TaskExecutable { uint64_t unique_id; std::array<uint8_t, 16> uuid; };
    std::optional<TaskExecutable> live_task_executable(uint32_t pid);
    void stop_timer_service();
    void peer_files_closed(); // the other end of a pipe or socket may be another task's
    void wait_for_vm_samples(); // of all tasks, begun while this one was among them
    void retire_calendar_ports();
    // ipc_thread_terminate retires control and exception ports.
    // Called outside the IPC and Process::threads_mutex_ locks; idempotent.
    void release_thread_exception_ports(GuestThread&);

    // Thread port name for a guest thread (one send right), creating it once.
    uint32_t thread_port(uint64_t pthread);

    // Registered by libpthread (bsdthread_register).
    struct PthreadRegistration {
        uint64_t threadstart = 0, wqthread = 0;
        uint32_t pthread_size = 0, tsd_offset = 0, dispatch_queue_offset = 0;
        uint32_t return_to_kernel_offset = 0, mach_thread_self_offset = 0;
        bool registered = false;
    } pthread_reg;
    uint64_t dispatch_serial_offset = 0, dispatch_label_offset = 0;
    bool workqueue_open = false;

    struct SigAction {
        uint64_t handler = 0, tramp = 0;
        uint32_t mask = 0;
        int32_t flags = 0;
    };
    SigAction sigactions[32];
    std::mutex bsd_mutex;
    // proc_dirtycontrol state for this task, guarded by the IPC domain mutex.
    uint32_t activity_control = 0; // proc_info.h PROC_DIRTY_* tracking and deferral policy
    bool activity_dirty = false, activity_terminated = false;
    uint64_t dirty_start = 0, dirty_ticks = 0; // mach_absolute_time, under the domain lock
    const std::optional<LaunchdMemoryLimits> memory_limits; // fixed before publishing the pid in live_tasks
    // MiB, for the active or the inactive slot.
    int32_t memory_limit(bool active) const;
    // Requires the IPC domain mutex. Takes the same phys_footprint as task_info.
    uint64_t available_memory(uint64_t footprint) const;
    // kern_sig.c psignal and psignal_try_thread. Post after setting the
    // system call result. Only the receiving Cpu manipulates its JIT state.
    struct MemoryException { uint64_t address; uint32_t syndrome; };
    void raise_signal(Cpu&, unsigned signal, bool prefer_self = false);
    // Writes where a thread is that ends its process with a signal of its own, such as in abort(), and what its
    // libraries said. Only for the signals a device writes a crash report for.
    void report_signal_end(Cpu&, unsigned signal);
    void deliver_pending_signal(Cpu&);
    // A signal sent to this task by the host (launchd stopping a job): what
    // the task's disposition makes of it once NOTE_SIGNAL has been posted.
    enum class HostSignal { ignored, terminates, queued, unscheduled };
    std::pair<unsigned, HostSignal> terminate_job();
    // BSD fallback for EXC_BAD_ACCESS, after JIT has restored the faulting PC.
    // Unhandled faults retain a diagnostic report. Mach handlers are explicit
    // unsupported interfaces until exception message delivery is implemented.
    bool memory_exception(Cpu&, uint64_t address, uint32_t code, uint32_t syndrome);
    uint64_t next_thread_id = 0x1000;

    uint32_t task_port() const { return task_port_; }
    uint32_t host_port() const { return host_port_; }
    void install_bootstrap_endpoint(const std::vector<std::string>& mach_services, const std::vector<std::string>& system_services = {});
    // A system service that IPAShim provides inside its client process.
    void declare_shim_service(const std::string& name);
    // Render-server slots shared between processes (guest slot_bridge.h).
    uint64_t publish_render_slot(uint32_t slot, uint32_t name, uint64_t size);
    uint32_t copy_render_slot(uint32_t slot, uint64_t& size);
    uint32_t copy_render_slot_surface(uint32_t slot, uint32_t surface_id);
    void remove_render_slot(uint32_t slot);
    bool publish_remote_plane(uint32_t context, const IPARemotePlane& plane);
    IPARemotePlane copy_remote_plane(uint32_t context);
    void register_job(const std::string& program);
    // xnu task fields reported by TASK_DYLD_INFO, populated by exec from
    // dyld's real __all_image_info section (kern_exec.c / mach_loader.c).
    uint64_t dyld_info_address = 0, dyld_info_size = 0;
    bool dyld_info_final = false;
    bool shared_region_detached = false;
    std::atomic<bool> disallow_map_with_linking{false};

private:
    Process& process_;
    bool sandbox_query(Cpu&);
    static void queue_message(Port& port, MachMessage message);
    void hand_off(PortEntry& receiver, PortEntry& target);
    MachMessage dequeue_message(Port&);
    PortEntry* ready_receiver(uint32_t name, uint32_t& member, bool rotate = false);
    uint64_t copy_message(Port& src, uint32_t receive_name, uint64_t buffer, uint64_t options, uint64_t aux_addr,
                          ReceiveWait* selected = nullptr);
    uint64_t receive_error(Port&, uint32_t member, uint64_t buf, uint32_t capacity, uint64_t options, uint64_t aux_addr,
                           ReceiveWait* selected, bool linear = false);
    std::array<uint32_t, 32> signal_posts_{}; // kern_sig.c NOTE_SIGNAL occurrences per process
    // Requires the domain and BSD locks. A non-null target selects PSIG_THREAD.
    HostSignal post_signal_locked(unsigned, Cpu* sender, GuestThread* target = nullptr, bool prefer_self = false);
    void interrupt_safe_wait(GuestThread&);
    void send_signal_frame(Cpu&, unsigned, const SigAction&, uint32_t restored, uint32_t pid, uint32_t uid,
                           const MemoryException* = nullptr);
    uint32_t prepare_signal_locked(GuestThread&, unsigned, const SigAction&);
    int wait_signal(Cpu&, bool cancellable);
    // An EVFILT_PROC knote was attached here: another task's exit must
    // refresh this task's queues (under the domain lock).
    bool proc_notes_ = false;
    // Only allocated when watched. A kqueue may outlive its target.
    std::shared_ptr<std::optional<uint16_t>> proc_exit_status_;
    using EventSource = WaitSet::Source;
    void async_events_changed(const char* source, EventSource);
    bool refresh_event_notes(Kqueue& q, EventSource source = EventSource::All, const Kevent* registration = nullptr);
    int change_note(Cpu&, Kqueue&, Kevent&, uint64_t id, bool dynamic, bool automatic,
                    std::shared_ptr<Kqueue::SyncWait>& wait);
    int apply_changes(Cpu&, const std::shared_ptr<Kqueue>&, uint64_t id, bool dynamic, bool workq,
                      uint64_t changes, int nchanges, uint64_t outputs, int capacity, int& count,
                      IpcLock* wait_lock = nullptr, EventABI abi = EventABI::Qos,
                      WorkloopTraceContext* trace = nullptr);
    void service_timers();
    void timer_armed(uint64_t deadline); // holds mutex_
    void expire_mk_timer(Port& port); // holds mutex_
    AlarmClock timer_cv_;
    uint64_t timer_sleeps_until_ = 0; // counter ticks; 0: awake, it looks at every deadline before it sleeps
    std::thread timer_service_;
    bool timers_stopping_ = false;
    std::map<std::weak_ptr<Kqueue>, uint64_t, std::owner_less<>> timer_queues_;
    // xnu-10002.81.5 kern/mk_timer.c: one armed deadline per timer port.
    struct MkTimer { bool armed = false; uint64_t deadline = 0; };
    std::map<std::weak_ptr<Port>, MkTimer, std::owner_less<>> mk_timers_;
    uint64_t mk_timer_call(Cpu& cpu, int64_t number);
    void fire_mk_timers(uint64_t now, std::optional<uint64_t>& next); // holds mutex_
    struct EventData { uint64_t address = 0, remaining = 0; bool stack = false; };
    int collect_events(Kqueue&, Kevent*, int capacity, EventData&, unsigned bucket = 0);
    void notify_event_queues(Cpu&, EventSource source = EventSource::All);
    bool notify_event_queues(EventSource source = EventSource::All);
    bool deliver_port_event(Kevent&, EventData&);
    friend struct MigCall;
    bool workqueue_call(Cpu&, int64_t syscall);
    bool thread_switch(Cpu&);
    bool scheduler_yield(Cpu&, bool depress);
    bool add_workqueue_worker(Process&); // holds mutex_
    int workq_stack_events(const std::shared_ptr<Kqueue>&, uint64_t id, unsigned bucket,
                           uint64_t user, Cpu* returning, uint64_t& sp, int& count);
    uint32_t workqueue_workers_ = 0, workqueue_busy_ = 0;
    // pthread_workqueue.c wq_thidlelist: workers that parked after a request,
    // the most recent first, and how many of them were asked to end
    // (wq_thdying_count). All of it holds mutex_.
    struct IdleWorker { uint64_t since = 0; bool dying = false; const void* ready = nullptr; };
    std::deque<IdleWorker*> workqueue_idle_;
    unsigned workqueue_dying_ = 0;
    uint64_t workqueue_reap_at_ = 0;
    // The memory limit of the task (osfmk/kern/task.c task_footprint_exceeded), looked at while
    // someone listens for EVFILT_MEMORYSTATUS. Each warning is a new number.
    uint64_t footprint_check_at_ = 0;
    uint32_t footprint_warnings_ = 0;
    bool footprint_warned_ = false; // LF_WARNED
    uint64_t idle_worker_window() const;
    bool park_worker(IdleWorker&);
    void schedule_idle_reap(uint64_t at);
    void reap_idle_workers(unsigned ended);
    std::string worker_error_; // why the last add_workqueue_worker failed (diagnostics)
    uint32_t workqueue_constrained_ = 0;
    std::array<unsigned, 5> cooperative_scheduled_{};
    bool cooperative_allowed(unsigned tier) const; // holds mutex_
    int set_self_qos(Cpu&, uint32_t priority);
    int unbind_workqueue_event(Cpu&);
    int set_self_voucher(Cpu&, uint32_t name);
    // process_policy.c proc_get_originatorbgstate for the calling thread: errno.
    int originator_bgstate(Cpu&, uint32_t& backgrounded);
    // BANK_ORIGINATOR_PID of the calling thread's voucher: errno.
    int voucher_originator(Cpu&, int32_t& pid);
    int change_explicit_qos(Cpu&, bool start);
    int dispatch_qos_override(Cpu&, bool reset);
    int workloop_ctl(Cpu&);
    // xnu thread_policy.c task_get_default_manager_qos for a UI-interactive
    // app, encoded by _pthread_priority_make_from_thread_qos(qos, 0, 0).
    uint32_t event_manager_priority_ = 0x20ff;
    struct WorkRequest { uint32_t priority; uint64_t workloop = 0; unsigned bucket = 0; bool cooperative = false; };
    std::deque<WorkRequest> workqueue_requests_;
    std::deque<WorkRequest>::iterator next_workqueue_request();
    // pthread_workqueue.c workq_constrained_allowance: busy workers that are
    // running, or blocked within WQ_STALLED_WINDOW_USECS, per QoS and above.
    std::vector<GuestThread*> workqueue_running_; // holds mutex_
    struct Parallelism { std::array<unsigned, 8> at_or_above{}; uint64_t stalled_until = 0; };
    Parallelism workqueue_parallelism() const; // holds mutex_
    unsigned constrained_allowance(unsigned tier, const Parallelism&) const; // holds mutex_
    // workq_schedule_delayed_thread_creation: recheck held requests once a
    // blocked worker leaves the stalled window. Read without mutex_ on entry.
    std::atomic<bool> workqueue_held_{false};
    std::atomic<uint64_t> workqueue_recheck_at_{0};
    void schedule_workqueue_recheck(uint64_t at); // holds mutex_
    void recheck_workqueue(); // holds mutex_
public:
    std::string workqueue_summary(); // diagnostics: workers, busy, constrained and pending requests
    // A busy workqueue thread entered the kernel and may block.
    void workqueue_worker_entered(uint64_t at) {
        if (workqueue_held_.load()) workqueue_worker_blocking(at);
    }
private:
    void workqueue_worker_blocking(uint64_t at);
    bool redrive_workloop(Process&, uint64_t, Kqueue&, unsigned bucket = 0);
    bool redrive_workq();
    bool ulock(Cpu&, int64_t syscall);
    bool kevent(Cpu&, bool dynamic, EventABI abi = EventABI::Qos);
    void persona(Cpu&); // BSD 494, bsd.cpp
    std::map<uint64_t, std::shared_ptr<Kqueue>> workloops_;
    std::shared_ptr<Kqueue> workq_events_;
    struct LockWaiter { GuestThread& thread; bool ready; HostLoan* loan; };
    struct UserLock {
        uint32_t opcode = 0;
        uint64_t owner = 0;
        std::deque<LockWaiter*> waiters;
        WaitSet changed; // protected by the containing bucket
    };
    // xnu-10002.81.5 bsd/kern/sys_ulock.c ull_get: unrelated keys
    // share only a short hash lookup. Serialize each bucket independently.
    // When both locks are needed the IPC domain must come first.
    struct UserLockBucket {
        std::mutex mutex;
        std::map<uint64_t, UserLock> queues;
    };
    std::array<UserLockBucket, 64> user_locks_;
    // Negative lookup for ULL_MUST_EXIST. Hash collisions only cause a
    // full lookup. A wait publishes its bucket before the locked copyin.
    std::array<std::atomic<uint32_t>, 256> ulock_activity_{};
    // Limit speculative owner polling, independently of wait registration.
    // A collision only sends a caller down the blocking/recheck path.
    std::array<std::atomic_flag, 256> ulock_spinning_{};
    void interrupt_ulocks(); // caller holds the domain mutex
    // Process-shared psynch/ulock queue keys by (VM object, offset).
    std::map<std::pair<const void*, uint64_t>, uint64_t> shared_sync_keys_;
    bool sync_key(Cpu&, uint64_t addr, uint64_t& key); // holds mutex_
    bool psynch_mutex(Cpu&, bool drop);
    void drop_mutex_locked(uint64_t address, uint32_t next, bool firstfit);
    bool psynch_condition(Cpu&, int64_t syscall);
    struct ConditionQueue {
        struct Signaller {
            std::shared_ptr<HostSchedule> thread;
            uint32_t calls = 0; // HostSchedule::realtime_calls, with the signal itself
        };
        struct Entry {
            uint32_t sequence;
            WaitSet::Grant* awakened; // non-null while a guest thread is blocked here
            unsigned preposts; // zero for a broadcast marker
            uint64_t thread = 0;
            Signaller* realtime = nullptr; // for the thread that wakes it, if that one is realtime
        };
        std::list<Entry> entries;
        Signaller signaller; // a realtime thread, during its signal or broadcast
        uint32_t latest = 0, served = 0;
        void wake(Entry&);
        void update(uint32_t l, uint32_t s, bool fresh);
        uint32_t finish(uint32_t increment);
        uint32_t broadcast(uint32_t upto);
        uint32_t signal(uint32_t first, uint32_t upto, uint64_t thread);
        std::list<Entry>::iterator position(uint32_t sequence);
    };
    std::map<uint64_t, std::shared_ptr<ConditionQueue>> conditions_;
    struct MutexWaiter { uint32_t sequence, result = 0; WaitSet::Grant grant; std::shared_ptr<HostSchedule> schedule; HostLoan* loan; };
    struct MutexQueue {
        std::deque<MutexWaiter*> waiters;
        uint32_t preposts = 0, expected = 0;
        std::shared_ptr<HostSchedule> owner; // kw_owner, if the kernel gave it the mutex
        std::optional<uint32_t> last_unlock; // kw_lastunlockseq
        void transfer(const std::shared_ptr<HostSchedule>& next);
    };
    std::shared_ptr<HostSchedule> schedule_of(Process&, uint64_t thread_id);
    void lend_workloop(Kqueue&); // holds mutex_
    std::map<uint64_t, MutexQueue> mutex_queues_;
    bool psynch_rwlock(Cpu&, int64_t syscall);
    struct RwQueue {
        struct Waiter { uint32_t sequence; bool writer; uint32_t grant = 0; };
        std::list<Waiter*> waiters; // ordered by guest generation
        std::chrono::steady_clock::time_point last_used{};
        bool init_seen = false, overlap = false;
        uint32_t previous_unlock = 0x80, last_state = 1, next_state = 1;
        uint32_t missing = 0, prepost_limit = 0, prepost_state = 1;
        uint32_t grant(uint32_t state);
    };
    std::map<uint64_t, RwQueue> rw_queues_;
    std::chrono::steady_clock::time_point next_rw_cleanup_{};

    void ensure_task();
    const std::shared_ptr<Port>& task_name_port(uint32_t pid);
    uint64_t host_port_object() const; // kHostPrivObject for the superuser
public:
    std::shared_ptr<Port> host_port_for(bool privileged); // under mutex_
private:
    uint32_t new_name();
    uint32_t insert_port(std::shared_ptr<Port> port, bool receive, uint32_t send_refs);
    PortEntry* entry(uint32_t name);
    uint32_t thread_port_for(const std::shared_ptr<GuestThread>&);
    void retire_thread_port(GuestThread&);
    uint32_t clock_port(uint32_t clock_id);
    uint64_t create_voucher(Cpu& cpu);
    BankTaskRef bank_task_;
    // sync_sema.c: the owning task's semaphore_list does not own a ref.
    std::vector<std::weak_ptr<Port>> owned_semaphores_;
    void deactivate_semaphore(Port&);
    BankTaskRef bank_task();
    std::shared_ptr<Port> bank_port(std::optional<BankValue> value);
    std::shared_ptr<Port> send_bank_voucher(Cpu&, BankValue value);
    uint32_t receive_bank_voucher(BankValue value);
    uint32_t lookup_semaphore(uint32_t name, std::shared_ptr<Port>& result);
    bool named_semaphore_call(Cpu&, int64_t number);
    uint64_t wait_on_semaphore(Cpu&, IpcLock&, const std::shared_ptr<Port>&,
                               const std::shared_ptr<Port>& signal, bool timed, uint32_t sec, uint32_t nsec,
                               bool cancellable, bool* blocked);
    uint64_t semaphore_wait(Cpu& cpu, IpcLock& lock, uint32_t wait_name,
                            std::optional<uint32_t> signal_name, bool timed, uint32_t sec, uint32_t nsec,
                            bool cancellable = false, bool* blocked = nullptr);
    // IOSurfaceSharedEvent (shared_event.cpp), under the IPC lock.
    std::shared_ptr<Port> shared_event_port(uint32_t name);
    uint64_t shared_event_address(Port& connection, const SharedEvent& event);
    uint32_t create_shared_event(Port& connection, uint64_t options, uint32_t& name, uint64_t& address);
    uint32_t query_shared_event(Port& connection, uint32_t name, std::array<uint64_t, 4>& out);
    uint32_t set_shared_event(Cpu& cpu, uint32_t name, uint64_t value);
    void signal_shared_event(Cpu& cpu, SharedEvent& event, uint64_t value);
    uint32_t notify_shared_event(Cpu& cpu, Port& connection, uint32_t name, uint64_t listener, uint64_t event,
                                 uint64_t block, uint64_t value);
    uint32_t wait_shared_event(Cpu& cpu, IpcLock& lock, uint32_t name, uint64_t value, uint32_t milliseconds);
    uint64_t post_semaphore(Port& s, bool all);
    uint64_t semaphore_signal(uint32_t name, bool all);

    bool current_vm_target(uint32_t name);
    uint64_t vm_allocate_address(Cpu&, uint64_t& address, uint64_t size, uint32_t flags);
    int vm_deallocate_address(uint64_t address, uint64_t size);
    int vm_protect_address(Cpu&, uint64_t address, uint64_t size, bool set_max, uint32_t requested);
    uint64_t vm_allocate(Cpu& cpu, uint64_t address_ptr, uint64_t size, uint32_t flags);
    uint64_t vm_map(Cpu& cpu, uint64_t address_ptr, uint64_t size, uint64_t mask, uint64_t flags,
                    uint64_t prot);
    uint64_t map_anonymous(Cpu&, uint64_t& address, uint64_t size, uint64_t mask, uint32_t flags,
                           unsigned current, unsigned maximum);
    uint64_t port_allocate(Cpu& cpu, uint32_t task, uint32_t right, uint64_t name_ptr);
    uint64_t port_construct(Cpu& cpu, uint32_t task, uint64_t options_ptr, uint64_t context, uint64_t name_ptr);
    uint64_t port_destruct(Cpu& cpu, uint32_t task, uint32_t name, int32_t srdelta, uint64_t guard);
    uint64_t port_destroy(Cpu& cpu, uint32_t name);
    uint64_t port_guard(Cpu& cpu, uint32_t task, uint32_t name, uint64_t guard, bool strict, bool remove);
    uint32_t port_context(Cpu& cpu, uint32_t name, bool set, uint64_t& context);
    void clear_receiver(uint32_t name, PortEntry& entry);
    void clear_port_set(uint32_t name, PortEntry& entry);
    std::weak_ptr<Port> pointer_port_;
    std::weak_ptr<Port> drop_port_;
    std::deque<IPAPointerEvent> pointer_events_;
    std::weak_ptr<Port> gamepad_port_;
    std::array<IPAGamepadEvent, IPAGamepadCount> gamepad_state_{};
    bool gamepads_ready_ = false;
    std::deque<IPAGamepadEvent> gamepad_events_;
    std::weak_ptr<Port> text_port_;
    std::weak_ptr<Port> picker_port_;
    std::array<std::weak_ptr<Port>, size_t(HostEvent::Count)> host_ports_;
    std::deque<TextEvent> text_events_;
    TextFocus text_focus_;
    std::u16string copied_text_;
    CopiedPicture copied_picture_;
    bool wake_input_port(Port&, const char* what); // under the Mach lock
    uint64_t request_notification(Cpu&);
    uint32_t request_no_senders(Cpu&, uint32_t name, uint32_t sync, const std::shared_ptr<Port>& notify,
                                uint32_t& previous);
    void set_named_sends(PortEntry&, uint32_t count);
    void release_send(Port&);
    void release_message_sends(Port& dest, MachMessage&);
    uint32_t request_send_possible(uint32_t name, bool immediate, const std::shared_ptr<Port>& notify,
                                   uint32_t& previous, bool dead_name = false);
    void send_name_notification(const std::shared_ptr<Port>& notify, uint32_t id, uint32_t name);
    bool register_calendar_notification(Cpu&, const std::shared_ptr<Port>&, unsigned type);
    bool ensure_calendar_listener();
    static void send_calendar_notifications(IpcDomain&, bool clock_set);
    static void post_notification(IpcDomain&, const char* name); // power_sources.cpp
    void fire_name_requests(Port&, bool dying);
    void delete_name_request(PortEntry&);
    bool release_receive(uint32_t name, PortEntry& entry);
    bool destroy_receive(const std::shared_ptr<Port>& port);
    void destroy_message_rights(MachMessage&);
    void discard_port(Port&);
    uint64_t port_deallocate(uint32_t task, uint32_t name);
    uint64_t port_mod_refs(Cpu& cpu, uint32_t task, uint32_t name, uint32_t right, int32_t delta);
    uint64_t port_insert_right(Cpu& cpu, uint32_t task, uint32_t name, uint32_t poly, uint32_t disposition);
    bool check_receive_move(Cpu& cpu, uint32_t name, bool ordinary_descriptor = false);
    uint64_t port_member(uint32_t task, uint32_t name, uint32_t pset, int op, bool& had_messages);

    struct SendHeader {
        uint32_t bits, size, remote, local, voucher;
        int32_t id;
    };
    uint64_t msg_send(Cpu& cpu, const SendHeader& h, uint64_t msg_addr, uint32_t desc_count,
                      IpcLock& lock, uint64_t options, uint32_t timeout,
                      uint64_t aux_addr = 0, uint32_t aux_size = 0);
    void grant_senders(Port&, uint32_t slots);
    uint32_t get_queue_limit(uint32_t name, uint32_t& count, uint32_t& limit);
    // MACH_PORT_RECEIVE_STATUS (2), MACH_PORT_INFO_EXT (7)
    uint32_t get_port_status(uint32_t name, uint32_t flavor, uint32_t& count, std::array<uint32_t, 11>& status);
    void remove_message(Port&, bool delivered = false, ReceiveWait* selected = nullptr);
    uint64_t wait_send_slot(Cpu&, Port&, IpcLock&, uint64_t options, uint32_t timeout);
    uint32_t copyout_send_right(const std::shared_ptr<Port>&, uint32_t type, const std::shared_ptr<HostLoan>& loan = {});
public:
    // osfmk/kern/work_interval.c: the send right of a new joinable interval
    // (0 when the space has no room), and port_name_to_work_interval, which
    // returns a kern_return_t.
    uint32_t work_interval_port(const std::shared_ptr<WorkInterval>&);
    uint32_t fileport_port(std::shared_ptr<void> file, std::shared_ptr<void> space);
    bool fileport_from_port(uint32_t name, std::shared_ptr<void>& file, std::shared_ptr<void>& space);
    int work_interval_from_port(uint32_t name, std::shared_ptr<WorkInterval>&);
private:
    uint32_t copyout_receive_right(const std::shared_ptr<Port>&);
    std::string load_launchd_daemons();
    std::shared_ptr<Port> job_endpoint(const std::string& name); // IPC domain lock held
    uint64_t bootstrap_request(Cpu&, const SendHeader&, const MachMessage&, const std::shared_ptr<Port>& reply,
                               IpcLock&);
    uint64_t msg_receive(Cpu& cpu, IpcLock& lock, uint32_t rcv_name, uint64_t buf,
                         uint32_t rcv_size, uint64_t options, uint32_t timeout_ms, uint64_t aux_addr = 0,
                         uint32_t aux_size = 0);
    uint64_t mach_msg2(Cpu& cpu, IpcLock& lock);
    uint64_t mach_msg(Cpu& cpu, IpcLock& lock, bool overwrite);
    void enqueue(Cpu&, const std::shared_ptr<Port>& port, MachMessage msg);
    void demand_job(uint32_t pid); // holds mutex_
    std::string start_daemon_locked(std::unique_lock<IpcMutex>& lock, std::shared_ptr<const LaunchdDaemon> daemon);
    // Kernel-object request; returns false (with cpu fault) when the routine is unknown.
    bool kobject_call(Cpu& cpu, const std::shared_ptr<Port>& port, const std::vector<uint8_t>& request,
                      MachMessage& reply, IpcLock& ipc);

    std::shared_ptr<IpcDomain> domain_;
    std::map<std::string, std::shared_ptr<Port>> shim_services_; // of this process, in front of the domain's
    // Names this process checked in pid-local (launchd check-in flag 2): its
    // job's own endpoints, which launchd keeps a send right to.
    std::map<std::string, std::shared_ptr<Port>> pid_local_services_;
    std::map<std::string, std::shared_ptr<Port>> job_endpoints_; // flags 16 check-ins: this job's endpoint list (launchd +0xa8)
    IpcMutex& mutex_;
    WaitSet& cv_;
    std::map<uint32_t, PortEntry> space_;
    uint64_t next_index_ = 1;
    uint64_t next_receive_id_ = 1;
    uint32_t task_port_ = 0, host_port_ = 0;
    std::atomic<uint32_t> vm_self_name_{0}; // validated control send, cleared before last uref loss
    std::map<uint32_t, uint32_t> clock_ports_;  // clock id -> port name
    std::shared_ptr<Port> bootstrap_endpoint_; // receive side owned by the host
    struct UserDomain {
        uint32_t handle, session_uid, job_pid;
    };
    std::optional<UserDomain> foreground_domain_;
    std::optional<LaunchdProcessDomain> process_domain_;
    std::map<std::string, LaunchdServiceBundle> bundled_services_;
    // 21D61 launchd stores the UUID on the child of the service template.
    // A lookup without an instance UUID addresses the ordinary job.
    std::map<IpcDomain::ServiceKey, IpcDomain::ServiceInstance> service_instances_;
    std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> service_bootstraps_;
    std::optional<LaunchdServiceBundle> service_job_;
    std::optional<std::array<uint8_t, 16>> service_instance_; // launchd 720
    bool system_job_ = false; // started with MachServices in the system domain (a LaunchDaemon)
    std::array<uint32_t, 8> service_creator_{};
    uint64_t service_creator_id_ = 0;
    std::shared_ptr<Port> service_listener_;
    std::shared_ptr<Port> debug_control_port_;
    ExceptionActions exception_actions_; // task table exists from ipc_task_init
    bool task_statistics(const std::shared_ptr<Port>&, MigCall&); // false: another flavor
    void task_threads(Cpu&, MigCall&, MachMessage& answer);
    void thread_statistics(const std::shared_ptr<Port>&, MigCall&);
    void exception_ports(const std::shared_ptr<Port>&, int32_t id, MigCall&);
    void registered_ports(Cpu&, int32_t id, MigCall&, MachMessage& answer);
    std::array<std::shared_ptr<Port>, 3> registered_; // mach_ports_register, for children
    bool region_information(Cpu& cpu, uint32_t flavor);
    bool thread_information(Cpu& cpu, uint32_t flavor);
    bool rt_fault_information(Cpu& cpu);
    void pid_rusage(Cpu& cpu);
    int task_ledger(Cpu& cpu);
    bool vm_query(Cpu&, int32_t id, MigCall&);
    bool signal_return(Cpu&);
    bool process_call(Cpu&, int64_t number);
    std::atomic<int32_t> nice_{0};
    // kern_resource.c pl_rlimit, but for RLIMIT_NOFILE (KernelFiles); under bsd_mutex.
    static constexpr uint64_t kRlimInfinity = 0x7FFFFFFFFFFFFFFFull;
    std::array<std::optional<std::array<uint64_t, 2>>, 9> resource_limits_{};
    std::array<uint64_t, 2> resource_limit(uint32_t resource) const;
    int set_resource_limit(Cpu&, uint32_t resource, std::array<uint64_t, 2> limit); // -1: stopped
    // kern_time.c p_realtimer / p_rtime, p_vtimer_user and p_vtimer_prof; under mutex_.
    // `at` counts microseconds of the uptime or of the CPU time of the process; 0 is off.
    struct IntervalTimer { uint64_t at = 0, interval = 0; };
    std::array<IntervalTimer, 3> interval_timers_{};
    uint64_t interval_clock(unsigned which);
    // Posts what is due. A signal number means that the process ends by it.
    unsigned fire_interval_timers(uint64_t now, std::optional<uint64_t>& next);
    void check_footprint(uint64_t now, std::optional<uint64_t>& next);
    // xnu-10002.81.5 osfmk/kern/task_policy.c: the per-thread CPU usage
    // monitor of this task (TASK_RUSECPU_FLAGS_PERTHR_LIMIT with
    // rusage_cpu_perthr_percentage / _interval), and osfmk/kern/ledger.c the
    // cpu_time entry of each thread's ledger that ledger_ast and
    // thread_set_cpulimit(THREAD_CPULIMIT_EXCEPTION) program from it.
    // Amounts are in Mach absolute time units (24 MHz counter ticks).
    struct CpuMonitorLedger {
        uint64_t baseline = 0;    // thread CPU time at the last ledger_zero_balance
        uint64_t debit = 0;       // le_debit added by ledger_refill since then
        uint64_t last_refill = 0; // le_refill.le_last_refill
        uint8_t percentage = 0;   // thread_get_cpulimit
        uint64_t interval = 0;    // nanoseconds
    };
    struct CpuMonitor {
        bool enabled = false;   // TASK_RUSECPU_FLAGS_PERTHR_LIMIT
        uint8_t percentage = 0; // rusage_cpu_perthr_percentage
        uint64_t interval = 0;  // rusage_cpu_perthr_interval, nanoseconds
        std::map<std::weak_ptr<GuestThread>, CpuMonitorLedger, std::owner_less<>> ledgers;
    };
    CpuMonitor cpu_monitor_; // guarded by mutex_
    std::atomic<uint64_t> cpu_monitor_check_at_{0}; // counter ticks of the next check; 0: none
    // process_policy PROC_POLICY_RESOURCE_USAGE / PROC_POLICY_RUSAGE_CPU on the
    // calling task. Returns an errno, or -1 after a named stop.
    int cpu_usage_policy(Cpu& c, uint32_t action, uint64_t attr_address, uint32_t uid);
    void apply_cpu_monitor(uint64_t now);  // ledger_ast for every thread; holds mutex_
    void schedule_cpu_monitor(uint64_t at); // holds mutex_
    // ledger_entry_check_new_balance for each thread; holds mutex_. Returns the
    // stop description when a thread is over its limit.
    std::optional<std::string> check_cpu_monitor(uint64_t now, std::optional<uint64_t>& next);
    bool debug_control_dead_ = false;
    // xnu-10002.81.5 osfmk/kern/restartable.h: task_restartable_range_t.
    struct RestartableRange {
        uint64_t location;
        uint16_t length, recovery_offset;
        uint32_t flags;
    };
    static_assert(sizeof(RestartableRange) == 16);
    std::vector<RestartableRange> restartable_ranges_;
    int32_t register_restartable_ranges(Cpu& cpu, const std::vector<uint8_t>& request);
    int32_t synchronize_restartable_ranges(Cpu& cpu, IpcLock& ipc);
    bool restartable_sync_in_flight_ = false;
public:
    // Recovery address when pc lies in a registered range (restartable.c _ranges_lookup).
    // The ranges are immutable once registered (single-threaded registration).
    std::optional<uint64_t> restartable_recovery(uint64_t pc) const;
private:
};

}  // namespace ipa
