// One guest process: address space, loaded images, HLE tables, threads.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <array>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <dynarmic/interface/exclusive_monitor.h>

#include "bundle.h"
#include "code_signature.h"
#include "dyld_cache.h"
#include "root_volume.h"
#include "cpu.h"
#include "fair_mutex.h"
#include "gpu_call.h"
#include "guest_memory.h"
#include "heap.h"
#include "layout.h"
#include "hle.h"
#include "kernel.h"
#include "display_settings.h"
#include "frame_summary.h"
#include "kernel_files.h"
#include "loader.h"
#include "translations.h"
#if defined(_WIN32)
#include "process_clock.h"
#include "audio_output.h"
#include "window_drop.h"
#endif

namespace ipa {

class MetalGraphics;
class D3D12Surface;
struct WindowOverlay;
class RenderWindow;
struct KeyMap;
class FilePicker;
struct KeychainDatabase;
enum class PhotoAccess : uint8_t;
struct Options {
    IPADisplayConfig display{};
    bool oriented_scene = false;
    IPADisplayConfig panel_display() const {
        auto panel = display;
        if (oriented_scene && panel.width_points > panel.height_points)
            std::swap(panel.width_points, panel.height_points);
        return panel;
    }
    bool show_window = false;
    bool hide_window = false;
    std::shared_ptr<const KeyMap> key_map;
    std::filesystem::path key_map_folder;
    bool drag_drop = false; // files, pictures and text between the window and other programs of the PC
    double window_scale = 1.0;
    std::filesystem::path window_icon;   // .ico of the application
    std::optional<uint32_t> window_tint; // 0xRRGGBB, the title bar of the window
    bool mute_audio = false;
    bool gamepads = true;
    // Tests: the answers to the file dialogs of the App, one after the other, each a list of paths with ; between them.
    // An empty one cancels, and so does a hidden window without an answer.
    std::vector<std::string> picker_files;
    std::vector<int> alert_answers; // tests: the buttons for the alerts, one after the other
    PhotoAccess photo_access{};     // whether the App may use the pictures of photo_folder (photo_library.h)
    std::filesystem::path photo_folder;
    std::vector<std::string> languages; // of the device, for the words of the App in a dialog of the runner
    std::filesystem::path capture_frame;
    std::filesystem::path frame_timings;
    bool frame_summary = false;
    int64_t runner_start_qpc_us = 0;
    bool frame_changes = false; // compare samples in the middle of each displayed surface
    bool frame_hashes = false;  // diagnostic full RGB readback, only with frame_timings
    uint32_t capture_frame_start = 1;
    uint32_t capture_frame_count = 1;
    uint32_t capture_frame_step = 1;
    // With an interval, capture the first frame at or after each interval
    // instead of every step-th frame; count still limits the captures.
    uint32_t capture_frame_interval_ms = 0;
    // Optional extra captures on the first accepted pointer down.
    uint32_t capture_after_press = 0;
    std::filesystem::path device_state;
    std::string device_udid; // persistent virtual hardware identity, shared by resident jobs
    bool persist_data_volume = false;
    // Stop exactly at a faulting load/store (dynarmic check_halt_on_memory_access).
    // Off: the faulting block finishes first, which is faster but less exact.
    bool precise_faults = true;
    size_t code_cache_mb = 1536;       // address space for translated code, committed as it fills
    std::filesystem::path host_cache; // translated code and unpacked archives kept between launches
    bool trace_hle = false;
    uint64_t main_stack = 8 << 20;     // iOS main thread: 8 MiB (1 MiB on device for secondary)
    uint64_t thread_stack = 512 << 10; // iOS secondary thread default
    // Diagnostic only: unimplemented syscalls return ENOSYS/KERN_FAILURE and
    // are logged instead of stopping the guest.
    bool syscall_enosys = false;
    // Log every kernel entry (svc #0x80) with arguments and result.
    bool trace_kernel = false;
    // At a timeout or fault, print every thread's trap and backtrace (diagnostics).
    bool dump_threads = false;
    bool network = false; // Explicit opt-in; ordinary regression tests remain offline.
    bool local_network = false; // Allow inbound traffic from other devices when online.
    bool trace_network = false; // Endpoint/status diagnostics only; never log payloads.
    // Print the guest call stack whenever one of these kernel entries is made
    // (BSD numbers positive, Mach traps negative). Diagnostics only.
    std::vector<int64_t> backtrace_syscalls;
    // Diagnostics: extra environment for the client application and every
    // XPC service it launches (for example OS_ACTIVITY_DT_MODE=1).
    std::vector<std::string> diagnostic_environment;
    // Development device profile (SignaturePolicy::Development): OS Developer Mode
    // on, and the App treated as development re-signed like sideloading tools do
    // (CS_GET_TASK_ALLOW in its csflags). No IPA bytes change. Together these
    // select 21D61 AMFI's debuggable-app dyld policy (bsd.cpp, call 90).
    bool developer_mode = true;
    bool development_get_task_allow = true;
    // Diagnostics only: replaces the AMFI dyld policy word (dyld-1122 AMFI_DYLD_OUTPUT_*).
    std::optional<uint64_t> diag_amfi_policy;
    SignaturePolicy signature_policy = SignaturePolicy::Development;
    bool user_session = true; // launch the App in the foreground mobile user domain
    // The task's user and group (kern_prot.c ucred): mobile for Apps, a
    // LaunchDaemon's UserName account (root by default) for system jobs.
    uint32_t uid = 501, gid = 501;
    // Supplementary groups (initgroups(3) by launchd for a job's account,
    // kern_prot.c cr_groups); gid is always a member.
    std::vector<uint32_t> groups;
};

struct Process {
    static constexpr size_t kMaxCpus = 2560; // config/MASTER CONFIG_THREAD_MAX

    // `host`: the task this one is started for; it shares that task's file system.
    explicit Process(Options options, std::shared_ptr<IpcDomain> domain = std::make_shared<IpcDomain>(),
                     Process* host = nullptr, std::optional<LaunchdMemoryLimits> limits = {});
    ~Process();

    Options opts;
    // xnu-10002.81.5 kern_fork.c forkproc and kern_exec.c proc_setpidversion:
    // each launch allocates one uniqueid and consumes a fork and an exec version.
    const uint64_t unique_id;
    const uint32_t pid, pid_version;
    // bsd/kern/kern_prot.c set_security_token: auid, euid, egid, ruid, rgid,
    // pid, asid, pidversion, from Options::uid/gid.
    const std::array<uint32_t, 8> audit_token;
    uint32_t euid() const { return audit_token[1]; }
    uint32_t egid() const { return audit_token[2]; }
    // kern_credential.c kauth_cred_ismember_gid: the effective group or a
    // supplementary one.
    bool group_member(uint32_t gid) const {
        return gid == egid() || std::find(opts.groups.begin(), opts.groups.end(), gid) != opts.groups.end();
    }
    GuestMemory mem;
    // kern_exec.c exec_copyout_strings: range of live strings above argv,
    // starting just after "executable_path=" for KERN_PROCARGS2.
    uint64_t exec_args_start = 0, exec_args_length = 0;
    int32_t exec_argc = 0;
    Translations translations;
    Dynarmic::ExclusiveMonitor monitor{kMaxCpus};
    Hle hle;
    Heap heap;
    // The App's bundle. Shared with the file system it mounts on
    // (KernelFiles::mount_bundle), which daemons on that file system also use.
    std::shared_ptr<Bundle> bundle;
    std::string bundle_identifier;
    std::string display_name;
    bool host_program = false;           // a job of this project (LaunchdDaemon::host_program): it may use the folder of the PC
    bool photos_guarded = false;         // the App: what is in the photo library is only for it when the user allows
    Process* device = nullptr;           // the scene host: the App, whose file system is the one of the device
    std::unique_ptr<Loader> loader;
    std::shared_ptr<const DyldCache> cache;  // route B: the device's read-only files, shared with services
    std::shared_ptr<const RootVolume> rootfs;  // sealed archive and its immutable directory index
    bool shim_wide_color = false; // optional ABI 31 attach reply
    bool shim_attached = false;          // IPAShim reported in over the bridge (bridge.cpp)
    // The runner inserted IPAShim at exec (DYLD_INSERT_LIBRARIES): it replaces
    // the system-service client boundary. Otherwise a loaded shim came in as
    // Metal's driver bundle only (an XPC service) and installs only the driver.
    // 1: an app's process; 2: a system service that the shim gives only the
    // render-server boundary (main.cpp render_slot_client); 3: pasted, only
    // how it knows its clients (PasteClient.m).
    uint8_t shim_inserted = 0;
    // p_persona: the persona launchd spawned this process in (posix_spawnattr_set_persona_np); PERSONA_ID_NONE without one.
    uint32_t persona_id = UINT32_MAX;
    // The job's launchd session, independent of its credentials and the
    // foreground user. A daemon it starts gets its own job's session.
    bool system_session = false;
    // Observed at VM/usage queries and interval resets, under the IPC domain
    // mutex. As with peak_resident, no scan on every guest memory operation.
    uint64_t peak_footprint = 0, interval_footprint = 0;
    void observe_footprint(uint64_t current, bool reset = false) {
        peak_footprint = std::max(peak_footprint, current);
        interval_footprint = reset ? current : std::max(interval_footprint, current);
    }
#if defined(_WIN32)
    ProcessClock cpu_clock;
    uint64_t peak_resident = 0; // under the IPC domain mutex
    AudioOutput audio;
    GpuCalls gpu_calls;
    std::mutex metal_mutex;
    FairMutex present_mutex; // the composition of the window, taken before metal_mutex
    std::unique_ptr<MetalGraphics> metal;
    // The graphics device an App's first window needs, opened while the App
    // starts (prepare_metal, bridge.cpp). The first Metal call takes it.
    std::unique_ptr<MetalGraphics> opened_metal; // ready when metal_ahead is
    std::future<void> metal_ahead;
    std::unique_ptr<DropInbox> drops; // only with drag_drop
    std::unique_ptr<RenderWindow> render_window;
    std::unique_ptr<FilePicker> file_picker;
    // The user closed the window, told on its thread. Without a scene host to tell the App, this task just exits.
    std::function<void()> window_closed = [this] { request_exit(0); };
    std::unique_ptr<D3D12Surface> software_surface;
    std::unique_ptr<WindowOverlay> window_overlay;
    std::vector<uint8_t> software_upload;
    uint32_t surface_width = 0, surface_height = 0;
    struct FrameSample { bool metal; int64_t completed_us, present_us; };
    std::chrono::steady_clock::time_point frame_epoch = std::chrono::steady_clock::now();
    std::vector<FrameSample> captured_frames;
    uint64_t last_captured_frame = 0; // under present_mutex
    std::atomic<bool> captured_last{false}; // capture_last_frame() ran
    std::unique_ptr<std::FILE, decltype(&std::fclose)> timing_stream{nullptr, &std::fclose};
    uint64_t window_layer = 0;
    uint32_t scene_width = 0, scene_height = 0; // points, once the App has told; under present_mutex
    bool overlay_held = false; // overlay changes wait for the next base's present; under metal_mutex
#endif
    std::atomic<uint64_t> presented_frames{0}, first_present_us{0};
    std::atomic<uint64_t> software_duplicates{0};
    // Microseconds from runner start to the end of the first present.
    std::atomic<int64_t> first_present_after_start_us{-1};
    // --capture-frame-interval-ms: steady-clock ms of the next due capture, captures taken.
    mutable std::atomic<int64_t> next_capture_ms{0};
    mutable std::atomic<uint32_t> interval_captures{0};
    // UINT32_MAX before the first press; zero after the burst is spent.
    mutable std::atomic<uint32_t> press_captures{UINT32_MAX};
    std::unique_ptr<FrameSummary> frame_summary;
    // Live changes to another thread's effective_priority() must also hold
    // this lock. Lock order: IPC domain -> ulock bucket -> waiter priority.
    // Do not enter IPC, block on a queue or access guest memory under it.
    std::mutex waiter_priority_mutex;
    Kernel kernel;                     // route B: Darwin kernel layer
    KernelFiles files;
    std::mutex keychain_mutex;
    std::shared_ptr<KeychainDatabase> keychain_database;
    struct TaskEvents {
        std::atomic<uint64_t> faults{0}, syscalls_mach{0}, syscalls_unix{0};
        // Mach message accounting is serialized by the IPC domain lock.
        uint64_t messages_sent = 0, messages_received = 0;
    } task_events;
    std::array<uint8_t, 16> executable_uuid{};
    uint32_t executable_platform = 0, executable_sdk = 0;
    bool executable_has_code_signature = false;
    bool native_exec = false, exec_signature_flags_inherited = false;
    bool jumbo_map = false;
    bool increased_memory_limit = false; // com.apple.developer.kernel.increased-memory-limit
    bool jit_entitled = false;
    uint64_t map_limit() const {
        if (!native_exec) return GuestMemory::kAddressLimit;
        return jumbo_map ? layout::kJumboMapEnd : layout::kAppMapEnd;
    }
    std::optional<VerifiedCode> executable_signature;
    std::atomic<bool> invalid_code_pages{false}; // kern_cs.c cs_invalid_page clears CS_VALID for the process
    std::string static_trust_path, cryptex_trust_path; // same pinned payloads for F_ADDSIGS as exec
    std::optional<bool> static_trust;
    std::optional<bool> cryptex_trust;
    std::atomic<bool> allow_low_space_writes{false};
    std::atomic<bool> materialize_dataless{false};
    // kern_fork.c -> kern_proc.c pinsertchild -> memorystatus_add: unmanaged
    // jobs begin with P_MEMSTAT_FREEZE_DISABLED. Guarded by the IPC domain mutex.
    bool freeze_disabled = true;
    // P_MEMSTAT_USE_ELEVATED_INACTIVE_BAND (memorystatus_control 14/15). No
    // jetsam bands run here, so it only records the request. Same mutex.
    bool elevated_inactive_band = false;
    int64_t start_time_us;
    uint64_t start_abstime = 0; // pstats ps_start: mach_absolute_time at task creation
    // The App the runner presents as the focal foreground scene: spawned as an
    // application (PROC_FLAG_APPLICATION) with role TASK_FOREGROUND_APPLICATION.
    bool foreground_application = false;
    bool audio_hal = false; // audiomxd, launched by the runner from the system volume; not a name that an App could take
    bool camera_hal = false; // the system LaunchDaemon that owns the capture driver
    // osfmk/kern/task.c task_set_ca_client_wi: one CA_CLIENT work interval per App task.
    std::atomic<bool> ca_client_work_interval{false};
    struct ExecMapping { uint64_t start, size, header; std::string path; };
    std::vector<ExecMapping> exec_mappings;

    // Lifecycle.
    bool open(const std::string& path, std::string& error);
    std::atomic<bool> exiting{false};
    std::atomic<int> exit_code{0};
    // BSD wait status, separate from the runner's conventional 128+signal.
    std::atomic<uint16_t> wait_status{0};
    bool request_exit(int code, unsigned signal = 0);
    bool request_signal_exit(unsigned signal) { return request_exit(128 + int(signal), signal); }
    void record_fault(const Fault& f);
    std::optional<Fault> first_fault();

    // Threads.
    std::shared_ptr<GuestThread> create_thread(uint64_t stack_size, std::string& error);
    std::shared_ptr<GuestThread> attach_pthread(uint64_t stack);
    std::shared_ptr<GuestThread> find_thread(uint64_t pthread);
    void forget_thread(uint64_t pthread);
    // What the host thread of a guest thread holds as long as it touches this process; it lets go of it last.
    std::shared_ptr<void> host_thread();
    // Also used when a scene host exits while the client still runs.
    bool release_files();
    // kern_exit.c proc_exit and task.c task_terminate_internal, once the kernel space has gone: the descriptors, the
    // address space and the translated code of a process that has ended. What stays tells who it was and how it ended;
    // whoever started it, or was started for it, may still ask. False when one of its threads does not end.
    bool release_resources();
    void wait_after_main_thread_exit(GuestThread& main_thread);
    size_t thread_count();
    std::vector<std::shared_ptr<GuestThread>> threads();

    // Describes a guest address: image+offset, HLE stub or missing symbol.
    std::string describe(uint64_t addr);
    // What the system libraries of the process said about its end, a line each: why libdispatch stopped, "abort() called",
    // an uncaught exception. Empty when none did.
    std::string crash_messages();

    // Guest stdout/stderr.
    void guest_write(int fd, const char* data, size_t n);
    bool guest_write_vectors(int fd, std::span<const GuestIoVec> vectors);
    std::string stdout_snapshot();
    uint64_t stdout_file = 0, stderr_file = 0;
    bool capture_stdout = false; // set before launch for tasks whose stdout goes into a JSON report
    std::string captured_stdout;

    // Kernel entries seen (diagnostics): number -> (count, first description).
    void note_syscall(int64_t number, const std::string& what);
    std::map<int64_t, std::pair<uint64_t, std::string>> syscalls_seen();

    // atexit / __cxa_atexit handlers (fn, arg, has_arg).
    struct AtExit { uint64_t fn, arg; bool has_arg; };
    std::mutex atexit_mutex;
    std::vector<AtExit> atexit_handlers;

private:
    struct HostThreads {
        std::mutex mutex;
        std::condition_variable changed;
        unsigned count = 0;
    };
    const std::shared_ptr<HostThreads> host_threads_ = std::make_shared<HostThreads>();
    // Only the exiting process's worker runs the two stages of teardown.
    std::optional<bool> files_released_;
    std::mutex threads_mutex_;
    std::map<uint64_t, std::shared_ptr<GuestThread>> threads_;
    std::condition_variable threads_changed_;
    std::vector<int> free_cpu_ids_;
    uint64_t next_thread_block_;
    uint64_t next_stack_;
    std::mutex fault_mutex_;
    std::optional<Fault> fault_;
    std::mutex io_mutex_;
    std::mutex syscall_mutex_;
    std::map<int64_t, std::pair<uint64_t, std::string>> syscalls_;
};

// Registers the minimal libsystem / libc / pthread functions (libsystem.cpp).
void register_libsystem(Process& proc);

}  // namespace ipa
