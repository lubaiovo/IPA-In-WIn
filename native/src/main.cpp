// ipa-runner: loads an IPA / .app into a native guest process and runs it.
//
//   ipa-runner <app.ipa|App.app> [options] [-- guest-args...]
//     --report FILE     write a JSON report
//     --load-only       map and fix up images, run nothing
//     --no-init         skip C/C++ initializers
//     --preload PATH    also load a bundle-relative Mach-O (like dlopen) after main
//     --call SYMBOL [N...]  call an exported function with integer args
//                       instead of main (repeat with --repeat K, timed)
//     --repeat K        repetitions for --call (default 1)
//     --trace-hle       log every host function call to stderr
//     --microphone      the paired App may ask its user for the microphone of the PC
//     --camera          allow the foreground App to ask for the PC camera
//     --camera-pattern  use only generated frames, even in combination with --camera
//     --fast-faults     do not halt exactly at faulting loads/stores
//     --host-cache DIR  keep translated guest code and unpacked archives between launches
//     --profile FILE    sample guest threads (scripts/profile_report.py)
//     --dyld-start      kernel exec using on-disk dyld, which enters the cache
//     --dyld-bootstrap FILE  original /usr/lib/dyld (default: beside the cache)
//     --dyld-entry-only diagnose direct cache entry without its predecessor
//     --insert-dylib PATH  insert a bundle-relative dylib into the application (client when paired)
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <chrono>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "layout.h"
#include "host_path.h"
#include "startup_file.h"
#include "shared_cache.h"
#include "display_settings.h"
#include "device_identity.h"
#include "device_tree.h"
#include "sysctl_oids.h"
#include "guest_process.h"
#include "alert.h"
#include "microphone.h"
#include "camera.h"
#include "camera_mf.h"
#include "photo_library.h"
#include "service_history.h"
#include "bridge.h"
#include "graphics_cache.h"
#include "exec.h"
#include "install_entitlements.h"
#include "macho.h"
#include "precompile_app.h"
#include "profiler.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#include <dbghelp.h>
#include "render_window.h"
#include "key_map.h"
#include "media_decoder.h"
#include "ulock_trace.h"
#endif

using namespace ipa;

namespace {

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::string json_escape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                o += b;
            } else {
                o += char(c);
            }
        }
    }
    return o;
}
std::string q(const std::string& s) { return "\"" + json_escape(s) + "\""; }
std::string hexs(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
    return b;
}

struct Args {
    std::string path, report, call;
    std::vector<uint64_t> call_args;
    std::vector<std::string> guest_args;
    std::vector<std::string> preload;
    std::string dyld_cache;                 // route B experiment
    std::vector<std::string> cache_call;    // IMAGE SYMBOL [arg tokens...]
    std::vector<std::string> cache_init;    // images whose initializers run first
    std::string shim;                       // host path of IPAShim.dylib (DYLD_INSERT_LIBRARIES)
    std::string display_settings;
    std::filesystem::path graphics_stop;
    uint32_t exec_timeout_ms = 0;
    int repeat = 1;
    bool load_only = false, no_init = false;
    bool microphone = false, microphone_tone = false;
    bool camera = false, camera_pattern = false;
    bool dyld_start = false, precompile_app = false, check_install = false;
    bool renew_device_udid = false;
    bool dyld_entry_only = false;
    std::string dyld_bootstrap;
    std::string client_app; // launch alongside this job in its bootstrap domain
    std::string device_tree; // the decompressed 21D61 D84AP device tree (device_tree.h)
    bool build_launch_services = false; // run the scene host beside the shipped lsd and keep the database it builds
    std::string launch_services;        // where that database is; beside the shared cache when not said
    ExecInput exec_input;
    Options opts;
    DeviceSettings device_settings;
};

bool parse_args(const std::vector<std::string>& a, Args& out) {
    for (size_t i = 1; i < a.size(); ++i) {
        const std::string& s = a[i];
        if (s == "--") {
            out.guest_args.assign(a.begin() + long(i) + 1, a.end());
            break;
        } else if (s == "--report" && i + 1 < a.size()) {
            out.report = a[++i];
        } else if (s == "--dyld-cache" && i + 1 < a.size()) {
            out.dyld_cache = a[++i];
        } else if (s == "--cache-init" && i + 1 < a.size()) {
            out.cache_init.push_back(a[++i]);
        } else if (s == "--dump-threads") {
            out.opts.dump_threads = true;
        } else if (s == "--trace-kernel") {
            out.opts.trace_kernel = true;
        } else if (s == "--network") {
            out.opts.network = true;
        } else if (s == "--local-network") {
            out.opts.local_network = true;
        } else if (s == "--no-gamepad") {
            out.opts.gamepads = false;
        } else if (s == "--mute-audio") {
            out.opts.mute_audio = true;
        } else if (s == "--camera" || s == "--camera-pattern") {
            out.camera = true;
            if (s == "--camera-pattern") out.camera_pattern = true;
        } else if (s == "--microphone" || s == "--microphone-tone") { // tests: a tone in place of the one of the PC
            out.microphone = true;
            if (s == "--microphone-tone") out.microphone_tone = true; // also when a launcher appends --microphone
        } else if (s == "--trace-network") {
            out.opts.trace_network = true;
        } else if (s == "--frame-changes") {
            out.opts.frame_changes = true;
        } else if (s == "--frame-hashes") {
            out.opts.frame_hashes = true;
        } else if (s == "--host-cache" && i + 1 < a.size()) {
            out.opts.host_cache = std::filesystem::u8path(a[++i]);
        } else if (s == "--profile" && i + 1 < a.size()) {
            profiler::start(std::filesystem::u8path(a[++i]));
        } else if (s == "--strict-signatures") {
            out.opts.signature_policy = SignaturePolicy::Strict;
        } else if (s == "--no-user-session") {
            out.opts.user_session = false;
        } else if (s == "--precompile-app") {
            out.precompile_app = out.dyld_start = true;
        } else if (s == "--check") {
            out.check_install = true;
        } else if (s == "--dyld-start") {
            out.dyld_start = true;
        } else if (s == "--build-launch-services") {
            out.build_launch_services = true;
        } else if (s == "--launch-services" && i + 1 < a.size()) {
            out.launch_services = a[++i];
        } else if (s == "--prepare-graphics") {
            graphics_cache::preparing = true;
        } else if (s == "--graphics-stop" && i + 1 < a.size()) {
            out.graphics_stop = std::filesystem::u8path(a[++i]);
        } else if (s == "--graphics-cache" && i + 1 < a.size()) {
            graphics_cache::root = std::filesystem::u8path(a[++i]);
        } else if (s == "--client-app" && i + 1 < a.size() && out.client_app.empty()) {
            out.client_app = a[++i];
        } else if (s == "--exec-path" && i + 1 < a.size()) {
            const auto& path = a[++i];
            if (!out.exec_input.guest_path.empty() || !path.starts_with('/') || path.ends_with('/') ||
                path.find("//") != path.npos || path.find("/../") != path.npos || path.ends_with("/..") ||
                path.find("/./") != path.npos || path.ends_with("/.")) return false;
            out.exec_input.guest_path = path;
        } else if (s == "--static-trust-cache" && i + 1 < a.size()) {
            out.exec_input.static_trust_cache = a[++i];
            if (out.exec_input.static_trust_cache.empty()) return false;
        } else if (s == "--device-tree" && i + 1 < a.size()) {
            out.device_tree = a[++i];
            if (out.device_tree.empty()) return false;
        } else if (s == "--cryptex-trust-cache" && i + 1 < a.size()) {
            out.exec_input.cryptex_trust_cache = a[++i];
            if (out.exec_input.cryptex_trust_cache.empty()) return false;
        } else if (s == "--launchd-service" && i + 1 < a.size()) {
            const auto& name = a[++i];
            auto& services = out.exec_input.mach_services;
            if (name.empty() || std::find(services.begin(), services.end(), name) != services.end()) return false;
            services.push_back(name);
        } else if (s == "--display-settings" && i + 1 < a.size()) {
            out.display_settings = a[++i];
        } else if (s == "--window" || s == "--hidden-window") {
            out.opts.show_window = true;
            out.opts.hide_window = s == "--hidden-window";
        } else if (s == "--picker-files" && i + 1 < a.size()) {
            out.opts.picker_files.push_back(a[++i]);
        } else if (s == "--photos" && i + 1 < a.size()) {
            out.opts.photo_folder = std::filesystem::u8path(a[++i]);
        } else if (s == "--photo-access" && i + 1 < a.size()) {
            const auto& access = a[++i];
            if (access != "ask" && access != "allow" && access != "deny") return false;
            out.opts.photo_access = access == "ask" ? PhotoAccess::Ask : access == "allow" ? PhotoAccess::Allow : PhotoAccess::Deny;
        } else if (s == "--alert-answers" && i + 1 < a.size()) {
            for (const char c : a[++i]) { // "01": a button for each alert
                if (c < '0' || c > '2') return false;
                out.opts.alert_answers.push_back(c - '0');
            }
#ifdef _WIN32
        } else if (s == "--key-map" && i + 1 < a.size() && !out.opts.key_map) {
            out.opts.key_map = KeyMap::load(std::filesystem::u8path(a[++i]));
        } else if (s == "--key-map-folder" && i + 1 < a.size() && out.opts.key_map_folder.empty()) {
            out.opts.key_map_folder = std::filesystem::u8path(a[++i]);
            if (out.opts.key_map_folder.empty()) return false;
        } else if (s == "--drag-drop") {
            out.opts.drag_drop = true;
#endif
        } else if (s == "--window-icon" && i + 1 < a.size()) {
            out.opts.window_icon = std::filesystem::u8path(a[++i]);
        } else if (s == "--window-color" && i + 1 < a.size()) {
            const auto& color = a[++i]; // RRGGBB
            if (color.size() != 6 || color.find_first_not_of("0123456789abcdefABCDEF") != color.npos) return false;
            out.opts.window_tint = uint32_t(std::stoul(color, nullptr, 16));
        } else if (s == "--device-state" && i + 1 < a.size()) {
            out.opts.device_state = std::filesystem::u8path(a[++i]);
            out.opts.persist_data_volume = true;
        } else if (s == "--renew-device-udid") {
            out.renew_device_udid = true;
        } else if (s == "--capture-frame" && i + 1 < a.size()) {
            out.opts.capture_frame = std::filesystem::u8path(a[++i]);
            if (out.opts.capture_frame.extension() != ".bmp") return false;
        } else if (s == "--frame-summary") {
            out.opts.frame_summary = true;
        } else if (s == "--frame-timings" && i + 1 < a.size()) {
            out.opts.frame_timings = std::filesystem::u8path(a[++i]);
            if (out.opts.frame_timings.empty()) return false;
        } else if ((s == "--capture-frame-count" || s == "--capture-frame-start" || s == "--capture-frame-step" ||
                    s == "--capture-frame-interval-ms" || s == "--capture-after-press" ||
                    s == "--exec-timeout-ms") && i + 1 < a.size()) {
            const auto& n = a[++i];
            if (n.empty() || n.find_first_not_of("0123456789") != n.npos || n.size() > 9) return false;
            auto value = uint32_t(std::stoul(n));
            if (!value) return false;
            if (s == "--exec-timeout-ms") out.exec_timeout_ms = value;
            else if (s == "--capture-frame-count") out.opts.capture_frame_count = value;
            else if (s == "--capture-frame-step") out.opts.capture_frame_step = value;
            else if (s == "--capture-frame-interval-ms") out.opts.capture_frame_interval_ms = value;
            else if (s == "--capture-after-press") {
                if (value > 120) return false;
                out.opts.capture_after_press = value;
            }
            else out.opts.capture_frame_start = value;
        } else if (s == "--shim" && i + 1 < a.size()) {
            out.shim = a[++i];
        } else if (s == "--diag-amfi-policy" && i + 1 < a.size()) {
            out.opts.diag_amfi_policy = std::stoull(a[++i], nullptr, 0);
        } else if (s == "--backtrace-syscall" && i + 1 < a.size()) {
            out.opts.backtrace_syscalls.push_back(std::stoll(a[++i], nullptr, 0));
        } else if (s == "--exec-env" && i + 1 < a.size()) {
            const auto& variable = a[++i];
            const auto equals = variable.find('=');
            if (equals == 0 || equals == variable.npos) return false;
            out.exec_input.environment.push_back(variable);
        } else if (s == "--diag-env" && i + 1 < a.size()) {
            const auto& variable = a[++i];
            const auto equals = variable.find('=');
            if (equals == 0 || equals == variable.npos) return false;
            out.opts.diagnostic_environment.push_back(variable);
        } else if (s == "--insert-dylib" && i + 1 < a.size()) {
            out.exec_input.insert_libraries.push_back(a[++i]);
        } else if (s == "--dyld-entry-only") {
            out.dyld_start = true;
            out.dyld_entry_only = true;
        } else if (s == "--dyld-bootstrap" && i + 1 < a.size()) {
            out.dyld_bootstrap = a[++i];
        } else if (s == "--syscall-enosys") {
            out.opts.syscall_enosys = true;
        } else if (s == "--cache-call" && i + 2 < a.size()) {
            out.cache_call = {a[i + 1], a[i + 2]};
            i += 2;
            while (i + 1 < a.size() && a[i + 1].rfind("--", 0) != 0) out.cache_call.push_back(a[++i]);
        } else if (s == "--preload" && i + 1 < a.size()) {
            out.preload.push_back(a[++i]);
        } else if (s == "--load-only") {
            out.load_only = true;
        } else if (s == "--no-init") {
            out.no_init = true;
        } else if (s == "--trace-hle") {
            out.opts.trace_hle = true;
        } else if (s == "--fast-faults") {
            out.opts.precise_faults = false;
        } else if (s == "--repeat" && i + 1 < a.size()) {
            out.repeat = std::max(1, std::stoi(a[++i]));
        } else if (s == "--call" && i + 1 < a.size()) {
            out.call = a[++i];
            auto is_number = [](const std::string& v) {
                const size_t d = !v.empty() && v[0] == '-' ? 1 : 0;  // "-5" yes, "--repeat" no
                return v.size() > d && std::isdigit(uint8_t(v[d]));
            };
            while (i + 1 < a.size() && is_number(a[i + 1])) {
                const std::string& v = a[++i];
                out.call_args.push_back(v[0] == '-' ? uint64_t(std::stoll(v, nullptr, 0)) : std::stoull(v, nullptr, 0));
            }
        } else if (out.path.empty() && s.rfind("--", 0) != 0) {
            out.path = s;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", s.c_str());
            return false;
        }
    }
    if (out.exec_timeout_ms && !out.dyld_start) return false;
    if (out.opts.frame_hashes && out.opts.frame_timings.empty()) return false;
    return !out.path.empty() || ((!out.cache_call.empty() || !out.cache_init.empty()) && !out.dyld_cache.empty());
}

// Where a firmware's LaunchServices database is kept: made on this computer from the system in the same folder.
bool valid_cache_name(const std::string& name) {
    return !name.empty() && name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_") == name.npos;
}

std::filesystem::path launch_services_directory(const Args& args) {
    if (!args.launch_services.empty()) return std::filesystem::u8path(args.launch_services);
    if (args.dyld_cache.empty()) return {};
    return std::filesystem::u8path(args.dyld_cache).parent_path() / "launch-services";
}

#ifdef _WIN32
// Work beside or before an App. One that was itself started at the lowest priority stays there.
DWORD background_priority() {
    return GetPriorityClass(GetCurrentProcess()) == IDLE_PRIORITY_CLASS ? IDLE_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS;
}
#endif

// The class-1 container path, Info.plist and the signed executable
// determine the installed client's record. Reject a stale per-App store
// before launching any guest threads (including the LS reader).
static std::string installed_store_key(const Bundle& bundle, const VerifiedCode& code,
                                       const std::vector<uint8_t>& info) {
    const auto hash = sha256(info);
    std::string key = bundle.app_name;
    key.append(reinterpret_cast<const char*>(hash.data()), hash.size());
    key.append(reinterpret_cast<const char*>(code.cdhash.data()), code.cdhash.size());
    return key;
}

bool launch_services_complete(const std::filesystem::path& directory) {
    std::error_code ec;
    for (const char* name : kLaunchServicesFiles) if (!std::filesystem::exists(directory / name, ec)) return false;
    return std::filesystem::exists(directory / feature_flags_file(), ec);
}

#ifdef _WIN32
// Starts --build-launch-services with its output in `log`; with a client, for that App's own database. The process
// ends with `job` if given. Null if it did not start.
HANDLE start_launch_services_build(const Args& args, const std::string& scene_host, const std::string& client,
                                   const std::filesystem::path& directory, HANDLE log, HANDLE job = nullptr) {
    wchar_t runner[32768];
    if (!GetModuleFileNameW(nullptr, runner, DWORD(std::size(runner)))) return nullptr;
    std::wstring command;
    const auto add = [&](const std::filesystem::path& argument) { command += L'"' + argument.wstring() + L"\" "; };
    add(runner);
    add(std::filesystem::u8path(scene_host));
    command += L"--build-launch-services --dyld-cache ";
    add(std::filesystem::u8path(args.dyld_cache));
    command += L"--launch-services ";
    add(directory);
    command += L"--shim ";
    add(std::filesystem::u8path(args.shim));
    if (!client.empty()) {
        command += L"--client-app ";
        add(std::filesystem::u8path(client));
        command += L"--mute-audio --fast-faults --host-cache ";
        add(args.opts.host_cache);
        if (args.opts.signature_policy == SignaturePolicy::Strict) command += L"--strict-signatures ";
    }
    for (const auto& [option, file] : {std::pair{L"--static-trust-cache ", &args.exec_input.static_trust_cache},
                                       {L"--cryptex-trust-cache ", &args.exec_input.cryptex_trust_cache}})
        if (!file->empty()) { command += option; add(std::filesystem::u8path(*file)); }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = log;
    // Only the log is inherited, not what else this process was given.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::vector<uint8_t> attributes(size);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    PROCESS_INFORMATION process{};
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 2, 0, &size)) return nullptr;
    if (UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &log, sizeof log, nullptr, nullptr) &&
        (!job || UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, nullptr, nullptr)) &&
        CreateProcessW(runner, command.data(), nullptr, nullptr, TRUE,
                       CREATE_NO_WINDOW | background_priority() | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                       &startup.StartupInfo, &process))
        CloseHandle(process.hThread);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    return process.hProcess;
}

HANDLE create_build_log(const std::filesystem::path& file) {
    SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
    return CreateFileW(file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherited, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}
#endif

// The firmware is there but its database is not: it was prepared by an earlier version, or lsd did not finish then. This
// starts --build-launch-services beside an App's launch, which goes on without it. What the build prints is kept, and
// held open while it runs, so that it runs once at a time and is tried again only by a newer runner or a day later.
void build_launch_services_beside(const Args& args, const std::filesystem::path& directory) {
#ifdef _WIN32
    std::error_code ec;
    wchar_t runner[32768];
    if (launch_services_complete(directory) || !GetModuleFileNameW(nullptr, runner, DWORD(std::size(runner)))) return;
    std::filesystem::create_directories(directory, ec);
    const auto log = directory / "build.log";
    if (const auto tried = std::filesystem::last_write_time(log, ec); !ec && tried >= std::filesystem::last_write_time(runner, ec) &&
        std::filesystem::file_time_type::clock::now() - tried < std::chrono::hours(24)) return;
    const HANDLE output = create_build_log(log);
    if (output == INVALID_HANDLE_VALUE) return; // another launch is at it, or the folder cannot be written
    if (const HANDLE process = start_launch_services_build(args, args.path, {}, directory, output)) CloseHandle(process);
    CloseHandle(output);
#endif
}

// The database one App was installed into: what BackgroundTasks and iCloud's key-value store look the App up in.
// --precompile-app builds it in the host cache. An App without it runs with the firmware's, as before.
struct InstalledStore {
    std::filesystem::path base; // DIR/installed/BUNDLE-ID, without the suffix
    std::string stamp;          // the App's folder name, Info.plist and main executable
    std::filesystem::path with(const char* suffix) const { auto path = base; path += suffix; return path; }
    std::filesystem::path directory() const { return with(".store"); }
    static std::string content(const std::filesystem::path& file) {
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    bool ready() const { return launch_services_complete(directory()) && content(directory() / "Client.stamp") == stamp; }
    // The same build of the App and of the runner does not get a second try.
    std::string attempt() const {
        std::error_code ec;
        wchar_t runner[32768];
        if (!GetModuleFileNameW(nullptr, runner, DWORD(std::size(runner)))) return stamp;
        return stamp + std::to_string(std::filesystem::last_write_time(runner, ec).time_since_epoch().count());
    }
    bool failed() const { return content(with(".failed")) == attempt(); }
};

std::optional<InstalledStore> installed_store(const Args& args, const std::string& app) {
    namespace fs = std::filesystem;
    if (app.empty() || args.opts.host_cache.empty() || args.shim.empty()) return {};
    std::error_code ec;
    const auto root = fs::u8path(app);
    const auto plist = InstalledStore::content(root / "Info.plist");
    auto info = read_info_plist({plist.begin(), plist.end()});
    const auto &name = info["CFBundleIdentifier"], &main = info["CFBundleExecutable"];
    if (!valid_cache_name(name) || main.empty() || main == "." || main == ".." || main.find_first_of("/\\:") != main.npos ||
        main.find('\0') != main.npos) return {};
    const auto executable = root / fs::u8path(main);
    const auto size = fs::file_size(executable, ec);
    if (ec) return {};
    const auto written = fs::last_write_time(executable, ec).time_since_epoch().count();
    if (ec) return {};
    const auto folder = root.filename().u8string();
    std::string identity(folder.begin(), folder.end());
    identity += '\0' + plist + '\0' + std::to_string(size) + ' ' + std::to_string(written);
    std::string stamp;
    for (const uint8_t byte : sha256({reinterpret_cast<const uint8_t*>(identity.data()), identity.size()}))
        for (const int half : {byte >> 4, byte & 15}) stamp += "0123456789abcdef"[half];
    return InstalledStore{args.opts.host_cache / "installed" / name, std::move(stamp)};
}

// Runs the build and waits for it. The build ends with this process, and what it had is not used: the finished
// folder appears under its own name.
bool build_installed_store(const Args& args, const std::string& scene_host, const std::string& app, const InstalledStore& store) {
#ifdef _WIN32
    std::error_code ec;
    std::filesystem::create_directories(store.base.parent_path(), ec);
    const auto fresh = store.with(".new");
    std::filesystem::remove_all(fresh, ec);
    const HANDLE output = create_build_log(store.with(".log"));
    if (output == INVALID_HANDLE_VALUE) return false;
    const HANDLE job = CreateJobObjectW(nullptr, nullptr); // closed only by the end of this process
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    DWORD code = 1;
    if (job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits))
        if (const HANDLE process = start_launch_services_build(args, scene_host, app, fresh, output, job)) {
            WaitForSingleObject(process, INFINITE); // it has a time limit of its own
            GetExitCodeProcess(process, &code);
            CloseHandle(process);
        }
    CloseHandle(output);
    if (!code) {
        std::ofstream(fresh / "Client.stamp", std::ios::binary) << store.stamp;
        std::filesystem::remove_all(store.directory(), ec);
        std::filesystem::rename(fresh, store.directory(), ec);
        if (!ec && store.ready()) {
            std::filesystem::remove(store.with(".failed"), ec);
            return true;
        }
    }
    std::filesystem::remove_all(fresh, ec);
    std::ofstream(store.with(".failed"), std::ios::binary) << store.attempt();
#endif
    return false;
}

// Takes the database the scene host left on the device (LaunchServices.m). Each file appears complete, the one that
// a launch needs last.
bool keep_launch_services(Process& scene_host, const std::filesystem::path& directory) {
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    for (const char* name : kLaunchServicesFiles) {
        const auto bytes = scene_host.files.read_device_file(std::string("/private/var/tmp/") + name);
        if (!bytes || bytes->empty()) { std::fprintf(stderr, "no %s on the device\n", name); return false; }
        auto part = directory / name;
        part += ".part" + std::to_string(GetCurrentProcessId());
        {
            std::ofstream out(part, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes->data()), std::streamsize(bytes->size()));
            out.close();
            if (!out) { std::fprintf(stderr, "cannot write %s\n", part.string().c_str()); std::filesystem::remove(part, ec); return false; }
        }
        std::filesystem::rename(part, directory / name, ec);
        if (ec) { std::fprintf(stderr, "cannot keep %s: %s\n", name, ec.message().c_str()); std::filesystem::remove(part, ec); return false; }
    }
    return true;
}

// Builds argv/envp/apple in guest memory. Returns {argc, argv, envp, apple}.
std::array<uint64_t, 4> build_args(Process& p, const std::string& exe, const std::vector<std::string>& extra) {
    auto put = [&](const std::string& s) {
        const uint64_t a = p.heap.alloc(s.size() + 1);
        std::memcpy(p.mem.ptr(a), s.c_str(), s.size() + 1);
        return a;
    };
    const std::string app = "/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000000/" +
                            p.bundle->app_name;
    std::vector<uint64_t> argv{put(app + "/" + exe)};
    for (auto& s : extra) argv.push_back(put(s));
    const uint64_t argv_addr = p.heap.alloc((argv.size() + 1) * 8, 16, true);
    for (size_t i = 0; i < argv.size(); ++i) p.mem.store<uint64_t>(argv_addr + i * 8, argv[i]);
    const uint64_t envp = p.heap.alloc(8, 16, true);
    const uint64_t apple = p.heap.alloc(16, 16, true);
    p.mem.store<uint64_t>(apple, put("executable_path=" + app + "/" + exe));
    return {argv.size(), argv_addr, envp, apple};
}

}  // namespace

// --cache-call IMAGE SYMBOL [args]: calls a function of the real system
// library inside the shared cache. Argument tokens:
//   123 / 0x7b / -5     integer
//   s:TEXT              pointer to a NUL-terminated guest copy of TEXT
//   buf:N               pointer to a zeroed N-byte guest buffer, printed after the call
//   va:ITEM,ITEM,...    pointer to a Darwin va_list (8-byte slots); items are integers or s:TEXT
// Runs the C/C++ initializers of cache images the way dyld does
// (argc, argv, envp, apple, ProgramVars*). Returns false when the guest stopped.
static bool run_cache_initializers(Process& proc, GuestThread& thread, const std::vector<std::string>& images) {
    auto put = [&](const std::string& s) {
        const uint64_t a = proc.heap.alloc(s.size() + 1);
        std::memcpy(proc.mem.ptr(a), s.c_str(), s.size() + 1);
        return a;
    };
    const std::string exe = "/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000000/Probe.app/Probe";
    // apple[] strings as xnu exec_add_apple_strings provides them (values are
    // fixed so runs are reproducible; ptr_munge/stack_guard must be non-zero).
    char buf[160];
    std::vector<std::string> apple_strings{"executable_path=" + exe};
    std::snprintf(buf, sizeof buf, "ptr_munge=0x%llx", 0x5a3c7e19d2b46f01ull);
    apple_strings.push_back(buf);
    const uint64_t top = thread.stack_low + thread.stack_size;
    std::snprintf(buf, sizeof buf, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx", (unsigned long long)top,
                  (unsigned long long)thread.stack_size, (unsigned long long)thread.stack_low,
                  (unsigned long long)thread.stack_size);
    apple_strings.push_back(buf);
    std::snprintf(buf, sizeof buf, "th_port=0x%x", proc.kernel.thread_port(thread.pthread_self()));
    apple_strings.push_back(buf);
    apple_strings.push_back("stack_guard=0x7c3f8a21e95d4600");
    apple_strings.push_back("malloc_entropy=0x2f6b9d1c84e3a057,0x91d4c6e27b0f3a58");
    apple_strings.push_back("arm64e_abi=os");
    const uint64_t argv = proc.heap.alloc(16, 16, true), envp = proc.heap.alloc(16, 16, true);
    const uint64_t apple = proc.heap.alloc((apple_strings.size() + 1) * 8, 16, true);
    proc.mem.store<uint64_t>(argv, put(exe));
    for (size_t i = 0; i < apple_strings.size(); ++i) proc.mem.store<uint64_t>(apple + i * 8, put(apple_strings[i]));
    const uint64_t cells = proc.heap.alloc(64, 16, true);  // argc, argv, environ, progname storage
    proc.mem.store<uint64_t>(cells, 1);
    proc.mem.store<uint64_t>(cells + 8, argv);
    proc.mem.store<uint64_t>(cells + 16, envp);
    proc.mem.store<uint64_t>(cells + 24, put("Probe"));
    for (const auto& name : images) {
        auto idx = proc.cache->image_index(name);
        if (!idx) {
            std::fprintf(stderr, "no cache image matching %s\n", name.c_str());
            return false;
        }
        const CacheImage& img = proc.cache->images()[size_t(*idx)];
        auto d = proc.cache->details(img);
        std::vector<uint64_t> inits;
        for (auto& s : d->segments)
            for (auto& sec : s.sections) {
                if ((sec.flags & 0xff) == 0x9)
                    for (uint64_t o = 0; o + 8 <= sec.size; o += 8) inits.push_back(proc.mem.load<uint64_t>(sec.addr + o).value_or(0));
                if ((sec.flags & 0xff) == 0x16)
                    for (uint64_t o = 0; o + 4 <= sec.size; o += 4) inits.push_back(img.address + proc.mem.load<uint32_t>(sec.addr + o).value_or(0));
            }
        // ProgramVars: mh, &NXArgc, &NXArgv, &environ, &__progname
        const uint64_t vars = proc.heap.alloc(40, 16, true);
        const uint64_t vals[5] = {img.address, cells, cells + 8, cells + 16, cells + 24};
        for (int k = 0; k < 5; ++k) proc.mem.store<uint64_t>(vars + k * 8, vals[k]);
        std::fprintf(stderr, "[cache-init] %s: %zu initializer(s)\n", img.path.c_str(), inits.size());
        for (uint64_t fn : inits) {
            const auto t = Clock::now();
            RunResult r = thread.call(fn, {1, argv, envp, apple, vars});
            if (r.stop != Stop::Returned) {
                auto f = thread.fault ? thread.fault : proc.first_fault();
                std::fprintf(stderr, "[cache-init] initializer %s stopped: %s\n  pc=%s\n  lr=%s\nbacktrace:\n%s",
                             proc.describe(fn).c_str(), f ? f->what.c_str() : "?", f ? proc.describe(f->pc).c_str() : "?",
                             f ? proc.describe(f->lr).c_str() : "?", f ? f->backtrace.c_str() : "");
                return false;
            }
            std::fprintf(stderr, "[cache-init] initializer %s returned (%.1f ms)\n", proc.describe(fn).c_str(), ms_since(t));
        }
    }
    return true;
}

// An allocator that ran out of address space looks like any other fault.
static void print_memory(Process& proc) {
    std::map<std::pair<std::string, unsigned>, std::pair<uint64_t, unsigned>> kinds;
    uint64_t total = 0, hole = 0, at = layout::kMmapBase;
    for (const auto& r : proc.mem.regions(layout::kMmapBase, proc.map_limit())) {
        auto& k = kinds[{r.tag, r.alias}];
        k.first += r.size;
        ++k.second;
        total += r.size;
        if (r.start > at) hole = std::max(hole, r.start - at);
        at = r.start + r.size;
    }
    hole = std::max(hole, proc.map_limit() - std::min(at, proc.map_limit()));
    std::fprintf(stderr, "[exec] application memory: %llu MB mapped, largest hole %llu MB\n",
                 (unsigned long long)(total >> 20), (unsigned long long)(hole >> 20));
    for (const auto& [kind, sum] : kinds)
        if (sum.first >= 16 << 20) std::fprintf(stderr, "  %6llu MB in %u regions: %s, VM tag %u\n",
            (unsigned long long)(sum.first >> 20), sum.second, kind.first.c_str(), kind.second);
}

static void print_syscalls(Process& proc) {
    for (auto& [num, e] : proc.syscalls_seen())
        std::fprintf(stderr, "[syscall] %6lld x%-6llu %s\n", (long long)num, (unsigned long long)e.first, e.second.c_str());
}

static int run_cache_call(Process& proc, const Args& args) {
    std::string error;
    auto thread = proc.create_thread(args.opts.main_stack, error);
    if (!thread) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 3;
    }
    GuestThread::current = thread.get();
    if (!args.cache_init.empty()) {
        const bool ok = run_cache_initializers(proc, *thread, args.cache_init);
        print_syscalls(proc);
        if (!ok) return 134;
    }
    if (args.cache_call.empty()) return 0;
    const std::string& image = args.cache_call[0];
    const std::string symbol = args.cache_call[1][0] == '_' ? args.cache_call[1] : "_" + args.cache_call[1];
    auto idx = proc.cache->image_index(image);
    if (!idx) {
        std::fprintf(stderr, "no cache image matching %s\n", image.c_str());
        return 4;
    }
    auto fn = proc.cache->find_export(*idx, symbol);
    if (!fn) {
        std::fprintf(stderr, "%s does not export %s\n", proc.cache->images()[size_t(*idx)].path.c_str(), symbol.c_str());
        return 4;
    }
    auto put_string = [&](const std::string& s) {
        const uint64_t a = proc.heap.alloc(s.size() + 1);
        std::memcpy(proc.mem.ptr(a), s.c_str(), s.size() + 1);
        return a;
    };
    auto number = [](const std::string& s) {
        return s[0] == '-' ? uint64_t(std::stoll(s, nullptr, 0)) : uint64_t(std::stoull(s, nullptr, 0));
    };
    std::vector<uint64_t> regs;
    std::vector<std::pair<uint64_t, uint64_t>> buffers;
    for (size_t i = 2; i < args.cache_call.size() && regs.size() < 8; ++i) {
        const std::string& tok = args.cache_call[i];
        if (tok.rfind("s:", 0) == 0) {
            regs.push_back(put_string(tok.substr(2)));
        } else if (tok.rfind("buf:", 0) == 0) {
            const uint64_t n = number(tok.substr(4));
            const uint64_t a = proc.heap.alloc(n, 16, true);
            buffers.push_back({a, n});
            regs.push_back(a);
        } else if (tok.rfind("va:", 0) == 0) {
            std::vector<uint64_t> slots;
            std::string rest = tok.substr(3);
            size_t p = 0;
            while (p <= rest.size()) {
                const size_t q = rest.find(',', p);
                const std::string item = rest.substr(p, q == std::string::npos ? std::string::npos : q - p);
                if (!item.empty()) slots.push_back(item.rfind("s:", 0) == 0 ? put_string(item.substr(2)) : number(item));
                if (q == std::string::npos) break;
                p = q + 1;
            }
            const uint64_t a = proc.heap.alloc(std::max<size_t>(slots.size(), 1) * 8, 16, true);
            for (size_t k = 0; k < slots.size(); ++k) proc.mem.store<uint64_t>(a + k * 8, slots[k]);
            regs.push_back(a);
        } else {
            regs.push_back(number(tok));
        }
    }
    regs.resize(8, 0);
    std::fprintf(stderr, "[cache-call] %s %s at %s\n", proc.cache->images()[size_t(*idx)].path.c_str(), symbol.c_str(),
                 proc.describe(*fn).c_str());
    std::vector<double> times;
    RunResult r;
    for (int k = 0; k < args.repeat; ++k) {
        for (auto& [a, n] : buffers) std::memset(proc.mem.ptr(a), 0, n);
        const auto t = Clock::now();
        r = thread->call(*fn, {regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7]});
        times.push_back(ms_since(t));
        if (r.stop != Stop::Returned) break;
    }
    if (r.stop != Stop::Returned) {
        auto f = thread->fault ? thread->fault : proc.first_fault();
        std::fprintf(stderr, "guest stopped (%s): %s\n  pc=%s\n  lr=%s\n",
                     r.stop == Stop::Fault ? "fault" : "exit", f ? f->what.c_str() : "?",
                     f ? proc.describe(f->pc).c_str() : "?", f ? proc.describe(f->lr).c_str() : "?");
        return 134;
    }
    std::sort(times.begin(), times.end());
    std::printf("%s -> %lld (0x%llx)\n", symbol.c_str(), (long long)r.x0, (unsigned long long)r.x0);
    for (auto& [a, n] : buffers) {
        const char* s = reinterpret_cast<const char*>(proc.mem.ptr(a));
        std::printf("buffer: \"%.*s\"\n", int(strnlen(s, size_t(n))), s);
    }
    std::fprintf(stderr, "[cache-call] x%d median %.4f ms, first %.4f ms (includes JIT compile)\n", args.repeat,
                 times[times.size() / 2], times.front());
    auto counts = proc.hle.call_counts();
    for (auto& c : counts) std::fprintf(stderr, "[cache-call] host function %s called %llu time(s)\n", c.name.c_str(),
                                        (unsigned long long)c.calls);
    return 0;
}

struct RootResult {
    std::shared_ptr<const RootVolume> volume; // null: this device image has no archive
    std::string error;
};
// The device's sealed system volume, kept as an archive (see root_volume.h).
static RootResult open_root_volume(const std::string& cache) {
    const auto rootfs = std::filesystem::u8path(cache).parent_path() / "rootfs.tar";
    std::error_code ec;
    if (!std::filesystem::exists(rootfs, ec)) return {};
    const auto t0 = Clock::now();
    auto archive = std::make_shared<RootVolume>();
    RootResult result;
    if (!archive->open(rootfs, result.error)) return result;
    std::fprintf(stderr, "[rootfs] %zu entries, %.0f MiB, %.0f ms\n", archive->entry_count(),
                 double(archive->archive_bytes()) / 1048576.0, ms_since(t0));
    result.volume = std::move(archive);
    return result;
}

static bool map_system(Process& proc, const std::string& cache, std::string& error, std::shared_future<RootResult> volume,
                       std::shared_ptr<const DyldCache> files = {}) {
    // Jobs remain in the shutdown report after releasing their VM. Share only
    // the immutable input files. Each task still verifies and maps its own VM.
    if (!files) {
        auto opened = std::make_shared<DyldCache>();
        if (!opened->open(std::filesystem::u8path(cache), error)) return false;
        files = std::move(opened);
    }
    proc.cache = std::move(files);
    SharedCacheStats cs;
    if (!map_shared_cache(proc.mem, *proc.cache, cs, error, proc.opts.signature_policy) || !proc.kernel.map_commpage(error)) return false;
    if (const auto& opened = volume.get(); !opened.error.empty()) { error = opened.error; return false; }
    else proc.rootfs = opened.volume;
    // Supplemental on-disk system files from this device/build. dyld still
    // opens them through the read-only vnode layer and performs its own dlopen.
    // A task that shares another's file system finds them there already.
    const bool installed = proc.files.install_system_files([&] {
    const auto root = host_tree_root(std::filesystem::u8path(cache).parent_path() / "root");
    std::error_code ec;
    if (std::filesystem::exists(root, ec)) {
        std::filesystem::recursive_directory_iterator it(root, ec), end;
        while (!ec && it != end) {
            const auto status = it->symlink_status(ec);
            if (ec) break;
            if (std::filesystem::is_symlink(status)) it.disable_recursion_pending();
            if (std::filesystem::is_regular_file(status)) {
                const auto rel = it->path().lexically_relative(root).generic_u8string();
                const std::string guest = "/" + std::string(rel.begin(), rel.end());
                std::ifstream in(it->path(), std::ios::binary);
                if (!in) { error = "cannot open system vnode " + guest; return false; }
                auto bytes = read_startup_file(in);
                if (in.bad()) { error = "cannot read system vnode " + guest; return false; }
                proc.files.add_file(guest, std::move(bytes));
            }
            it.increment(ec);
        }
    }
    if (ec) { error = "cannot read system vnode directory: " + ec.message(); return false; }
    // APFS links are imported as guest metadata. Resolve them in the guest VFS,
    // without following reparse points or requiring Windows symlink privileges.
    const auto manifest = root.parent_path() / "cryptex-symlinks.tsv";
    if (std::filesystem::exists(manifest, ec)) {
        std::ifstream input(manifest);
        if (!input) { error = "cannot open Cryptex symlink manifest"; return false; }
        for (std::string line; std::getline(input, line);) {
            const auto tab = line.find('\t');
            const auto target = tab == std::string::npos ? std::string{} : line.substr(tab + 1);
            const auto path = line.substr(0, tab);
            if (!path.starts_with("/private/preboot/Cryptexes/OS/") || target.empty() ||
                target == "." || target == ".." || target.find_first_of("/\\\t\r") != std::string::npos ||
                !proc.files.add_system_symlink(path, target)) {
                error = "invalid or conflicting Cryptex symlink: " + path;
                return false;
            }
        }
        if (input.bad()) { error = "cannot read Cryptex symlink manifest"; return false; }
    }
    if (ec) { error = "cannot inspect Cryptex symlink manifest: " + ec.message(); return false; }
    // Modes of the supplemental files: the Cryptex copies, and files of
    // /private/etc that the system archive could not read (master.passwd is
    // 0600 root, read by libinfo's file module when the caller is root).
    const auto permissions = root.parent_path() / "cryptex-modes.tsv";
    if (std::filesystem::exists(permissions, ec)) {
        std::ifstream input(permissions);
        if (!input) { error = "cannot open Cryptex file modes"; return false; }
        for (std::string line; std::getline(input,line);) {
            std::istringstream fields(line);
            uint32_t mode, owner, group;
            std::string path;
            if (!(fields >> std::oct >> mode >> std::dec >> owner >> group) || fields.get() != '\t' ||
                !std::getline(fields,path) || !(path.starts_with("/private/preboot/Cryptexes/OS/") || path.starts_with("/private/etc/")) ||
                !proc.files.set_system_file_mode(path, mode, owner, group)) {
                error = "invalid or conflicting Cryptex file mode: " + path;
                return false;
            }
        }
        if (input.bad()) { error = "cannot read Cryptex file modes"; return false; }
    }
    if (ec) { error = "cannot inspect Cryptex file modes: " + ec.message(); return false; }
    return true;
    });
    if (!installed) {
        if (error.empty()) error = "the system files of the shared file system are unavailable";
        return false;
    }
    if (cs.cow_bytes)
        std::fprintf(stderr, "[cache-cow] %.2f MiB, reused %.2f MiB\n", cs.cow_bytes / 1048576.0, cs.reused / 1048576.0);
    std::fprintf(stderr, "[cache] %s, %zu images, %llu mappings, %.0f MiB, slide info v%u: %llu plain + %llu auth pointers, %.0f ms\n",
                 proc.cache->magic.c_str(), proc.cache->images().size(), (unsigned long long)cs.mappings,
                 double(cs.bytes) / 1048576.0, cs.slide_info_version, (unsigned long long)cs.plain_pointers,
                 (unsigned long long)cs.auth_pointers, cs.ms);
    return true;
}

struct ExecResult {
    int code;
    std::optional<Fault> fault;
    std::string main_backtrace;
};

// Read only the installed directory's plist. Bundle::open also enumerates
// resources, which would make checking every App at Studio startup costly.
static bool install_receipt(const Args& args, const Process* writer = nullptr) {
    namespace fs = std::filesystem;
    const auto root = fs::u8path(args.client_app.empty() ? args.path : args.client_app);
    const auto plist = root / "Info.plist";
    std::ifstream in(plist, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() <= 0 || in.tellg() > (16 << 20)) return false;
    std::vector<uint8_t> data(static_cast<size_t>(in.tellg()));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(data.data()), data.size())) return false;
    auto info = read_info_plist(data);
    const auto& name = info["CFBundleIdentifier"];
    const auto& main = info["CFBundleExecutable"];
    if (!valid_cache_name(name) || (writer && name != writer->bundle_identifier) ||
        main.empty() || main == "." || main == ".." || main.find_first_of("/\\:") != main.npos ||
        main.find('\0') != main.npos) return false;
    const auto cache = fs::u8path(args.dyld_cache);
    std::vector<fs::path> inputs{root, plist, root / fs::u8path(main), cache,
        args.dyld_bootstrap.empty() ? cache.parent_path() / "dyld" : fs::u8path(args.dyld_bootstrap)};
    if (!args.shim.empty()) inputs.push_back(fs::u8path(args.shim));
    for (const auto& lib : args.exec_input.insert_libraries) {
        const auto path = fs::u8path(lib);
        if (path.empty() || path.has_root_path() || lib.find_first_of(":\\") != lib.npos ||
            std::find(path.begin(), path.end(), L"..") != path.end()) return false;
        inputs.push_back(root / path);
    }
    return Translations::install_receipt(args.opts.host_cache / "translations" / (name + ".bin"),
                                         inputs, args.opts.signature_policy == SignaturePolicy::Strict,
                                         !args.shim.empty(), writer != nullptr);
}

static void configure_translations(Process& proc) {
    // One file per task, named after its bundle.
    if (!proc.opts.host_cache.empty()) {
        const auto& name = proc.bundle_identifier;
        if (valid_cache_name(name))
            proc.translations.keep_in(proc.opts.host_cache / "translations" / (name + ".bin"), GuestMemory::kCacheBase, GuestMemory::kCacheEnd,
                                      [&proc](uint64_t address, uint32_t* words, size_t count) {
                return proc.mem.fetch_instructions(address, words, count);
            });
        if (proc.foreground_application)
            proc.translations.recompile_on_upgrade([&proc](uint64_t address, uint32_t* words, size_t count) {
                return proc.mem.fetch_image_instructions(address, words, count);
            });
    }
}

static ExecResult start_exec(Process& proc, GuestThread& thread, const ExecImage& image, uint32_t timeout_ms = 0) {
    GuestThread::current = &thread;
    std::fprintf(stderr, "[exec] %s mh=%s dyld=%s entry=%s sp=%s pid=%u\n", image.executable.c_str(),
                 hexs(image.header).c_str(), hexs(image.dyld_header).c_str(), hexs(image.entry).c_str(),
                 hexs(image.stack).c_str(), proc.pid);
    thread.exec_main_thread = true;
    configure_translations(proc);
    bool timed_out = false;
    std::jthread watchdog;
    if (timeout_ms) {
        watchdog = std::jthread([&](std::stop_token stop) {
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any changed;
            changed.wait_for(lock, stop, std::chrono::milliseconds(timeout_ms), [] { return false; });
            if (stop.stop_requested()) return;
            // Diagnostics: the workqueue as the limit finds it, before workers unwind.
            if (proc.opts.trace_kernel)
                std::fprintf(stderr, "[exec] workqueue at time limit: %s\n", proc.kernel.workqueue_summary().c_str());
            timed_out = proc.request_exit(124);
        });
    }
    // Diagnostics only: IPA_STACKS_MS=250:TEXT prints, every 250 ms, the guest
    // stack of each blocked thread with TEXT (an image name) in it.
    std::jthread stacks;
    if (const char* spec = std::getenv("IPA_STACKS_MS")) {
        const char* text = std::strchr(spec, ':');
        stacks = std::jthread([&proc, every = std::max(20, std::atoi(spec)), wanted = std::string(text ? text + 1 : "")](std::stop_token stop) {
            std::mutex mutex;
            std::condition_variable_any changed;
            for (std::unique_lock lock(mutex); !changed.wait_for(lock, stop, std::chrono::milliseconds(every), [] { return false; }) && !stop.stop_requested();) {
                std::string out;
                for (const auto& peer : proc.threads()) {
                    const auto state = peer->stop_snapshot();
                    if (state.backtrace.find(wanted) == std::string::npos) continue;
                    out += "[stack] thread " + hexs(peer->pthread_self()) + " " + state.trap + "\n" + state.backtrace;
                }
                const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
                std::fprintf(stderr, "[stacks] pid=%u at %lld ms\n%s[stacks] end\n", proc.pid, (long long)now, out.c_str());
            }
        });
    }
    auto result = thread.start(image.entry, image.stack);
    if (result.stop == Stop::ThreadExit) proc.wait_after_main_thread_exit(thread);
    if (stacks.joinable()) {
        stacks.request_stop();
        stacks.join();
    }
    if (watchdog.joinable()) {
        watchdog.request_stop();
        watchdog.join();
    }
    proc.translations.finish();
    auto fault = thread.fault ? thread.fault : proc.first_fault();
    if (fault) std::fprintf(stderr, "[exec] stopped: %s\n  pc=%s\n  lr=%s\nbacktrace:\n%s", fault->what.c_str(),
                            proc.describe(fault->pc).c_str(), proc.describe(fault->lr).c_str(), fault->backtrace.c_str());
    if (fault) {
        if (const auto said = proc.crash_messages(); !said.empty()) std::fprintf(stderr, "[exec] the system libraries said:\n%s", said.c_str());
        print_memory(proc);
    }
    // Diagnostics only: IPA_FAULT_DUMP=ADDR:BYTES lists the nonzero 8-byte
    // words of a guest range when the process stops with a fault.
    if (const char* spec = std::getenv("IPA_FAULT_DUMP"); fault && spec) {
        uint64_t at = std::strtoull(spec, nullptr, 0), bytes = 0;
        if (const char* colon = std::strchr(spec, ':')) bytes = std::strtoull(colon + 1, nullptr, 0);
        at &= ~uint64_t(7);
        std::fprintf(stderr, "[exec] fault dump %#llx +%#llx:\n", (unsigned long long)at, (unsigned long long)bytes);
        for (uint64_t a = at; a < at + bytes; a += 8) {
            const auto word = proc.mem.permits(a, 8, kProtRead) ? proc.mem.load<uint64_t>(a) : std::nullopt;
            if (!word) { std::fprintf(stderr, "  %#llx unreadable\n", (unsigned long long)a); a = (a | 0x3fff); a -= 7; continue; }
            if (*word) std::fprintf(stderr, "  %#llx %#llx\n", (unsigned long long)a, (unsigned long long)*word);
        }
    }
    print_syscalls(proc);
    const bool exited = result.stop == Stop::Exit || result.stop == Stop::ThreadExit;
    std::string main_backtrace;
    if (timed_out || (fault && !thread.fault && result.stop != Stop::ThreadExit)) {
        auto snapshot = thread.stop_snapshot();
        main_backtrace = std::move(snapshot.backtrace);
        if (timed_out) std::fprintf(stderr, "[exec] host time limit %u ms reached\n", timeout_ms);
        std::fprintf(stderr, "[exec] main thread at process stop:\n%s", main_backtrace.c_str());
        // A thread blocked in a trap: its arguments identify what it waits for.
        if (proc.opts.trace_kernel || proc.opts.dump_threads) {
            std::fprintf(stderr, "[exec] main thread trap %s\n", snapshot.trap.c_str());
            std::fprintf(stderr, "[exec] workqueue %s\n", proc.kernel.workqueue_summary().c_str());
            // Diagnostics only: other threads are read as the stop finds them.
            for (const auto& other : proc.threads()) {
                if (other.get() == &thread) continue;
                const auto peer = other->stop_snapshot();
                std::fprintf(stderr, "[exec] thread %llx trap %s\n%s", (unsigned long long)other->pthread_self(),
                             peer.trap.c_str(), peer.backtrace.c_str());
            }
        }
    } else if (fault && proc.opts.dump_threads) {
        // The main thread faulted itself: what the others were doing at that
        // moment (diagnostics only, read as the stop finds them).
        for (const auto& other : proc.threads()) {
            if (other.get() == &thread) continue;
            const auto peer = other->stop_snapshot();
            std::fprintf(stderr, "[exec] thread %llx trap %s\n%s", (unsigned long long)other->pthread_self(),
                         peer.trap.c_str(), peer.backtrace.c_str());
        }
    }
    return {fault ? 134 : exited ? proc.exit_code.load() : 5, std::move(fault), std::move(main_backtrace)};
}

// IPAShim is also the Metal driver of the virtual GPU. 21D61 Metal loads the
// bundle named by the IOAcceleratorES service's MetalPluginName from
// /System/Library/Extensions (mig.cpp accelerator()) and takes the class from
// that bundle's executable image (-[NSBundle classNamed:] only finds classes
// of the image loaded from the bundle's executable path). So the image lives
// at the bundle executable and is inserted from there; a process that already
// has it inserted gets that image back, any other process (an XPC service)
// loads it on demand. Its install name stays /usr/lib/ipaworkbench/IPAShim.dylib,
// a symlink in the runner's own namespace.
constexpr const char* kShimGuestPath = "/System/Library/Extensions/IPAMetal.bundle/IPAMetal";

static void install_shim(Process& task, std::vector<uint8_t> shim) {
    static constexpr std::string_view info =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>\n"
        "<key>CFBundleExecutable</key><string>IPAMetal</string>\n"
        "<key>CFBundleIdentifier</key><string>dev.ipaworkbench.metal</string>\n"
        "<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>\n"
        "<key>CFBundleName</key><string>IPAMetal</string>\n"
        "<key>CFBundlePackageType</key><string>BNDL</string>\n"
        "</dict></plist>\n";
    if (task.files.has_file(kShimGuestPath)) return; // a shared file system has it
    task.files.add_file(kShimGuestPath, std::move(shim));
    task.files.add_file("/System/Library/Extensions/IPAMetal.bundle/Info.plist",
                        std::vector<uint8_t>(info.begin(), info.end()));
    task.files.add_system_symlink("/usr/lib/ipaworkbench/IPAShim.dylib", kShimGuestPath);
}

// A sealed Application XPC service lives in a separate task in its client's
// domain. Keep task storage until the launcher exits, just like SceneHost:
// secondary guest threads may still be unwinding after task termination.
class ApplicationServices {
public:
    ApplicationServices(std::shared_ptr<IpcDomain> domain, std::string cache, std::string bootstrap,
                        std::string trust, std::string cryptex_trust, std::vector<uint8_t> shim)
        : domain_(std::move(domain)), cache_(std::move(cache)), bootstrap_(std::move(bootstrap)),
          trust_(std::move(trust)), cryptex_trust_(std::move(cryptex_trust)), shim_(std::move(shim)) {}

    // A device has one /private/var, which every LaunchDaemon shares (cfprefsd
    // keeps every app's preferences under /var/mobile/Library/Preferences).
    // Here the scene host and its App each have a file system, and only the
    // App's holds the persistent data volume of --device-state. Daemons are
    // placed on that one whoever asked for them first; otherwise what a daemon
    // wrote would depend on which process looked it up first. Set before any
    // task runs; the process outlives this object.
    void set_device_files(Process& process) { device_files_ = &process; }

    // launchd.plist(5) EnvironmentVariables, applied after the role
    // account. Only the guest exec environment changes, never the host.
    static void apply_environment(ExecInput& input, const auto& variables) {
        for (const auto& [variable, value] : variables) {
            std::erase_if(input.environment, [&](const std::string& entry) {
                return entry.size() > variable.size() && entry.starts_with(variable) && entry[variable.size()] == '=';
            });
            input.environment.push_back(variable + "=" + value);
        }
    }

    std::string launch(Process& owner, const LaunchdServiceBundle& definition, const std::shared_ptr<Port>& listener) {
        auto options = owner.opts;
        options.persist_data_volume = false;
        options.show_window = options.hide_window = options.frame_summary = false;
        options.frame_timings.clear();
        options.capture_frame.clear();
        // The host cache stays: translated code is kept per service, named
        // after its identifier (start_exec), like an app's.
        ExecInput input;
        if (definition.system || !definition.role_account.empty()) {
            // 21D61 launchd 0x1000070f0: _RoleAccount "root" only sets job
            // flag 0x80000 ("it has a roleaccount set", 0x1000059f0); any
            // other name is the job's user (+0x308, UserName's field). A
            // System service without one keeps the system domain's
            // credentials, launchd's own, as a LaunchDaemon without UserName
            // does: root.
            const auto& account = definition.role_account.empty() ? std::string("root") : definition.role_account;
            if (auto failure = configure_role(owner, account, input, options); !failure.empty()) return failure;
        }
        auto service = std::make_unique<Process>(options,domain_,&owner);
        std::promise<RootResult> root;
        root.set_value({owner.rootfs, {}});
        std::string error;
        if (!map_system(*service,cache_,error,root.get_future().share(),owner.cache)) return error;
        service->bundle_identifier = definition.identifier;
        if (!shim_.empty()) install_shim(*service, shim_);
        if (!shim_.empty() && render_slot_client(definition.identifier)) {
            service->shim_inserted = 2;
            input.environment.push_back(std::string("DYLD_INSERT_LIBRARIES=") + kShimGuestPath);
        }
        input.guest_path = definition.executable;
        if (definition.environment) apply_environment(input, *definition.environment);
        // 21D61 launchd 0x100007450: a service that runs UIApplicationMain has the process type App, or the one it names.
        const auto says = [&](const char* key, std::string_view value) {
            const auto it = definition.configuration.find(key);
            const auto* text = it == definition.configuration.end() ? nullptr : std::get_if<std::string>(&it->second);
            return text && *text == value;
        };
        input.nano_allocator = says("_ProcessType", "App") ||
                               (!definition.configuration.contains("_ProcessType") && says("RunLoopType", "_UIApplicationMain"));
        if (const auto nano = service_nano_zone(owner, definition.identifier))
            input.environment.push_back(*nano ? "MallocNanoZone=1" : "MallocNanoZone=0");
        input.static_trust_cache = trust_;
        input.cryptex_trust_cache = cryptex_trust_;
        input.environment.insert(input.environment.end(), options.diagnostic_environment.begin(), options.diagnostic_environment.end());
        auto thread = service->create_thread(options.main_stack,error);
        ExecImage image;
        if (!thread || !prepare_exec(*service,*thread,{},bootstrap_,input,{},image,error)) return error;
        service->kernel.attach_service(definition,listener,owner.audit_token,owner.unique_id);
        std::lock_guard lock(mutex_);
        const auto client = [this, &owner, system = definition.system](bool demand = true) -> Process* {
            if (!system) return owner.exiting ? nullptr : &owner;
            if (auto* original = remaining_requester(&owner)) return original;
            // A system listener is owned by the device (Kernel::terminate_space).
            // Keep it for the next sender, but do not redirect a runner fault.
            return demand ? live_device_client() : nullptr;
        };
        if (stopping_ || !client()) return "requester is exiting";
        auto& job = jobs_.emplace_back();
        job.task = std::move(service);
        job.owner = &owner;
        job.kind = "xpc";
        job.worker = std::thread([this, task=job.task.get(), thread, image=std::move(image), client, listener, multiple=definition.multiple_instances, job=&job] {
            auto result = start_exec(*task,*thread,image);
            task->request_exit(result.code);
            // xnu-10002.81.5 bsd/sys/wait.h WTERMSIG: exit(137) is not SIGKILL.
            const int signal = task->wait_status.load() & 0177;
            bool stays = !multiple && (!result.fault || result.fault->guest_trap);
            if (stays && (result.fault || (signal && signal != 9 && signal != 15)) && ++listener->service_crashes > 1) stays = false;
            if (stays) {
                std::lock_guard lock(mutex_);
                stays = !stopping_ && client();
            }
            task->kernel.terminate_space(stays);
            if (const auto demand = stays ? task->kernel.take_service_demand() : nullptr) {
                Process* asking = nullptr;
                {
                    std::lock_guard lock(mutex_);
                    if (!stopping_) asking = client();
                }
                const std::string failure = asking ? launch(*asking, demand->definition, listener) : "its requester has ended";
                if (!failure.empty()) {
                    std::fprintf(stderr, "[launchd] XPC service %s not started again: %s\n", task->bundle_identifier.c_str(), failure.c_str());
                    task->kernel.discard_service_listener();
                }
            }
            Process* stopped = nullptr;
            if (result.fault && result.fault->guest_trap) {
                // Its own crash: an assertion (brk) or a bad address without a handler is a
                // signal for this process alone (ux_exception.c). Its requester learns of it from
                // the ports that die: WebKit reloads the page or tells the App.
                std::fprintf(stderr, "[launchd] XPC service %s (pid %u) crashed: %s\n  pc=%s\n  lr=%s\nbacktrace:\n%s",
                             task->bundle_identifier.c_str(), task->pid, result.fault->what.c_str(), task->describe(result.fault->pc).c_str(),
                             task->describe(result.fault->lr).c_str(), result.fault->backtrace.c_str());
                if (const auto said = task->crash_messages(); !said.empty())
                    std::fprintf(stderr, "[launchd] the system libraries said:\n%s", said.c_str());
            } else if (result.fault) {
                std::lock_guard lock(mutex_);
                stopped = client(false);
            }
            if (stopped) {
                auto fault = *result.fault;
                fault.what = "XPC service " + task->bundle_identifier + ": " + fault.what;
                stopped->record_fault(fault);
                stopped->request_exit(134);
            } else if (result.fault && !result.fault->guest_trap) {
                std::fprintf(stderr, "[launchd] XPC service %s stopped after its requester: %s\n", task->bundle_identifier.c_str(), result.fault->what.c_str());
            }
            job_finished(*job, std::move(result));
            release_memory(*job, *thread);
        });
        return {};
    }

    // A daemon that shows pictures through render-server slots. 21D61
    // MediaToolbox fpSupport_getContext (0x1989fc034) takes +[CAContext
    // remoteContext] when this process is not the render server, and
    // FPSupport_EnsureCAImageQueue (0x1989fbe94) puts each video's
    // CAImageQueue in a slot of it; the app's FigVideoLayer shows that slot.
    // There is no render server here (backboardd is not started), so the
    // shim gives this daemon the same local context an app gets and shares
    // the slots' queues with the app's compositor (guest slot_bridge.h).
    // SecureControlService draws the paste buttons that an app puts among its
    // own views (UIPasteControl) and shows each of them in a slot as well.
    static bool render_slot_client(std::string_view label) {
        return label == "com.apple.mediaplaybackd" || label == "com.apple.UIKit.SecureControlService";
    }

    // launchd runs its boot tasks (read_launchd_boot_task) before it loads
    // any LaunchDaemon. Here a boot task runs once, before the first job that
    // reads what it leaves on the data volume.
    //   usermanagerd ("usermanagerd --init"): the daemon aborts with "Daemon
    //   failed to load persona manifest." (21D61 usermanagerd 0x10001936c ->
    //   0x100019718 -> 0x1000a9cc0) when /private/var/keybags/persona.kb is
    //   missing; no other program of the build refers to that file. --init is
    //   dispatched at 0x1000511d4 to 0x10005152c, then exits 0.
    static std::vector<const char*> boot_tasks_before(std::string_view label) {
        if (label == "com.apple.mobile.usermanagerd") return {"usermanagerd"};
        return {};
    }

    // Runs one boot task as root on the device's data volume and waits for it
    // to exit. A named stop inside it stops the job that needed it. A nonzero
    // status or a crash is reported; it stops the job only for RequireSuccess
    // (launchd fails the boot) or a crash without AllowCrash.
    std::string run_boot_task(Process& owner, const std::string& name) {
        {
            std::lock_guard lock(mutex_);
            if (booted_.contains(name)) return {};
        }
        LaunchdBootTask boot;
        if (auto failure = read_launchd_boot_task(owner, name, boot); !failure.empty()) return failure;
        auto options = owner.opts;
        options.persist_data_volume = false;
        options.show_window = options.hide_window = options.frame_summary = false;
        options.frame_timings.clear();
        options.capture_frame.clear();
        ExecInput input;
        // launchd is root and spawns boot tasks without changing IDs.
        if (auto failure = configure_role(owner, "root", input, options); !failure.empty()) return failure;
        auto task = std::make_unique<Process>(options, domain_, device_files_ ? device_files_ : &owner);
        std::promise<RootResult> root;
        root.set_value({owner.rootfs, {}});
        std::string error;
        if (!map_system(*task, cache_, error, root.get_future().share(), owner.cache)) return error;
        task->bundle_identifier = "com.apple.xpc.launchd.boot." + name;
        if (!shim_.empty()) install_shim(*task, shim_);
        input.guest_path = boot.program;
        input.static_trust_cache = trust_;
        input.cryptex_trust_cache = cryptex_trust_;
        input.environment.insert(input.environment.end(), options.diagnostic_environment.begin(), options.diagnostic_environment.end());
        auto thread = task->create_thread(options.main_stack, error);
        ExecImage image;
        if (!thread || !prepare_exec(*task, *thread, {}, bootstrap_, input, boot.arguments, image, error)) return error;
        std::unique_lock lock(mutex_);
        if (stopping_ || !remaining_requester(&owner)) return "requester is exiting";
        auto& job = jobs_.emplace_back();
        job.task = std::move(task);
        job.kind = "boot";
        job.worker = std::thread([this, task = job.task.get(), thread, image = std::move(image), job = &job] {
            auto result = start_exec(*task, *thread, image);
            task->request_exit(result.code);
            task->kernel.terminate_space();
            job_finished(*job, std::move(result));
            release_memory(*job, *thread);
        });
        exited_.wait(lock, [&] { return job.done.load() || stopping_ || !remaining_requester(&owner); });
        if (!job.done) return "requester is exiting";
        const bool trace = owner.opts.trace_kernel;
        if (job.fault) return "boot task " + name + ": " + job.fault->what;
        if (trace) std::fprintf(stderr, "[launchd] boot task %s (%s) exited %d\n", name.c_str(), boot.program.c_str(), job.code);
        // A signal shows as 128 + its number (start_exec).
        if (job.code > 128 && !boot.allow_crash) return "boot task " + name + " crashed with status " + std::to_string(job.code);
        if (job.code && boot.require_success) return "boot task " + name + " failed with status " + std::to_string(job.code);
        booted_.insert(name);
        return {};
    }

    // 21D61 launchd 0x1000301cc (called at 0x1000254f0): a job starts in the first persona whose type is 6 and whose uid
    // is that of its domain's session, -1 for LimitLoadToSessionType System, otherwise 501; without a match in none. The
    // jobs of com.apple.xpc.launchd.personas.plist (SystemPersonaServices: cloudd, accountsd, managedconfiguration.mdmd,
    // backupd) take type 4 and are not started here. usermanagerd makes the personas while the device boots.
    uint32_t launch_persona(const LaunchdDaemon& daemon) const {
        const uint32_t uid = daemon.system_session ? UINT32_MAX : 501;
        std::lock_guard lock(domain_->mutex);
        for (const auto& persona : domain_->personas)
            if (persona.type == 6 && persona.uid == uid) return persona.id;
        return UINT32_MAX;
    }

    // A LaunchDaemons job (kernel.cpp startable_daemon): the program with its
    // arguments under its UserName, its MachServices declared in the system
    // domain for check-in before its first instruction runs.
    std::string launch_daemon(Process& owner, const LaunchdDaemon& daemon) {
        for (const char* name : boot_tasks_before(daemon.label))
            if (auto failure = run_boot_task(owner, name); !failure.empty()) return failure;
        auto options = owner.opts;
        options.persist_data_volume = false;
        options.show_window = options.hide_window = options.frame_summary = false;
        options.frame_timings.clear();
        options.capture_frame.clear();
        // The host cache stays: each daemon keeps its translated code in a
        // file named after its label (start_exec); a second instance of the
        // same job loads it but does not write (Translations::get lock).
        ExecInput input;
        if (auto failure = configure_role(owner, daemon.user, input, options); !failure.empty()) return failure;
        if (!daemon.group.empty()) {
            // launchd.plist(5) GroupName: the job's group from the group
            // database. Only the IDs this VFS models (configure_role) are
            // accepted: the group must be the account's own.
            uint32_t gid = 0;
            if (auto failure = group_id(owner, daemon.group, gid); !failure.empty()) return failure;
            if (gid != options.gid) return "unsupported guest group " + daemon.group + " for " + daemon.user;
        }
        auto task = std::make_unique<Process>(options, domain_, device_files_ ? device_files_ : &owner,
                                              daemon.memory_limits);
        std::promise<RootResult> root;
        root.set_value({owner.rootfs, {}});
        std::string error;
        if (!map_system(*task, cache_, error, root.get_future().share(), owner.cache)) return error;
        task->bundle_identifier = daemon.label;
        task->audio_hal = daemon.label == "com.apple.audiomxd" && daemon.host_program.empty();
        task->camera_hal = daemon.host_program.empty() && daemon.label == "com.apple.mediaserverd" &&
                           daemon.program == "/usr/sbin/mediaserverd" && domain_->capture_driver;
        task->host_program = !daemon.host_program.empty();
        task->persona_id = launch_persona(daemon);
        task->system_session = daemon.system_session;
        if (daemon.memory_limits && owner.opts.trace_kernel) {
            const auto& limits = *daemon.memory_limits;
            std::fprintf(stderr, "[launchd] %s priority=%d active=%d/%s inactive=%d/%s\n",
                         daemon.label.c_str(), limits.priority, limits.active.mb,
                         limits.active.fatal ? "hard" : "soft", limits.inactive.mb,
                         limits.inactive.fatal ? "hard" : "soft");
        }
        if (daemon.umask) task->files.set_creation_mask(*daemon.umask);
        if (!daemon.working_directory.empty()) {
            if (int e = task->files.set_launch_directory(*task, daemon.working_directory))
                return "launchd job " + daemon.label + " WorkingDirectory errno " + std::to_string(e);
            if (owner.opts.trace_kernel)
                std::fprintf(stderr, "[launchd] %s cwd=%s\n", daemon.label.c_str(), task->files.working_directory().c_str());
        }
        if ((daemon.soft_nofile || daemon.hard_nofile) &&
            !task->files.set_launch_nofile_limits(daemon.soft_nofile, daemon.hard_nofile))
            return "launchd job " + daemon.label + " RLIMIT_NOFILE soft limit above hard limit";
        if (!shim_.empty()) install_shim(*task, shim_);
        // pasted knows its clients by lsd, which is not started either: PasteClient.m.
        // AVFCapture 21D61 0x1a4584600 consumes a CASlotProxy. Its
        // CAImageQueue lives in the capture service, like playback video.
        const bool slots = render_slot_client(daemon.label) || task->camera_hal;
        if (const uint8_t role = shim_.empty() ? 0 : slots ? 2 : daemon.label == "com.apple.pasteboard.pasted" ? 3 : 0) {
            task->shim_inserted = role;
            input.environment.push_back(std::string("DYLD_INSERT_LIBRARIES=") + kShimGuestPath);
        }
        input.guest_path = daemon.program;
        input.static_trust_cache = trust_;
        input.cryptex_trust_cache = cryptex_trust_;
        input.system_services = daemon.mach_services;
        input.nano_allocator = daemon.nano_allocator;
        apply_environment(input, daemon.environment);
        input.environment.insert(input.environment.end(), options.diagnostic_environment.begin(), options.diagnostic_environment.end());
        auto thread = task->create_thread(options.main_stack, error);
        ExecImage image;
        const auto program = daemon.host_program.u8string();
        if (!thread || !prepare_exec(*task, *thread, {reinterpret_cast<const char*>(program.data()), program.size()}, bootstrap_, input,
                                     daemon.arguments, image, error)) return error;
        // Its endpoints are declared for this process (prepare_exec); from
        // here a request on them waits for it rather than relaunching it.
        owner.kernel.daemon_running(daemon.label);
        std::lock_guard lock(mutex_);
        if (stopping_ || (!remaining_requester(&owner) && !live_device_client(daemon))) return "requester is exiting";
        // A relaunch is made for the App that started the chain of
        // requests: a daemon that asked for this one may be gone by then.
        Process* requester = first_requester(&owner);
        const auto [start, first] = daemon_starts_.try_emplace(daemon.label);
        start->second.requester = requester;
        start->second.time = Clock::now();
        start->second.at_boot = first;
        auto& job = jobs_.emplace_back();
        job.task = std::move(task);
        job.owner = &owner;
        job.kind = "daemon";
        job.exit_timeout = std::chrono::seconds(daemon.exit_timeout);
        job.worker = std::thread([this, task = job.task.get(), thread, image = std::move(image), &owner, spec = &daemon, job = &job] {
            auto result = start_exec(*task, *thread, image);
            task->request_exit(result.code);
            task->kernel.terminate_space();
            daemon_finished(owner, *task, *spec, result);
            job_finished(*job, std::move(result));
            release_memory(*job, *thread);
        });
        return {};
    }

    // The App, or the scene host, at the start of a chain of requests; under mutex_.
    Process* first_requester(Process* task) {
        for (auto found = jobs_.begin(); found != jobs_.end();) {
            if (found->task.get() != task || !found->owner) { ++found; continue; }
            task = found->owner;
            found = jobs_.begin();
        }
        return task;
    }

    // launchd starts a job, and keeps it, whoever asked for it. The one that is told when it cannot be is the one that asked
    // or, when that has ended meanwhile, the one at the start of the chain; null when that has ended too. Under mutex_.
    Process* remaining_requester(Process* task) {
        if (task->exiting) task = first_requester(task);
        return task->exiting ? nullptr : task;
    }

    // The scene host may leave before the foreground task. A system
    // job's endpoints still belong to their shared domain. Under mutex_.
    Process* live_device_client() {
        return device_files_ && device_files_->foreground_application && !device_files_->exiting ? device_files_ : nullptr;
    }
    Process* live_device_client(const LaunchdDaemon& daemon) {
        return daemon.host_program.empty() ? live_device_client() : nullptr;
    }

    // A LaunchDaemon's process ended. Outside shutdown, launchd keeps the job
    // and starts it again on demand (Kernel::daemon_exited). A crash of its
    // own is a brk (EXC_BREAKPOINT, SIGTRAP on a device) or a signal it
    // raised; a named stop of this runtime still stops the requester.
    void daemon_finished(Process& requester, Process& task, const LaunchdDaemon& daemon, const ExecResult& result) {
        const auto& label = daemon.label;
        // Count signals from the BSD wait status, not a high exit code
        // (xnu-10002.81.5 bsd/sys/wait.h WTERMSIG).
        const int signal = task.wait_status.load() & 0177;
        const bool crashed = result.fault || (signal && signal != 9 && signal != 15);
        Process* remaining = nullptr;
        {
            std::lock_guard lock(mutex_);
            if (!stopping_) {
                remaining = remaining_requester(&requester);
                // A signal or guest trap still ends the device's job after
                // the first client leaves. Without daemon_exited its ports
                // would queue requests forever (Kernel::demand_job).
                // Keep runner faults attributed to the original requester.
                if (!remaining && (!result.fault || result.fault->guest_trap))
                    remaining = live_device_client(daemon);
            }
        }
        if (!remaining) {
            if (result.fault)
                std::fprintf(stderr, "[launchd] LaunchDaemon %s stopped after its requester: %s\n", label.c_str(), result.fault->what.c_str());
            return;
        }
        if (!daemon.host_program.empty()) {
            std::fprintf(stderr, "[launchd] %s ended with status %d%s%s\n", label.c_str(), result.code, result.fault ? ": " : "",
                         result.fault ? (result.fault->what + "\n  pc=" + task.describe(result.fault->pc) + "\nbacktrace:\n" + result.fault->backtrace).c_str() : "");
            domain_->photos->folder_ended(result.code != 0);
            return;
        }
        Process& owner = *remaining;
        const auto stop_requester = [&](const std::string& why) {
            auto fault = result.fault.value_or(Fault{});
            fault.what = "LaunchDaemon " + label + ": " + why;
            owner.record_fault(fault);
            owner.request_exit(134);
        };
        // A picture of the user that assetsd cannot take does not stop the App: the job that brought it tries again, and
        // leaves the picture out in the end (PhotoFolder.m).
        const bool carried = domain_->photos && domain_->photos->carrying() &&
            (label == "com.apple.assetsd" || label == "com.apple.mediaserverd" || label == "com.apple.mediaplaybackd" ||
             label == "com.apple.mediaparserd" || label == "com.apple.videocodecd");
        if (result.fault && !result.fault->guest_trap && !owner.host_program && !carried) return stop_requester(result.fault->what);
        const std::string what = result.fault ? result.fault->what : "signal " + std::to_string(signal);
        if (crashed)
            std::fprintf(stderr, "[launchd] LaunchDaemon %s (pid %u) crashed: %s\n%s", label.c_str(), task.pid, what.c_str(),
                         result.fault ? ("  pc=" + task.describe(result.fault->pc) + "\n  lr=" + task.describe(result.fault->lr) +
                                         "\nbacktrace:\n" + result.fault->backtrace).c_str() : "");
        else if (owner.opts.trace_kernel)
            std::fprintf(stderr, "[launchd] LaunchDaemon %s (pid %u) exited with status %d\n", label.c_str(), task.pid, result.code);
        // 21D61 launchd 0x100025588..5b8 counts crashes, not starts.
        // Record these separately from the runtime's repeated-crash stop:
        // e.g. the photo importer can retry without stopping its requester.
        if (crashed && daemon.exponential_throttling) {
            std::lock_guard lock(mutex_);
            auto& crashes = daemon_starts_.at(label).crashes;
            // The last 15 suffice even if older timestamps expire (3 + 12).
            if (crashes.size() == 15) crashes.pop_front();
            crashes.push_back(Clock::now());
        }
        // xnu-10002.81.5 kern_exit.c proc_exit invalidates the file
        // table before the exit is reported. A pending request can start
        // the next instance as soon as daemon_exited publishes the exit.
        // Wait for the old threads and network worker outside both locks.
        if (!task.release_files()) return stop_requester("could not close descriptors before relaunch");
        if (!owner.kernel.daemon_exited(daemon, task.pid, crashed && !carried, signal || result.fault))
            stop_requester("crashed again after a relaunch: " + what);
    }

    // Kernel::demand_job and daemon_exited, under the Mach lock: queue the
    // start for the relaunch thread, which waits out ThrottleInterval.
    void request_relaunch(std::shared_ptr<const LaunchdDaemon> daemon) {
        std::lock_guard lock(mutex_);
        if (stopping_ || !daemon) return;
        relaunches_.push_back(std::move(daemon));
        if (!relauncher_.joinable()) relauncher_ = std::thread([this] { relaunch_jobs(); });
        relaunch_cv_.notify_all();
    }

    // A job of this project: it starts once, after `delay`.
    void request_start(std::shared_ptr<const LaunchdDaemon> daemon, std::chrono::milliseconds delay) {
        {
            std::lock_guard lock(mutex_);
            if (!device_files_) return;
            daemon_starts_[daemon->label] = {device_files_, Clock::now() + delay, false, {}};
        }
        request_relaunch(std::move(daemon));
    }

    void relaunch_jobs() {
        std::unique_lock lock(mutex_);
        for (;;) {
            relaunch_cv_.wait(lock, [&] { return stopping_ || !relaunches_.empty(); });
            if (stopping_) return;
            const auto now = Clock::now();
            const auto due = [&](const auto& daemon) {
                const auto start = daemon_starts_.find(daemon->label);
                if (start == daemon_starts_.end() || start->second.at_boot) return Clock::time_point{};
                uint64_t interval = daemon->throttle_interval;
                if (daemon->exponential_throttling) {
                    // 0x1000098c0, 0x10001ec90..ed88: double for each
                    // crash past three in the last day, capped at 20 min.
                    const auto& crashes = start->second.crashes;
                    const auto count = std::count_if(crashes.begin(), crashes.end(), [&](auto at) {
                        return now - at < std::chrono::hours(24);
                    });
                    if (count > 3) interval = count > 14 ? 1200 : std::min<uint64_t>(1200, interval << (count - 3));
                }
                return Clock::time_point(start->second.time + std::chrono::seconds(interval));
            };
            const auto next = std::min_element(relaunches_.begin(), relaunches_.end(), [&](const auto& a, const auto& b) { return due(a) < due(b); });
            if (const auto when = due(*next); when > Clock::now()) {
                relaunch_cv_.wait_until(lock, when); // or another one is due before it
                continue;
            }
            auto daemon = std::move(*next);
            relaunches_.erase(next);
            const auto start = daemon_starts_.find(daemon->label);
            if (start == daemon_starts_.end()) continue;
            // The original client can also leave during the throttle wait.
            Process* requester = start->second.requester;
            if (requester->exiting) {
                requester = live_device_client(*daemon);
                if (!requester) continue;
            }
            Process& owner = *requester;
            const auto ran = Clock::now() - start->second.time;
            lock.unlock();
            std::string failure;
            if (daemon->host_program.empty())
                std::fprintf(stderr, "[launchd] starting LaunchDaemon %s again (%lld s after its previous start)\n",
                             daemon->label.c_str(), (long long)std::chrono::duration_cast<std::chrono::seconds>(ran).count());
            try {
                failure = launch_daemon(owner, *daemon);
            } catch (const std::exception& e) { failure = e.what(); }
            if (!failure.empty() && !daemon->host_program.empty()) {
                std::fprintf(stderr, "[launchd] %s did not start: %s\n", daemon->label.c_str(), failure.c_str());
                domain_->photos->folder_ended(false);
            } else if (!failure.empty() && failure != "requester is exiting" && !owner.exiting) {
                owner.record_fault(Fault{"LaunchDaemon " + daemon->label + " relaunch: " + failure});
                owner.request_exit(134);
            }
            lock.lock();
        }
    }

    void stop() {
        const auto began = Clock::now();
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        relaunch_cv_.notify_all();
        if (domain_->photos) domain_->photos->stop();
        if (relauncher_.joinable()) relauncher_.join();
        const char* trace = std::getenv("IPA_TRACE_SERVICE_STOP");
        const bool trace_stop = trace && std::strcmp(trace, "1") == 0;
        if (trace_stop) {
            trace_stopping_jobs("before");
            Kernel::trace_senders(*domain_);
        }
        // Diagnostics only: where each service thread waits when its requester
        // stops, read before the threads unwind (as the stop finds them).
        for (auto& job : jobs_) {
            auto& task = *job.task;
            if (!task.opts.trace_kernel || task.exiting) continue;
            for (const auto& thread : task.threads()) {
                const auto snapshot = thread->stop_snapshot();
                std::fprintf(stderr, "[service %s] thread %llx trap %s\n%s", task.bundle_identifier.c_str(),
                             (unsigned long long)thread->pthread_self(), snapshot.trap.c_str(),
                             snapshot.backtrace.c_str());
            }
        }
        // 21D61 /sbin/launchd's embedded config (0x10006c5bf) sets
        // SIGTERMTimeout=3 seconds, not the older OSS launchd default.
        // 0x10004972c reads it into 0x100079880; 0x100006500 copies it to
        // job+0x328. 0x100021cec/0x100021bdc arm the job's timer in seconds.
        // Give libxpc time to finish outstanding work (in particular
        // pending preferences), even when SIGTERM is handled by a signal source.
        const auto signalled = Clock::now();
        for (auto& job : jobs_) {
            auto& task = *job.task;
            if (job.done || task.exiting) continue;
            // 21D61 launchd 0x100021c50..ca4: for an exec'd job, use the
            // actual signal returned by proc_terminate. We don't spawn a
            // trampoline; Mach service check-in is not the NOTE_EXEC test.
            job.signalled_at = Clock::now();
            const auto [signal, disposition] = task.kernel.terminate_job();
            job.signal = signal;
            if (task.opts.trace_kernel || trace_stop)
                std::fprintf(stderr, "[launchd] %s %s pid=%u disposition=%d\n", job.signal_name(), task.bundle_identifier.c_str(),
                             task.pid, int(disposition));
            switch (disposition) {
            case Kernel::HostSignal::ignored: break;
            case Kernel::HostSignal::terminates: task.request_signal_exit(signal); break;
            case Kernel::HostSignal::queued: break; // caught, sigwait, or held pending
            case Kernel::HostSignal::unscheduled:
                job.unscheduled = true;
                std::fprintf(stderr, "[launchd] %s: %s event could not be scheduled; killed\n",
                             task.bundle_identifier.c_str(), job.signal_name());
                task.request_signal_exit(9);
                break;
            }
        }
        // As each job exits, launchd removes it and destroys its service ports,
        // so other jobs still sending to it (often from their own exit
        // handlers) get their requests back instead of waiting for a relaunch.
        // The requesters (the scene host and its App) have exited already;
        // their services go the same way.
        size_t finished = 0;
        for (;;) {
            // Workers publish completion only after terminating their IPC
            // space. Scan for orphaned services initially and on each exit,
            // never hold the job lock across a call into the kernel.
            if (!jobs_.empty()) jobs_.front().task->kernel.remove_job_services(0);
            std::unique_lock lock(mutex_);
            if (finished == jobs_.size()) break;
            // Keep removing orphaned ports even when only SIGKILLs are
            // outstanding. A longer grace period belongs to that job alone.
            auto deadline = Clock::time_point::max();
            for (auto& job : jobs_) {
                if (job.done || job.signal != 15 || job.deadline_kill) continue;
                deadline = std::min(deadline, signalled + job.exit_timeout);
            }
            if (deadline == Clock::time_point::max()) {
                deadline = signalled + std::chrono::seconds(3);
                if (Clock::now() >= deadline && completed_ == finished) break;
            }
            if (!exited_.wait_until(lock, deadline, [&] { return completed_ != finished; })) {
                lock.unlock();
                if (trace_stop) trace_stopping_jobs("deadline");
                kill_expired(signalled);
                continue;
            }
            finished = completed_;
            for (auto& job : jobs_) {
                if (!job.done || !job.signal || job.reported || !(job.task->opts.trace_kernel || trace_stop)) continue;
                job.reported = true;
                std::fprintf(stderr, "[launchd] %s exited %lld ms after %s\n", job.task->bundle_identifier.c_str(),
                             (long long)std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - signalled).count(),
                             job.signal_name());
            }
        }
        for (auto& job : jobs_) if (job.worker.joinable()) job.worker.join();
        if (last_released_.joinable()) last_released_.join();
#ifdef _WIN32
        // A job can finish on its main thread with a submitting worker
        // still unwinding. Don't leave that worker in the driver at _Exit.
        for (auto& job : jobs_) finish_metal(*job.task);
#endif
        shutdown_us_ = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - began).count();
    }

    void kill_expired(Clock::time_point start) {
        for (auto& job : jobs_) {
            if (!job.done && job.signal == 15 && !job.deadline_kill && Clock::now() >= start + job.exit_timeout) {
                job.deadline_kill = true;
                // 21D61 launchd 0x100028bf0..0x100028c24. We model the
                // forced exit, not the optional CrashReporter submission.
                std::fprintf(stderr, "[launchd] %s did not exit within %lld s after SIGTERM; SIGKILL\n",
                             job.task->bundle_identifier.c_str(), (long long)job.exit_timeout.count());
                if (job.task->opts.trace_kernel)
                    for (const auto& thread : job.task->threads()) {
                        const auto snapshot = thread->stop_snapshot();
                        std::fprintf(stderr, "[launchd] %s thread %llx trap %s\n%s", job.task->bundle_identifier.c_str(),
                                     (unsigned long long)thread->pthread_self(), snapshot.trap.c_str(),
                                     snapshot.backtrace.c_str());
                    }
                job.task->request_signal_exit(9);
            }
        }
    }

    // Read only after stop() has joined every worker. A successful client
    // exit doesn't imply its services finished without errors. Report the
    // two outcomes separately, including jobs that ran before shutdown.
    std::string shutdown_report() const {
        std::ostringstream out;
        out << "{\"elapsed_us\":" << shutdown_us_ << ",\"jobs\":[";
        bool first = true;
        for (const auto& job : jobs_) {
            if (!first) out << ",";
            first = false;
            out << "{\"pid\":" << job.task->pid << ",\"kind\":" << q(job.kind)
                << ",\"label\":" << q(job.task->bundle_identifier)
                << ",\"exit_code\":" << job.code << ",\"fault\":" << (job.fault ? q(job.fault->what) : "null")
                << ",\"shutdown_signal\":" << job.signal
                << ",\"deadline_kill\":" << (job.deadline_kill ? "true" : "false")
                << ",\"unscheduled\":" << (job.unscheduled ? "true" : "false")
                << ",\"signal_to_finish_us\":";
            if (job.signal && job.finished_at >= job.signalled_at)
                out << std::chrono::duration_cast<std::chrono::microseconds>(job.finished_at - job.signalled_at).count();
            else out << "null";
            out << "}";
        }
        return out.str() + "]}";
    }

private:
    // Optional 21D61 libxpc diagnostics. The caller supplies the unslid
    // globals pointer slot from xpc_transaction_exit_clean (0x1f1f4a7d4).
    // Only sample, never modify or wait for the guest's lock. Its list may
    // change mid-read, so validate each pointer and bound the traversal.
    static void trace_transactions(const char* phase, Process& task) {
        const char* spec = std::getenv("IPA_TRACE_XPC_GLOBALS");
        if (!spec || !*spec) return;
        char* end = nullptr;
        const auto slot = std::strtoull(spec, &end, 16);
        if (*end || slot < GuestMemory::kCacheBase || slot >= GuestMemory::kCacheEnd || (slot & 7)) return;
        auto ptr = [&](uint64_t at) { return task.mem.read_atomic(at, 8).value_or(0); };
        auto valid = [](uint64_t at) { return at >= 0x4000 && at < GuestMemory::kAddressLimit - 512 && !(at & 7); };
        const auto once = ptr(slot);
        if (!valid(once)) return;
        // libsystem_platform 0x1f1e38e34..e6c: low bits 01 hold an
        // initialized entry still waiting for a quiescent counter change.
        const auto state = ptr(once + 0x10);
        if (state != UINT64_MAX && (state & 3) != 1) return;
        const auto globals = ptr(once + 0x18);
        if (!valid(globals)) return;
        // libxpc 0x1f1f49fb0, 0x1f1f4a16c and 0x1f1f4a800.
        const auto meta = task.mem.read_atomic(globals + 0xb8, 8);
        if (!meta) return;
        std::ostringstream row;
        row << "[xpc-stop] " << phase << " pid=" << task.pid << " tracked=" << (*meta & 255)
            << " clean=" << ((*meta >> 16) & 255) << " count=" << (*meta >> 32);
        // os_transaction_create 0x1f1f4a104 and
        // os_transaction_get_description 0x1f1f49ecc.
        std::set<uint64_t> seen;
        for (auto item = ptr(globals + 0xc8); valid(item) && seen.size() < 24 && seen.insert(item).second;
             item = ptr(item + 0x10)) {
            auto flags = task.mem.read_atomic(item + 0x28, 4);
            if (!flags || !(*flags & 1)) break;
            auto name = (*flags & 2) ? ptr(item + 0x30) : item + 0x30;
            if (name < 0x4000 || name >= GuestMemory::kAddressLimit - 128) break;
            row << " [";
            uint64_t word = 0;
            for (unsigned n = 0; n < 96; ++n, ++name) {
                if (!n || !(name & 7)) word = ptr(name & ~uint64_t(7));
                const auto ch = uint8_t(word >> (8 * (name & 7)));
                if (!ch) break;
                row << char(ch >= 32 && ch < 127 ? ch : '?');
            }
            row << "]";
        }
        if (task.mem.read_atomic(globals + 0xb8, 8) != meta) row << " changed";
        std::fprintf(stderr, "%s\n", row.str().c_str());
    }

    // Opt-in shutdown diagnostics only. Use the saved kernel entry state,
    // never a running JIT's registers. Snapshot IPC metadata separately
    // from thread/VM locks and formatting. A stack may change after the
    // snapshot, so restrict reads to aligned slots in this thread's stack.
    void trace_stopping_jobs(const char* phase) {
        for (const auto& job : jobs_) {
            if (job.done) continue;
            auto& task = *job.task;
            auto threads = task.threads();
            std::vector<uint32_t> waits(threads.size());
            unsigned control;
            bool dirty;
            size_t ports = 0, checked = 0, queued = 0;
            {
                std::lock_guard lock(domain_->mutex);
                control = task.kernel.activity_control;
                dirty = task.kernel.activity_dirty;
                for (size_t i = 0; i < waits.size(); ++i) waits[i] = threads[i]->receive_wait_name;
                for (const auto& [name, port] : domain_->services) {
                    if (!port || port->service_job_pid != task.pid) continue;
                    ++ports;
                    if (!port->service_checkin.expired()) ++checked;
                    queued += port->queue.size();
                }
            }
            std::fprintf(stderr, "[service-stop] %s %s pid=%u exiting=%d control=%x dirty=%d ports=%zu checked=%zu queued=%zu threads=%zu\n",
                         phase, task.bundle_identifier.c_str(), task.pid, int(task.exiting.load()), control, int(dirty),
                         ports, checked, queued, threads.size());
            trace_transactions(phase, task);
            for (size_t i = 0; i < threads.size(); ++i) {
                auto& thread = *threads[i];
                std::ostringstream line;
                line << "[service-stop] pid=" << task.pid << " thread=" << std::hex << thread.pthread_self()
                     << " receive=" << waits[i];
                if (const auto state = thread.stopped_state()) {
                    line << " svc=" << std::dec << arm64_svc_number(state->x[16]) << " pc/lr=" << std::hex
                         << state->pc << " " << state->x[30];
                    // attach_pthread does not own the guest allocation:
                    // use the readable mapping containing the saved SP.
                    const auto stack = task.mem.region_at(state->sp);
                    uint64_t fp = state->x[29];
                    for (unsigned n = 0; n < 20 && stack && (stack->prot & kProtRead) &&
                         !(fp & 7) && fp >= state->sp && stack->size >= 16 &&
                         fp - stack->start <= stack->size - 16; ++n) {
                        auto next = task.mem.read_atomic(fp, 8);
                        auto ret = task.mem.read_atomic(fp + 8, 8);
                        if (!next || !ret || !*ret) break;
                        line << " " << (*ret & 0x7fffffffffull);
                        if (*next <= fp) break;
                        fp = *next;
                    }
                } else line << " running";
                std::fprintf(stderr, "%s\n", line.str().c_str());
            }
        }
    }

    static std::string configure_role(const Process& task, const std::string& role_account, ExecInput& input,
                                      Options& options) {
        // 21D61 launchd 0x1000070f0 parses _RoleAccount (a LaunchDaemon's
        // UserName takes the same path); the passwd entry supplies the
        // environment and IDs at 0x100012744..281c. Read the guest's account
        // database (task: any process of this device), never the Windows
        // account or App container.
        auto entry = task.rootfs ? task.rootfs->find("/private/etc/passwd") : std::nullopt;
        if (!entry || entry->type != RootVolume::Type::File) return "guest passwd database unavailable";
        std::string_view database(reinterpret_cast<const char*>(task.rootfs->data(*entry)), size_t(entry->size));
        while (!database.empty()) {
            const auto newline = database.find('\n');
            auto line = database.substr(0, newline);
            database.remove_prefix(newline == database.npos ? database.size() : newline + 1);
            if (line.empty() || line.front() == '#') continue;
            std::array<std::string_view, 7> fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                const auto split = line.find(':');
                fields[i] = line.substr(0, split);
                if (split == line.npos) break;
                line.remove_prefix(split + 1);
            }
            if (fields[0] != role_account) continue;
            uint32_t uid = 0, gid = 0;
            auto parse_id = [](std::string_view text, uint32_t& id) {
                if (text.empty()) return false;
                auto result = std::from_chars(text.data(), text.data() + text.size(), id);
                return result.ec == std::errc{} && result.ptr == text.data() + text.size();
            };
            if (!parse_id(fields[2], uid) || !parse_id(fields[3], gid) || fields[5].empty() || fields[6].empty())
                return "invalid guest passwd record for " + role_account;
            // launchd calls initgroups(3) for the account (21D61 launchd
            // 0x100012744..281c): the primary group and every group of
            // /etc/group that lists the account. The VFS authorizes by the
            // effective IDs and these memberships (kernel_files.cpp
            // access_bits, vnode_authorize_posix).
            options.groups.clear();
            auto groups = task.rootfs->find("/private/etc/group");
            if (!groups || groups->type != RootVolume::Type::File) return "guest group database unavailable";
            std::string_view table(reinterpret_cast<const char*>(task.rootfs->data(*groups)), size_t(groups->size));
            while (!table.empty()) {
                const auto end = table.find('\n');
                auto group = table.substr(0, end);
                table.remove_prefix(end == table.npos ? table.size() : end + 1);
                if (group.empty() || group.front() == '#') continue;
                // name:password:gid:member,member
                const auto name_end = group.find(':');
                const auto password_end = name_end == group.npos ? group.npos : group.find(':', name_end + 1);
                const auto id_end = password_end == group.npos ? group.npos : group.find(':', password_end + 1);
                if (id_end == group.npos) continue;
                uint32_t group_gid = 0;
                if (!parse_id(group.substr(password_end + 1, id_end - password_end - 1), group_gid)) continue;
                auto members = group.substr(id_end + 1);
                while (!members.empty()) {
                    const auto comma = members.find(',');
                    if (members.substr(0, comma) == role_account && group_gid != gid &&
                        std::find(options.groups.begin(), options.groups.end(), group_gid) == options.groups.end())
                        options.groups.push_back(group_gid);
                    members.remove_prefix(comma == members.npos ? members.size() : comma + 1);
                }
            }
            options.uid = uid;
            options.gid = gid;
            input.environment = {"LOGNAME=" + role_account, "USER=" + role_account,
                                 "HOME=" + std::string(fields[5]), "SHELL=" + std::string(fields[6])};
            if (uid >= 501 && uid != uint32_t(-2)) input.environment.push_back("TMPDIR=" + std::string(fields[5]) + "/tmp");
            return {};
        }
        return "guest role account not found: " + role_account;
    }
    // A group's ID from the guest's group database (name:password:gid:members).
    static std::string group_id(const Process& task, const std::string& group, uint32_t& gid) {
        auto entry = task.rootfs ? task.rootfs->find("/private/etc/group") : std::nullopt;
        if (!entry || entry->type != RootVolume::Type::File) return "guest group database unavailable";
        std::string_view database(reinterpret_cast<const char*>(task.rootfs->data(*entry)), size_t(entry->size));
        while (!database.empty()) {
            const auto newline = database.find('\n');
            auto line = database.substr(0, newline);
            database.remove_prefix(newline == database.npos ? database.size() : newline + 1);
            if (line.empty() || line.front() == '#') continue;
            const auto first = line.find(':'), second = first == line.npos ? line.npos : line.find(':', first + 1);
            if (second == line.npos || line.substr(0, first) != group) continue;
            auto id = line.substr(second + 1);
            id = id.substr(0, id.find(':'));
            auto result = std::from_chars(id.data(), id.data() + id.size(), gid);
            if (id.empty() || result.ec != std::errc{} || result.ptr != id.data() + id.size())
                return "invalid guest group record for " + group;
            return {};
        }
        return "guest group not found: " + group;
    }
    struct Job {
        std::chrono::seconds exit_timeout{3};
        std::unique_ptr<Process> task;
        Process* owner = nullptr; // who asked for it, when that is a guest process
        std::thread worker;
        std::atomic<bool> done{false};
        unsigned signal = 0;
        bool reported = false;
        const char* kind = "";
        Clock::time_point signalled_at{}, finished_at{};
        bool deadline_kill = false, unscheduled = false;
        int code = 0;
        std::optional<Fault> fault;
        const char* signal_name() const { return signal == 9 ? "SIGKILL" : "SIGTERM"; }
    };
    // A page that is closed ends its web process: an App that opens one after another would keep the memory of them all.
    void release_memory(Job& job, GuestThread& main_thread) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_) return; // all of it goes at once
        }
        auto& task = *job.task;
        main_thread.release_cpus();
        if (!task.release_resources())
            std::fprintf(stderr, "[launchd] %s (pid %u) keeps its memory: outstanding host or GPU work\n",
                         task.bundle_identifier.c_str(), task.pid);
        // A joinable thread retains its Windows handle even after exit.
        // Join the preceding finisher outside the lock, after all task work.
        // stop() freezes these moves under the same lock, then joins the
        // remaining workers and the head of this chain. Never detach one.
        std::thread previous;
        {
            std::lock_guard lock(mutex_);
            if (stopping_) return;
            previous = std::move(last_released_);
            last_released_ = std::move(job.worker);
        }
        if (previous.joinable()) previous.join();
    }
    std::thread last_released_;
    void job_finished(Job& job, ExecResult result) {
        job.finished_at = Clock::now();
        job.code = result.code;
        job.fault = std::move(result.fault);
        {
            std::lock_guard lock(mutex_);
            job.done = true;
            ++completed_;
        }
        exited_.notify_all(); // stop() and a launch waiting for its boot task
    }
    std::set<std::string> booted_; // boot tasks that have run (under mutex_)
    std::condition_variable exited_;
    size_t completed_ = 0;
    int64_t shutdown_us_ = 0;
    std::shared_ptr<IpcDomain> domain_;
    Process* device_files_ = nullptr; // see set_device_files
    std::string cache_, bootstrap_, trust_, cryptex_trust_;
    std::vector<uint8_t> shim_; // the Metal driver image for services (install_shim)
    std::mutex mutex_;
    std::list<Job> jobs_;
    bool stopping_ = false;
    // LaunchDaemons to start again (request_relaunch), each job's requester
    // and the time of its latest start (under mutex_).
    std::deque<std::shared_ptr<const LaunchdDaemon>> relaunches_;
    struct DaemonStart {
        Process* requester;
        Clock::time_point time;
        // The first start in this run stands for the one a phone made when it
        // booted, long before the App was opened: its ThrottleInterval is over.
        // (audiomxd, 5 s: a WebKit GPU process that waited for it to come back
        // was killed after 3 s, and the page then never drew.)
        bool at_boot;
        std::deque<Clock::time_point> crashes;
    };
    std::map<std::string, DaemonStart> daemon_starts_;
    std::condition_variable relaunch_cv_;
    std::thread relauncher_;
};

static std::string dyld_bundle_images(Process& proc) {
    // dyld-1122.1.2 include/mach-o/dyld_images.h, dyld/ExternallyViewableState.cpp.
    // Read the published list in the stopped guest. NULL means unavailable
    // or being updated; an empty JSON array is reserved for a readable list.
    if (proc.files.bundle_root.empty() || proc.kernel.dyld_info_size < 16) return "null";
    const auto address = proc.kernel.dyld_info_address;
    const auto count = proc.mem.load<uint32_t>(address + 4);
    const auto array = proc.mem.load<uint64_t>(address + 8);
    if (!count || !array || !*array || !proc.mem.check(*array, uint64_t(*count) * 24, kProtRead)) return "null";
    std::string entries;
    for (uint32_t i = 0; i < *count; ++i) {
        const auto entry = *array + uint64_t(i) * 24;
        const auto mh = proc.mem.load<uint64_t>(entry);
        const auto name = proc.mem.load<uint64_t>(entry + 8);
        if (!mh || !name) return "null";
        const auto path = proc.mem.cstring(*name, 4096);
        if (!path) return "null";
        if (!path->starts_with(proc.files.bundle_root + "/")) continue;
        if (!entries.empty()) entries += ", ";
        entries += "{\"path\": " + q(path->substr(proc.files.bundle_root.size() + 1)) +
                   ", \"header\": " + q(hexs(*mh)) + "}";
    }
    return "[" + entries + "]";
}

static std::string exec_result(Process& proc, const ExecResult& result) {
    const auto& fault = result.fault;
    std::string samples = "[";
#if defined(_WIN32)
    {
        std::lock_guard lock(proc.metal_mutex);
        for (auto frame : proc.captured_frames) {
            if (samples.size() > 1) samples += ", ";
            samples += "{\"source\":" + q(frame.metal ? "CAMetalLayer" : "UIWindow")
                     + ",\"completed_us\":" + std::to_string(frame.completed_us)
                     + ",\"present_us\":" + std::to_string(frame.present_us) + "}";
        }
    }
#endif
    samples += "]";
    return "{\"exit_code\": " + std::to_string(result.code) + ", \"stdout\": " + q(proc.stdout_snapshot()) +
           ", \"fault\": " + (fault ? q(fault->what) : "null") + ", \"pc\": " +
           (fault ? q(proc.describe(fault->pc)) : "null") + ", \"backtrace\": " +
             (fault ? q(fault->backtrace) : "null") + ", \"main_backtrace\": " +
             (result.main_backtrace.empty() ? "null" : q(result.main_backtrace)) +
             ", \"presented_frames\": " + std::to_string(proc.presented_frames.load()) +
             ", \"software_duplicates\": " + std::to_string(proc.software_duplicates.load()) +
             ", \"first_present_us\": " + (proc.presented_frames ? std::to_string(proc.first_present_us.load()) : "null") +
             ", \"first_present_after_start_us\": " + (proc.first_present_after_start_us.load() >= 0 ? std::to_string(proc.first_present_after_start_us.load()) : "null") +
             ", \"captured_frame_times\": " + samples +
#if defined(_WIN32)
             ", \"audio_submitted_frames\": " + std::to_string(proc.audio.submitted_frames.load()) +
             ", \"audio_non_silent_frames\": " + std::to_string(proc.audio.non_silent_frames.load()) +
             ", \"audio_played_frames\": " + std::to_string(proc.audio.played_frames.load()) +
             ", \"audio_empty_queue_refills\": " + std::to_string(proc.audio.empty_queue_refills.load()) +
             ", \"audio_muted\": " + (proc.opts.mute_audio ? "true" : "false") +
#endif
             ", \"dyld_bundle_images\": " + dyld_bundle_images(proc) + "}";
}

static int run(const std::vector<std::string>& argv) {
    Args args;
#ifdef _WIN32
    LARGE_INTEGER ticks, frequency;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    args.opts.runner_start_qpc_us = static_cast<int64_t>(double(ticks.QuadPart) / double(frequency.QuadPart) * 1.0e6);
#endif
    if (!parse_args(argv, args)) {
        std::fprintf(stderr, "usage: ipa-runner <app.ipa|App.app> [--report FILE] [--load-only] [--no-init] "
                             "[--call SYMBOL [args...]] [--repeat K] [--trace-hle] [--fast-faults] [--network [--local-network]] [--trace-network] [--mute-audio] [--microphone] [--camera | --camera-pattern] [--no-gamepad] [--renew-device-udid] [-- guest args]\n"
                             "       ipa-runner App.app --precompile-app [--check] --dyld-cache CACHE --fast-faults --host-cache DIR [--shim FILE]\n"
                             "       ipa-runner <Mach-O> --exec-path /guest/path --dyld-cache CACHE --dyld-start "
                             "[--strict-signatures] [--exec-timeout-ms N] [--exec-env NAME=VALUE] [--launchd-service NAME] [--static-trust-cache IMG4] [--cryptex-trust-cache IM4P] [--device-tree FILE] [--client-app APP] [--graphics-cache DIR] [--prepare-graphics [--graphics-stop FILE]] [--photos DIR --photo-access ask|allow|deny] [--window | --hidden-window] [--key-map FILE.json] [--key-map-folder DIR] [--drag-drop] [--window-icon FILE.ico] [--window-color RRGGBB] [--fast-faults] [--host-cache DIR] [--profile FILE] [--device-state DIR] [--capture-frame FILE.bmp] [--capture-frame-count N] [--capture-frame-start N] [--capture-frame-step N] [--capture-frame-interval-ms N] [--capture-after-press N] [--frame-summary] [--frame-timings FILE.csv [--frame-hashes]] [--frame-changes] [-- guest args]\n");
        return 2;
    }

    // Use the client's normal exec inputs, but never start a service,
    // open a data volume, create a window or enter guest code.
    if (args.check_install && !args.precompile_app) return 2;
    std::string seed;
    std::string scene_host;
    std::optional<InstalledStore> store;
    if (args.precompile_app) {
        if (args.opts.host_cache.empty() || args.opts.precise_faults || args.build_launch_services ||
            args.dyld_entry_only || !args.exec_input.guest_path.empty() || args.renew_device_udid ||
            args.dyld_cache.empty() || std::getenv("IPA_PROBE")) {
            std::fprintf(stderr, "--precompile-app requires --fast-faults --host-cache DIR and a normal bundle exec\n");
            return 2;
        }
        if (args.check_install) {
            const auto store = installed_store(args, args.client_app);
            const bool ready = install_receipt(args) && (!store || store->ready() || store->failed());
            std::fprintf(stderr, "[install] %s\n", ready ? "ready" : "needed");
            return ready ? 0 : 1;
        }
        if (!args.client_app.empty()) {
            // An App translated by an earlier version may lack only its database.
            scene_host = args.path;
            store = installed_store(args, args.client_app);
            if (store && !store->ready() && !store->failed() && install_receipt(args)) {
                const bool built = build_installed_store(args, scene_host, args.client_app, *store);
                std::fprintf(stderr, "[install] App database %s\n", built ? "built" : "not built");
                return 0;
            }
            std::string error;
            if (auto scene = Bundle::open(args.path, error))
                if (auto info = scene->read("Info.plist")) seed = read_info_plist(*info)["CFBundleIdentifier"];
            args.path = std::exchange(args.client_app, std::string{});
            args.exec_input.mach_services.clear();
        }
        args.opts.show_window = args.opts.hide_window = args.opts.persist_data_volume = false;
        args.opts.device_state.clear();
    }

    if (!args.graphics_stop.empty() && !graphics_cache::preparing) return 2;
    if (graphics_cache::preparing) {
        if (!args.dyld_start || args.client_app.empty() || args.shim.empty() || args.opts.device_state.empty() ||
            args.precompile_app || args.build_launch_services || args.dyld_entry_only || args.load_only) return 2;
        if (!args.graphics_stop.empty() && std::filesystem::exists(args.graphics_stop)) return 5;
        args.opts.mute_audio = args.opts.show_window = args.opts.hide_window = true;
        if (!args.exec_timeout_ms) args.exec_timeout_ms = 180000;
        SetPriorityClass(GetCurrentProcess(), background_priority());
        // The handle is process-owned, including on _Exit and forced cancellation.
        std::error_code ec;
        const auto dir = graphics_cache::common();
        std::filesystem::create_directories(dir, ec);
        if (ec) return 4;
        if (CreateFileW((dir / L"writer.lock").c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr) == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_SHARING_VIOLATION ? 6 : 4;
    }

    // Standalone instruction samples need no system files. A cache boot,
    // including the LaunchServices builder, must have the matching catalogue.
    const auto sysctls = std::filesystem::absolute(std::filesystem::u8path(argv[0])).parent_path() / "sysctl-21D61.tsv";
    if (sysctl_catalogue(sysctls).oids.empty() && !args.dyld_cache.empty()) {
        std::fprintf(stderr, "missing or invalid sysctl-21D61.tsv beside ipa-runner.\n"
                             "内核查询表缺失或损坏。请打开 IPA Studio 的“环境检查”，按页面提示点“补齐查询表”或“补回来”。已有的系统文件不用重新下载完整固件。\n"
                             "Open IPA Studio > Environment Check to repair the table, or run python scripts/setup_ios.py --repair-catalogue.\n");
        return 3;
    }

    // --build-launch-services: the scene host runs alone, without a window or a saved device, on the boot that may
    // start lsd (ipa_build_launch_services in LaunchServices.m). The files it leaves go beside the shared cache.
    bool own_store = false; // found, not given
    if (args.launch_services.empty() && !args.build_launch_services && !args.precompile_app)
        if (const auto found = installed_store(args, args.client_app); found && found->ready()) {
            const auto directory = found->directory().u8string();
            args.launch_services.assign(directory.begin(), directory.end());
            own_store = true;
        }
    const auto launch_services = launch_services_directory(args);
    std::string installed_app, store_key;
    if (args.build_launch_services) {
        // A store containing an installed App must never replace the one
        // shared by all clients of this firmware.
        if (!args.client_app.empty()) {
            std::error_code ec;
            const auto firmware = std::filesystem::u8path(args.dyld_cache).parent_path() / "launch-services";
            const auto shared = std::filesystem::weakly_canonical(firmware, ec);
            if (args.launch_services.empty() || ec || std::filesystem::weakly_canonical(launch_services, ec) == shared || ec ||
                !std::filesystem::create_directories(launch_services, ec)) {
                std::fprintf(stderr, "a per-App build requires a new, separate --launch-services directory\n");
                return 2;
            }
            installed_app = std::exchange(args.client_app, std::string{});
        }
        if (args.dyld_cache.empty() || args.shim.empty()) {
            std::fprintf(stderr, "--build-launch-services requires the scene host, --dyld-cache and --shim\n");
            return 2;
        }
        args.dyld_start = true;
        args.opts.show_window = args.opts.hide_window = false;
        const std::string temporary = "ipa-launch-services-";
        std::error_code ec;
        // What a build that was ended from outside, such as with the computer, has left there.
        for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::temp_directory_path(), ec)) {
            const auto name = entry.path().filename().wstring();
            if (!name.starts_with(std::wstring(temporary.begin(), temporary.end()))) continue;
            const HANDLE owner = OpenProcess(SYNCHRONIZE, FALSE, DWORD(std::wcstoul(name.c_str() + temporary.size(), nullptr, 10)));
            const bool running = owner ? WaitForSingleObject(owner, 0) == WAIT_TIMEOUT : GetLastError() == ERROR_ACCESS_DENIED;
            if (owner) CloseHandle(owner);
            if (!running) std::filesystem::remove_all(entry.path(), ec);
        }
        args.opts.device_state = std::filesystem::temp_directory_path() / (temporary + std::to_string(GetCurrentProcessId()));
        args.exec_input.environment.push_back("IPA_BUILD_LAUNCH_SERVICES=1");
        if (!args.exec_timeout_ms) args.exec_timeout_ms = 10 * 60 * 1000;
    } else {
        args.exec_input.launch_services = launch_services;
    }

    // The host installation can carry its verified system trust input beside
    // the runner, just as it carries the original dyld/cache resources. The
    // normal exec path still checks the pinned IM4P payload and CodeDirectory;
    // discovering a file never grants an entitlement by itself. An explicit
    // --cryptex-trust-cache remains authoritative, including its errors.
    if (args.dyld_start && args.exec_input.cryptex_trust_cache.empty()) {
        const auto sidecar = std::filesystem::absolute(std::filesystem::u8path(argv[0])).parent_path() / "cryptex.trustcache";
        std::error_code ec;
        const auto status = std::filesystem::status(sidecar, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            std::fprintf(stderr, "cannot inspect Cryptex trust cache: %s\n", ec.message().c_str());
            return 3;
        }
        if (std::filesystem::exists(status)) {
            const auto utf8 = sidecar.u8string();
            args.exec_input.cryptex_trust_cache.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
        }
    }
    // The same for 21D61's FUD/StaticTrustCache.img4, which makes the system
    // daemons (audiomxd) platform binaries; its trst payload is pinned too.
    if (args.dyld_start && args.exec_input.static_trust_cache.empty()) {
        const auto sidecar = std::filesystem::absolute(std::filesystem::u8path(argv[0])).parent_path() / "StaticTrustCache.img4";
        std::error_code ec;
        const auto status = std::filesystem::status(sidecar, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            std::fprintf(stderr, "cannot inspect static trust cache: %s\n", ec.message().c_str());
            return 3;
        }
        if (std::filesystem::exists(status)) {
            const auto utf8 = sidecar.u8string();
            args.exec_input.static_trust_cache.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
        }
    }

    std::ostringstream rep;
    rep << "{\n  \"tool\": \"ipa-runner\",\n  \"input\": " << q(args.path) << ",\n";
    rep << "  \"network_enabled\": " << (args.opts.network ? "true" : "false") << ",\n";
    auto write_report = [&](const std::string& tail) {
        if (args.report.empty()) return;
        std::ofstream f(std::filesystem::u8path(args.report), std::ios::binary);
        f << rep.str() << tail << "}\n";
    };

    const auto t_load = Clock::now();
    auto domain = std::make_shared<IpcDomain>();
    if (args.dyld_start && !args.build_launch_services && !launch_services.empty()) provide_feature_flags(*domain, launch_services);
    domain->builds_launch_services = args.build_launch_services;
    // The device tree iBoot hands the kernel: given, or DeviceTree.d84ap
    // beside the runner (the decompressed payload of 21D61's
    // usr/standalone/firmware/devicetree.img4). Without it the IODeviceTree
    // plane does not exist, as before.
    bool device_tree_beside_runner = false;
    if (args.dyld_start && args.device_tree.empty()) {
        const auto sidecar = std::filesystem::absolute(std::filesystem::u8path(argv[0])).parent_path() / "DeviceTree.d84ap";
        std::error_code ec;
        if (std::filesystem::exists(sidecar, ec)) {
            const auto utf8 = sidecar.u8string();
            args.device_tree.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
            device_tree_beside_runner = true;
        } else if (ec && ec != std::errc::no_such_file_or_directory) {
            std::fprintf(stderr, "cannot inspect the device tree: %s\n", ec.message().c_str());
            return 3;
        }
    }
    if (!args.device_tree.empty()) {
        std::string error;
        domain->device_tree = DeviceTree::load(std::filesystem::u8path(args.device_tree), error);
        if (!domain->device_tree) {
            std::fprintf(stderr, "%s: %s\n", args.device_tree.c_str(), error.c_str());
            return 3;
        }
    }
    if (args.dyld_start || !args.shim.empty()) {
        PlistStringArrays arrays;
        bool has_microphone_purpose = false, has_camera_purpose = false;
        if (args.dyld_start && (!args.client_app.empty() || args.exec_input.guest_path.empty())) {
            std::string bundle_error;
            auto app = Bundle::open(args.client_app.empty() ? args.path : args.client_app, bundle_error);
            if (app) {
                if (auto info = app->read("Info.plist")) {
                    auto plist = read_info_plist(*info, &arrays);
                    if (!args.client_app.empty()) graphics_cache::bundle = plist["CFBundleIdentifier"];
                    const auto camera = plist.find("NSCameraUsageDescription");
                    has_camera_purpose = camera != plist.end() && camera->second.find_first_not_of(" \t\r\n") != std::string::npos;
                    // AVAudioSession.h: an App without NSMicrophoneUsageDescription may not even ask.
                    const auto purpose = plist.find("NSMicrophoneUsageDescription");
                    has_microphone_purpose = purpose != plist.end() && purpose->second.find_first_not_of(" \t\r\n") != std::string::npos;
                }
            }
        }
        args.camera = args.camera && !args.client_app.empty() && has_camera_purpose;
#ifdef _WIN32
        // The pattern never enumerates hardware. The physical camera needs
        // a visible window for interactive consent and the recording indicator.
        if (args.camera && !args.camera_pattern)
            args.camera = args.opts.show_window && !args.opts.hide_window && CameraReader::present(args.opts.host_cache);
#endif
        args.microphone = args.microphone && !args.client_app.empty() && has_microphone_purpose;
        AudioOutput::test_clock = args.microphone_tone && args.opts.mute_audio; // also for an App without a purpose
        int orientation;
        args.opts.display = load_display_settings(std::filesystem::u8path(argv[0]), std::filesystem::u8path(args.display_settings),
                                                  arrays, orientation, args.opts.window_scale);
        if (!args.client_app.empty()) {
            args.exec_input.environment.push_back("IPA_SCENE_INTERFACE_ORIENTATION=" + std::to_string(orientation));
            args.exec_input.environment.push_back("IPA_SCENE_EDGES=" + scene_edges(args.opts.display));
        }
        args.device_settings = load_device_settings(std::filesystem::u8path(argv[0]), std::filesystem::u8path(args.display_settings));
        args.opts.languages = apple_languages(args.device_settings);
        if (!args.client_app.empty() && args.device_settings.dark)
            args.exec_input.environment.push_back("IPA_SCENE_INTERFACE_STYLE=2"); // UIUserInterfaceStyleDark
        if (const auto& at = args.device_settings.location; at && !args.client_app.empty()) // Location.m
            args.exec_input.environment.push_back("IPA_LOCATION=" + std::to_string(at->latitude) + "," + std::to_string(at->longitude));
        if (!args.client_app.empty() && args.microphone) args.exec_input.environment.push_back("IPA_MICROPHONE=1"); // Privacy.m
        args.opts.oriented_scene = !args.client_app.empty() && std::find(args.exec_input.mach_services.begin(),
            args.exec_input.mach_services.end(), "com.apple.frontboard.systemappservices") != args.exec_input.mach_services.end();
    }
    // The tree describes one board (its root takes the first compatible
    // string as its name, D84AP here); the display profile says which device
    // the guest is (display_settings.cpp: iPad14,3 / J617AP for the iPad
    // profile). Mixed, UIKit sees the phone's hardware with the iPad's screen
    // and looks for artwork that device does not have (BoundingPathBitmap-
    // 1668x2388-834x1194-2.00x). The screen must be that board's too: the
    // tree's /product artwork-device-subtype is the panel's native height in
    // pixels (2796 for D84AP) and artwork-scale-factor its scale. A smaller
    // screen under the same identity is what UIKit takes for Display Zoom
    // (landscape then has a compact width). A tree found beside the runner is
    // left out for another device; one given on the command line stops.
    if (domain->device_tree && args.dyld_start) {
        const auto& board = domain->device_tree->root().global_name;
        const std::string model = args.opts.display.hardware_model;
        const bool same = board.size() == model.size() &&
            std::equal(board.begin(), board.end(), model.begin(), [](char a, char b) { return std::tolower(uint8_t(a)) == std::tolower(uint8_t(b)); });
        const auto u32_property = [&](const char* key) -> std::optional<uint32_t> {
            const auto* product = domain->device_tree->from_path("/product");
            const auto* property = product ? product->property(key) : nullptr;
            if (!property || property->value.size() != 4) return std::nullopt;
            uint32_t value;
            std::memcpy(&value, property->value.data(), 4);
            return value;
        };
        const auto& display = args.opts.display;
        const uint32_t pixel_height = std::max(display.width_points, display.height_points) * display.scale;
        const auto native_height = u32_property("artwork-device-subtype");
        const auto native_scale = u32_property("artwork-scale-factor");
        std::string mismatch;
        char text[192];
        if (!same) {
            std::snprintf(text, sizeof text, "is for %s, the display profile's device is %s", board.c_str(), model.c_str());
            mismatch = text;
        } else if (!native_height || !native_scale) {
            mismatch = "has no /product artwork-device-subtype and artwork-scale-factor";
        } else if (*native_height != pixel_height || *native_scale != display.scale) {
            std::snprintf(text, sizeof text, "is for a %u-pixel screen at %ux, the display profile's is %u pixels at %ux",
                          *native_height, *native_scale, pixel_height, display.scale);
            mismatch = text;
        }
        if (!mismatch.empty()) {
            if (!device_tree_beside_runner) {
                std::fprintf(stderr, "%s: the device tree %s\n", args.device_tree.c_str(), mismatch.c_str());
                return 3;
            }
            // The sound goes to the PC's output with every panel, so the verified
            // tree beside the runner still describes the speaker, also for the iPad
            // profile: its own tree is not at hand, and without a device the system's
            // player ends an MP3 at once and plays the rest without a sound.
            // Explicit trees still require an exact match above.
            if (native_height && native_scale) domain->audio_tree = domain->device_tree;
            std::fprintf(stderr, "[device-tree] %s beside the runner %s: %s\n", args.device_tree.c_str(), mismatch.c_str(),
                         domain->audio_tree ? "audio only" : "not loaded");
            domain->device_tree.reset();
        }
    }
    if (args.dyld_start && !args.precompile_app && args.opts.device_state.empty())
        args.opts.device_state = library_directory(std::filesystem::u8path(argv[0])) / "device-state";
#ifdef _WIN32
    if (args.dyld_start && !args.precompile_app) {
        // Payloads below volumes/<digest>/files have longer paths than the
        // database. Extend the entire root, including migrations and cleanup.
        args.opts.device_state = host_tree_root(args.opts.device_state);
        args.opts.device_udid = device_udid(args.opts.device_state, args.renew_device_udid);
    }
    else if (args.renew_device_udid) { std::fprintf(stderr, "--renew-device-udid requires --dyld-start\n"); return 2; }
#endif
    auto server_opts = args.opts;
    // The scene host keeps nothing: it stands in for SpringBoard, which is not an application with a data container.
    // A volume of its own would be the same one for every application, and the first of them would keep it locked.
    if (!args.client_app.empty()) server_opts.persist_data_volume = false;
    if (!args.client_app.empty()) server_opts.frame_summary = false;
    if (!args.client_app.empty()) server_opts.frame_timings.clear();
    Process proc(server_opts, domain);
    proc.capture_stdout = !args.report.empty();
    std::string error;
    if (!args.client_app.empty() && (!args.dyld_start || args.dyld_entry_only)) {
        std::fprintf(stderr, "--client-app requires a full --dyld-start launch\n");
        return 2;
    }
    if ((!args.exec_input.guest_path.empty() || !args.exec_input.environment.empty() || !args.exec_input.insert_libraries.empty() ||
         !args.exec_input.static_trust_cache.empty() || !args.exec_input.cryptex_trust_cache.empty() ||
         !args.exec_input.mach_services.empty()) && !args.dyld_start) {
        std::fprintf(stderr, "exec path, environment, launchd services and static trust cache require a dyld exec launch\n");
        return 2;
    }
    if (args.opts.photo_access != PhotoAccess::Deny && (args.opts.photo_folder.empty() || args.client_app.empty())) {
        std::fprintf(stderr, "--photo-access requires --photos and --client-app\n");
        return 2;
    }
    if (!args.opts.user_session && !args.dyld_start) {
        std::fprintf(stderr, "--no-user-session requires a dyld exec launch\n");
        return 2;
    }
    if ((!args.dyld_start && !args.dyld_bootstrap.empty()) || (args.dyld_entry_only && !args.dyld_bootstrap.empty())) {
        std::fprintf(stderr, "--dyld-bootstrap requires --dyld-start and cannot be used with --dyld-entry-only\n");
        return 2;
    }
    if (args.dyld_start && (args.path.empty() || args.dyld_cache.empty() || args.load_only || args.no_init ||
        !args.preload.empty() || !args.call.empty() || !args.cache_call.empty() || !args.cache_init.empty() || args.opts.syscall_enosys)) {
        std::fprintf(stderr, "--dyld-start requires an App and --dyld-cache, without diagnostic loading/call options\n");
        return 2;
    }
    std::vector<uint8_t> shim_bytes;
    std::unique_ptr<Process> client_task;
    std::string client_error;
    std::future<bool> client_mapped; // Join before destroying the task or its error string on early return.
    // Without a SceneHost client the launched App itself is the foreground application.
    proc.foreground_application = args.client_app.empty() && args.dyld_start;
    if (!args.dyld_cache.empty()) {
        std::shared_future<RootResult> root = std::async(std::launch::async, open_root_volume, args.dyld_cache).share();
        if (!args.client_app.empty()) {
            auto client_options = args.opts;
            client_options.persist_data_volume = true;
            client_task = std::make_unique<Process>(client_options, domain);
            client_task->capture_stdout = !args.report.empty();
            client_task->foreground_application = true;
            client_task->mem.trace_writers();
            proc.device = client_task.get();
            client_mapped = std::async(std::launch::async, [&, root] { return map_system(*client_task, args.dyld_cache, client_error, root); });
        }
        if (!map_system(proc, args.dyld_cache, error, root)) {
            std::fprintf(stderr, "shared cache: %s\n", error.c_str());
            return 3;
        }
        if (!args.shim.empty()) {
            // The real dyld inserts IPAShim; it is also the Metal driver.
            std::ifstream in(std::filesystem::u8path(args.shim), std::ios::binary);
            auto bytes = read_startup_file(in);
            if (!in.good() && !in.eof() || bytes.empty()) {
                std::fprintf(stderr, "cannot read shim %s\n", args.shim.c_str());
                return 3;
            }
            // A --client-app (the App hosted by a scene host job) gets the same
            // shim: both tasks read the virtual display through it.
            shim_bytes = bytes;
            install_shim(proc, std::move(bytes));
            domain->metal_driver = true;
            proc.shim_inserted = 1;
            args.exec_input.environment.push_back(std::string("DYLD_INSERT_LIBRARIES=") + kShimGuestPath);
        }
        if (!args.cache_call.empty() || !args.cache_init.empty()) {
            const int rc = run_cache_call(proc, args);
            proc.files.stop_dns();
            if (proc.frame_summary) proc.frame_summary->finish(stderr);
            std::fflush(stdout);
            std::fflush(stderr);
            KernelFiles::report_lock_statistics(), std::_Exit(rc);
        }
    }
    if (args.dyld_start) {
        // SceneHost is a separate process. User libraries belong only to its client.
        std::vector<std::string> client_libraries;
        if (!args.client_app.empty()) client_libraries.swap(args.exec_input.insert_libraries);
        const auto default_bootstrap = (std::filesystem::u8path(args.dyld_cache).parent_path() / "dyld").u8string();
        const std::string bootstrap = args.dyld_entry_only ? std::string() : !args.dyld_bootstrap.empty()
            ? args.dyld_bootstrap : std::string(reinterpret_cast<const char*>(default_bootstrap.data()), default_bootstrap.size());
        if (args.precompile_app) {
            auto thread = proc.create_thread(args.opts.main_stack, error);
            ExecImage image;
            if (!thread || !prepare_exec(proc, *thread, args.path, bootstrap, args.exec_input, {}, image, error)) {
                std::fprintf(stderr, "install exec: %s\n", error.c_str());
                return 3;
            }
            configure_translations(proc);
            if (valid_cache_name(seed) && seed != proc.bundle_identifier)
                proc.translations.seed_from(proc.opts.host_cache / "translations" / (seed + ".bin"));
            if (!precompile_app(proc, *thread, image, args.exec_input.insert_libraries, shim_bytes)) return 4;
            if (!install_receipt(args, &proc)) std::fprintf(stderr, "[install] no completion receipt\n");
            if (store && !store->ready() && !store->failed())
                std::fprintf(stderr, "[install] App database %s\n", build_installed_store(args, scene_host, args.path, *store) ? "built" : "not built");
            return 0;
        }
        ApplicationServices services(domain,args.dyld_cache,bootstrap,args.exec_input.static_trust_cache,
                                     args.exec_input.cryptex_trust_cache,shim_bytes);
        if (!args.dyld_entry_only) {
            domain->start_service = [&](Process& owner, const LaunchdServiceBundle& service, const std::shared_ptr<Port>& port) {
                return services.launch(owner,service,port);
            };
            domain->start_daemon = [&](Process& owner, const LaunchdDaemon& daemon) {
                auto failure = services.launch_daemon(owner, daemon);
                if (failure.empty() && daemon.label == "com.apple.assetsd" && domain->photos) domain->photos->library_started();
                return failure;
            };
            domain->relaunch_daemon = [&](std::shared_ptr<const LaunchdDaemon> daemon) {
                services.request_relaunch(std::move(daemon));
            };
        }
        auto thread = proc.create_thread(args.opts.main_stack, error);
        ExecImage image;
        if (!thread || !prepare_exec(proc, *thread, args.path, bootstrap, args.exec_input, args.guest_args, image, error)) {
            std::fprintf(stderr, "exec: %s\n", error.c_str());
            write_report("  \"mode\": \"dyld-start\",\n  \"result\": {\"status\": \"exec_failed\", \"error\": " + q(error) + "}\n");
            return 3;
        }
        if (!apply_device_settings(proc.files, proc.rootfs.get(), args.device_settings, error)) {
            std::fprintf(stderr, "device settings: %s\n", error.c_str());
            return 3;
        }
        if (args.build_launch_services) {
            if (installed_app.empty()) {
                services.set_device_files(proc);
            } else {
                // Give installd and lsd the same namespace as on a client
                // boot, including the class-1 container (exec.cpp). No
                // client thread runs. Keep this mount out of live_tasks.
                client_task = std::make_unique<Process>(args.opts, std::make_shared<IpcDomain>());
                auto& app = *client_task;
                app.bundle = Bundle::open(installed_app, error);
                if (!app.bundle) { std::fprintf(stderr, "%s\n", error.c_str()); return 3; }
                const auto info = app.bundle->read("Info.plist");
                if (!info) return 3;
                auto plist = read_info_plist(*info);
                app.bundle_identifier = plist["CFBundleIdentifier"];
                if (app.bundle_identifier.empty()) return 3;
                app.files.bundle_root = proc.files.bundle_root.substr(0, proc.files.bundle_root.rfind('/') + 1)
                                      + app.bundle->app_name;
                app.files.mount_bundle(app.bundle);
                std::string version, home;
                for (const char* key : {"CFBundleVersion", "CFBundleShortVersionString"})
                    if (const auto it = plist.find(key); it != plist.end()) version += it->second + "\n";
                app.files.add_bundle_container_metadata(app.bundle_identifier, version);
                if (!app.files.open_data_volume(app, args.opts.device_state / "volumes", home, error)) {
                    std::fprintf(stderr, "installed App: %s\n", error.c_str());
                    return 3;
                }
                // 21D61 MICodeSigningInfo (InstalledContentLibrary
                // 0x1baaf3054..35b8) reads the verified installation record.
                const auto exe = plist["CFBundleExecutable"];
                if (exe.empty() || exe == "." || exe == ".." || exe.find_first_of("/\\:") != exe.npos ||
                    exe.find('\0') != exe.npos) return 3;
                auto view = app.bundle->view(exe);
                std::optional<std::vector<uint8_t>> bytes;
                if (!view) {
                    bytes = app.bundle->read(exe);
                    if (!bytes) return 3;
                    view = std::span<const uint8_t>(*bytes);
                }
                const auto image = macho::parse(*view, true);
                if (!image.image) return 3;
                const auto code = verify_image_signature(*image.image, error, app.opts.signature_policy);
                if (!code || !code->mismatches.empty()) {
                    std::fprintf(stderr, "installed App signature: %s\n", error.c_str());
                    return 3;
                }
                store_key = installed_store_key(*app.bundle, *code, *info);
                if (!code->der_entitlements.empty()) {
                    CfValue entitlements;
                    if (!install_entitlements(*code, entitlements)) return 3;
                    CfValue signing = CfValue::dictionary();
                    signing.set("com.apple.MobileContainerManager.Entitlements", std::move(entitlements));
                    signing.set("CodeInfoIdentifier", CfValue::text(code->identifier));
                    if (!code->team.empty()) signing.set("TeamIdentifier", CfValue::text(code->team));
                    signing.set("AdHocSigned", CfValue::flag((code->flags & 2) != 0));
                    // ContainerManagerCommon 0x1d24c2548..259c reads the
                    // installation mapping, 0x1d24be714..7b4 / 0x1d251dbc0
                    // deserialize each entry. Let containermanagerd import
                    // the mapping into its own database on this first boot.
                    auto entry = CfValue::dictionary();
                    entry.set("CodeSigningInfo", std::move(signing));
                    entry.set("DataContainerClass", CfValue::number(2)); // application data
                    auto mapping = CfValue::dictionary();
                    mapping.set(app.bundle_identifier, std::move(entry));
                    const std::string library = "/private/var/root/Library/MobileContainerManager";
                    if (app.files.make_device_directory(app, library, 0700, 0) ||
                        !app.files.set_device_file(library + "/mcm_code_signing_info.plist",
                                                   encode_bplist(mapping), 0600, 0)) return 3;
                }
                services.set_device_files(app);
            }
            // launchd runs its boot tasks before any job: this one makes the personas its jobs start in.
            if (error = services.run_boot_task(proc, "usermanagerd"); !error.empty()) {
                std::fprintf(stderr, "%s\n", error.c_str());
                return 3;
            }
            // And this one the table of the features that are on, which is kept with the database.
            if (error = services.run_boot_task(proc, "init_featureflags"); !error.empty()) {
                std::fprintf(stderr, "%s\n", error.c_str());
                return 3;
            }
        }
        if (!args.client_app.empty()) {
            Process& client = *client_task;
#ifdef _WIN32
            // Probe outside the kernel domain lock, alongside client setup.
            // The future joins on early exits too, before driver teardown.
            auto video_probe = std::async(std::launch::async, [] { HostVideoDecoder::available_codecs(); });
#endif
            ExecInput client_input;
            client_input.insert_libraries = std::move(client_libraries);
            client_input.static_trust_cache = args.exec_input.static_trust_cache;
            client_input.cryptex_trust_cache = args.exec_input.cryptex_trust_cache;
            ExecImage client_image;
            auto client_thread = client.create_thread(args.opts.main_stack, error);
            const bool mapped = client_mapped.get() && client_thread;
            if (!client_error.empty()) error = client_error;
            if (mapped && !shim_bytes.empty()) {
                install_shim(client, shim_bytes);
                client.shim_inserted = 1;
#ifdef _WIN32
                prepare_metal(client);
#endif
                client_input.environment.push_back(std::string("DYLD_INSERT_LIBRARIES=") + kShimGuestPath);
            }
#ifdef _WIN32
            client_input.environment.push_back("IPA_AUDIO_INPUT=1"); // AudioSession.m
            if (args.microphone) client_input.environment.push_back("IPA_MICROPHONE=1"); // the same for an older shim
#endif
            client_input.environment.insert(client_input.environment.end(), args.opts.diagnostic_environment.begin(),
                                            args.opts.diagnostic_environment.end());
            if (!mapped ||
                !prepare_exec(client, *client_thread, args.client_app, bootstrap, client_input, {}, client_image, error)) {
                std::fprintf(stderr, "client exec: %s\n", error.c_str());
                write_report("  \"mode\": \"dyld-pair\",\n  \"result\": {\"status\": \"client_exec_failed\", \"error\": " + q(error) + "}\n");
                return 3;
            }
            if (!args.launch_services.empty()) {
                std::ifstream receipt(launch_services / "Client.id", std::ios::binary);
                if (receipt) {
                    const auto info = client.bundle->read("Info.plist");
                    if (!client.executable_signature || client.invalid_code_pages || !info) return 3;
                    const auto key = installed_store_key(*client.bundle, *client.executable_signature, *info);
                    std::string actual(key.size(), '\0');
                    if (!receipt.read(actual.data(), actual.size()) || key != actual || receipt.peek() != EOF) {
                        std::fprintf(stderr, "the LaunchServices store is for another client or build\n");
                        if (!own_store) return 3;
                    } else domain->installed_app_store = true;
                }
            }
            if (!apply_device_settings(client.files, client.rootfs.get(), args.device_settings, error)) {
                std::fprintf(stderr, "device settings: %s\n", error.c_str());
                return 3;
            }
            if (!provide_keyboard_layouts(client.files, client.rootfs.get(), client.opts.display, error)) {
                std::fprintf(stderr, "keyboard layouts: %s\n", error.c_str());
                return 3;
            }

            bool camera_present = false;
            domain->alerts = std::make_shared<SystemAlerts>(client);
            client.photos_guarded = true;
#ifdef _WIN32
            if (args.camera) {
                // FigCaptureGetCaptureDeviceCreateFunction (21D61 table at
                // 0x1e03f66c8). H13 is absent from both the D84 cache and
                // the system volume. Leave the system's H16 image alone.
                constexpr auto path = "/System/Library/MediaCapture/H13ISP.mediacapture";
                std::ifstream input(std::filesystem::u8path(args.path) / "IPACaptureV1.mediacapture", std::ios::binary);
                if (input && !client.files.has_file(path) && !proc.files.has_file(path)) {
                    auto plugin = read_startup_file(input);
                    if (!input.bad() && !plugin.empty() &&
                        provide_camera_model(client.files, proc.files, client.rootfs.get(), client.opts.display,
                                             args.camera_pattern || CameraReader::advertises_hd())) {
                        client.files.add_file(path, plugin);
                        proc.files.add_file(path, std::move(plugin));
                        domain->camera = std::make_shared<Camera>(client, *domain->alerts, args.camera_pattern);
                        domain->capture_driver = std::make_shared<Port>();
                        domain->capture_driver->kind = PortKind::CaptureDriver;
                        camera_present = true;
                    }
                }
            }
            domain->microphone = std::make_shared<Microphone>(client, *domain->alerts, args.microphone_tone, args.microphone);
#endif
            // The daemons of the App share these files. Not for proc: containermanagerd, which runs only while the
            // LaunchServices database is built, deletes containers that have no metadata.
            if (!provide_screen_answers(client.files, client.rootfs.get(), client.opts.display, camera_present, error)) {
                std::fprintf(stderr, "screen answers: %s\n", error.c_str());
                return 3;
            }
            if (client.opts.persist_data_volume) services.set_device_files(client);
            if (args.opts.photo_access != PhotoAccess::Deny) {
                auto job = std::make_shared<LaunchdDaemon>();
                job->label = PhotoLibrary::kFolderJob;
                job->program = "/usr/libexec/photofolder";
                job->user = "mobile";
                job->throttle_interval = 0;
                job->host_program = std::filesystem::u8path(args.path) / "PhotoFolder";
                std::error_code ec;
                if (std::filesystem::exists(job->host_program, ec))
                    domain->photos = std::make_shared<PhotoLibrary>(client, *domain->alerts, [&services, job](std::chrono::milliseconds delay) {
                        services.request_start(job, delay);
                    });
                else std::fprintf(stderr, "[photos] this scene host has no PhotoFolder: the App gets no photo library\n");
            }
            // Installed Apps live on the shared container volume, where
            // runningboardd reads an App's Info.plist to identify its process.
            // The scene host serves com.apple.runningboard, so it sees the
            // hosted App's Info.plist at the App's own bundle path.
            if (client.bundle && !client.files.bundle_root.empty()) {
                if (auto info = client.bundle->read("Info.plist"))
                    proc.files.add_file(client.files.bundle_root + "/Info.plist", std::move(*info));
            }

            // The scene host's translations cover much of the system code an
            // App runs first (UIKit, Foundation, dyld): an App's first launch
            // starts from them (translations.h seed_from).
            if (!client.opts.host_cache.empty() && valid_cache_name(proc.bundle_identifier))
            {
                client.translations.seed_from(client.opts.host_cache / "translations" / (proc.bundle_identifier + ".bin"));
                // The system code each App runs is recorded, and the scene host
                // compiles it ahead: a later App's first launch starts from it.
                const auto recorded = client.opts.host_cache / "translations" / "system-code";
                client.translations.record_used(recorded, GuestMemory::kCacheBase, GuestMemory::kCacheEnd);
                proc.translations.precompile(recorded);
            }

            if (!shim_bytes.empty() && !domain->installed_app_store) build_launch_services_beside(args, launch_services);
            struct {
                std::mutex mutex;
                std::condition_variable_any changed;
                std::atomic<bool> asked{false};
            } closing; // the window; see below
            ExecResult server_result{};
            std::thread server([&] {
                server_result = start_exec(proc, *thread, image);
                proc.request_exit(server_result.code);
                proc.files.stop_dns();
                if (!proc.kernel.terminate_space()) {
                    server_result = {134, Fault{"port-destroyed notification could not schedule receiver during task exit"}};
                }
                if (server_result.code || closing.asked) client.request_exit(server_result.code);
                // The server can exit first. Its Process stays for reporting,
                // but its descriptors must stop holding the device's ports.
                if (!client.exiting && !proc.release_files())
                    std::fprintf(stderr, "[exec] server keeps its files: one of its threads has not ended\n");
            });
            // Closing the window. SpringBoard has an App save and leave: its scene goes to the background, then
            // UIKit ends the App (SceneHost.m close_app). Whatever does not finish in time is stopped, as there; a
            // device gives it 60 s (21D61 FrontBoard 0x1a84e8e94), but here someone waits for the window to be gone.
            client.window_closed = [&closing] {
                AudioOutput::silenced = true;
                { std::lock_guard lock(closing.mutex); closing.asked = true; }
                closing.changed.notify_all();
            };
            std::jthread closer([&](std::stop_token stop) {
                std::unique_lock lock(closing.mutex);
                if (!closing.changed.wait(lock, stop, [&] { return closing.asked.load(); })) return;
                lock.unlock();
                capture_last_frame(client);
                if (stop.stop_requested()) return;
                const auto disposition = proc.kernel.terminate_job().second;
                const bool told = disposition == Kernel::HostSignal::ignored || disposition == Kernel::HostSignal::queued;
                if (told) {
                    lock.lock();
                    closing.changed.wait_for(lock, stop, std::chrono::seconds(9), [] { return false; });
                    lock.unlock();
                }
                if (stop.stop_requested()) return;
                if (told) std::fprintf(stderr, "[exec] the App did not leave within 9 s of closing its window; stopped\n");
                client.request_exit(0);
            });
            std::jthread settled([&](std::stop_token stop) { capture_settled_frames(client, stop); });
            // The system's daemons that this App asked for in its last launches start with it (service_history.h).
            std::optional<ServiceHistory> history;
            std::jthread ahead;
            const char* const no_history = std::getenv("IPA_SERVICES_AHEAD");
            if (!client.opts.host_cache.empty() && valid_cache_name(client.bundle_identifier) && !graphics_cache::preparing &&
                !(no_history && *no_history == '0')) {
                history.emplace(client.opts.host_cache / "services" / (client.bundle_identifier + ".txt"));
                {
                    std::lock_guard lock(domain->mutex); // the scene host is running
                    domain->daemon_used = [&history](const std::string& label) { history->used(label); };
                }
                ahead = std::jthread([&client, wanted = history->wanted()](std::stop_token stop) {
                    const auto began = Clock::now();
                    std::mutex mutex;
                    std::condition_variable_any due;
                    std::string started;
                    // A daemon that starts slows the App's own launch until it has taken its endpoints, also on a
                    // host with many processors (the locks of the kernel, the other half of a core): ten at once
                    // that the App then did not ask for delayed its first frame by 0.22 s of 1.8, one after the
                    // other by 0.09 s. So one at a time, two where one that is slow need not hold up the next.
                    DWORD_PTR mine = 0, all = 0;
                    const size_t processors = GetProcessAffinityMask(GetCurrentProcess(), &mine, &all) ? std::popcount(uint64_t(mine))
                                                                                                      : std::thread::hardware_concurrency();
                    // IPA_SERVICES_AT_ONCE=N (diagnostics): that many instead, and every step is told.
                    const char* const asked = std::getenv("IPA_SERVICES_AT_ONCE");
                    const bool told = asked && *asked;
                    const size_t at_once = std::max<size_t>(1, told ? size_t(std::atoi(asked)) : processors >= 8 ? 2 : 1);
                    const auto ms = [](Clock::duration d) { return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(d).count(); };
                    constexpr auto patience = std::chrono::seconds(1);
                    std::vector<std::pair<std::string, Clock::time_point>> starting; // and when to stop waiting for it
                    for (const auto& job : wanted) {
                        std::unique_lock lock(mutex);
                        due.wait_until(lock, stop, began + job.at, [] { return false; });
                        for (;;) {
                            std::erase_if(starting, [&](const auto& one) {
                                const bool up = client.kernel.daemon_checked_in(one.first);
                                if (!up && Clock::now() < one.second) return false;
                                if (told) std::fprintf(stderr, "[services] %s: %s after %lld ms\n", up ? "up" : "not waited for",
                                                       one.first.c_str(), ms(Clock::now() - (one.second - patience)));
                                return true;
                            });
                            if (starting.size() < at_once || stop.stop_requested() || client.exiting) break;
                            due.wait_for(lock, stop, std::chrono::milliseconds(10), [] { return false; });
                        }
                        if (stop.stop_requested() || client.exiting) break;
                        lock.unlock();
                        if (told) std::fprintf(stderr, "[services] ahead: %s at %lld ms\n", job.label.c_str(), ms(Clock::now() - began));
                        if (client.kernel.start_daemon_ahead(job.label)) {
                            started += " " + job.label;
                            starting.emplace_back(job.label, Clock::now() + patience);
                        }
                    }
                    if (!started.empty()) std::fprintf(stderr, "[services] started with the App:%s\n", started.c_str());
                });
            }
            std::atomic<bool> cancelled{};
            std::jthread cancel;
            if (!args.graphics_stop.empty()) {
                cancel = std::jthread([&](std::stop_token stop) {
                    while (!stop.stop_requested()) {
                        std::error_code ec;
                        if (std::filesystem::exists(args.graphics_stop, ec)) {
                            cancelled = true;
                            client.request_exit(5);
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                });
            }
            auto client_result = start_exec(client, *client_thread, client_image, args.exec_timeout_ms);
            if (cancel.joinable()) {
                cancel.request_stop();
                cancel.join();
            }
            client.request_exit(client_result.code);
            settled.request_stop();
            settled.join();
            if (ahead.joinable()) {
                ahead.request_stop();
                ahead.join();
            }
            if (history) {
                { std::lock_guard lock(domain->mutex); domain->daemon_used = nullptr; }
                history->save();
            }
            closer.request_stop();
            closer.join();
            // An App that fails while it leaves has left: nobody is told on a device either. The log and the report keep it.
            if (closing.asked) client_result.code = 0;
            domain->alerts->dismiss();
            capture_last_frame(client);
#ifdef _WIN32
            finish_metal(client); // never leave inside the graphics driver
            video_probe.wait();
#endif
            client.files.stop_dns();
            if (!client.kernel.terminate_space())
                client_result = {134, Fault{"port-destroyed notification could not schedule receiver during task exit"}};
            const bool stopped_server = proc.request_exit(0);
            server.join();
#ifdef _WIN32
            finish_metal(proc);
#endif
            services.stop();
            domain->mutex.dump();
            dump_ulock_trace();
            if (client.frame_summary) client.frame_summary->finish(stderr);
#ifdef _WIN32
            if (client.render_window) client.render_window->dump_pointer_trace();
            if (proc.render_window) proc.render_window->dump_pointer_trace();
            dump_pointer_stage_trace();
#endif
            profiler::finish();
            if (!client.files.save_data_volume())
                client_result = {134, Fault{"failed to commit client application data"}};
            if (!proc.files.save_data_volume())
                server_result = {134, Fault{"failed to commit scene host data"}};
            if (graphics_cache::preparing) {
                if (cancelled || closing.asked) client_result.code = 5;
                else if (!client_result.code && (!graphics_cache::pipelines_ok || !graphics_cache::air_ok))
                    client_result.code = 4;
            }
            write_report("  \"mode\": \"dyld-pair\",\n  \"server_stopped_by_host\": " +
                         std::string(stopped_server ? "true" : "false") +
                         ",\n  \"service_shutdown\": " + services.shutdown_report() +
                         ",\n  \"audio_devices\": " + audio_devices_report(*domain) +
                         ",\n  \"server\": " + exec_result(proc, server_result) +
                         ",\n  \"client\": " + exec_result(client, client_result) + "\n");
            std::fflush(stdout); std::fflush(stderr);
            KernelFiles::report_lock_statistics(), std::_Exit(server_result.code ? server_result.code : client_result.code);
        }
        auto result = start_exec(proc, *thread, image, args.exec_timeout_ms);
        proc.request_exit(result.code);
        proc.files.stop_dns();
        // Just like a client in dyld-pair, drop this task's IPC rights and
        // subscriptions before stopping services with outstanding transactions.
        if (!proc.kernel.terminate_space())
            result = {134, Fault{"port-destroyed notification could not schedule receiver during task exit"}};
        services.stop();
        domain->mutex.dump();
        dump_ulock_trace();
        capture_last_frame(proc);
#ifdef _WIN32
        finish_metal(proc);
        if (proc.render_window) proc.render_window->dump_pointer_trace();
        dump_pointer_stage_trace();
#endif
        if (proc.frame_summary) proc.frame_summary->finish(stderr);
        profiler::finish();
        if (args.build_launch_services) {
            if (!result.code) result.code = keep_launch_services(proc, launch_services) && keep_feature_flags(*domain, launch_services) ? 0 : 3;
            std::error_code ec;
            if (!result.code && !installed_app.empty()) {
                std::ofstream receipt(launch_services / "Client.id", std::ios::binary);
                receipt.write(store_key.data(), store_key.size());
                receipt.close();
                if (!receipt) result.code = 3;
            }
            std::filesystem::remove_all(args.opts.device_state, ec);
            std::fprintf(stderr, result.code ? "LaunchServices database not built (exit %d)\n" : "LaunchServices database built\n", result.code);
        }
        if (!proc.files.save_data_volume()) result = {134, Fault{"failed to commit application data"}};
        write_report("  \"mode\": " + q(args.dyld_entry_only ? "dyld-entry-only" : "dyld-start") +
                     ",\n  \"service_shutdown\": " + services.shutdown_report() +
                     ",\n  \"dyld_entry\": " + q(hexs(image.entry)) +
                     ",\n  \"cache_dyld_entry\": " + q(hexs(proc.cache->dyld_entry)) +
                     ",\n  \"audio_devices\": " + audio_devices_report(*domain) +
                     ",\n  \"result\": " + exec_result(proc, result) + "\n");
        std::fflush(stdout); std::fflush(stderr); KernelFiles::report_lock_statistics(), std::_Exit(result.code);
    }
    bool loaded = proc.open(args.path, error);
    // --preload: bundle-relative images loaded like dlopen() right after the
    // main executable (e.g. a framework the app normally loads via NSBundle).
    for (size_t i = 0; loaded && i < args.preload.size(); ++i)
        loaded = proc.loader->load_path(args.preload[i], error).has_value();
    const double load_ms = ms_since(t_load);

    // Image table (also printed when loading fails, for diagnosis).
    rep << "  \"load_ms\": " << load_ms << ",\n";
    if (proc.loader) {
        rep << "  \"executable\": " << q(proc.loader->executable) << ",\n";
        rep << "  \"bundle_id\": " << q(proc.loader->info_plist["CFBundleIdentifier"]) << ",\n";
        rep << "  \"images\": [\n";
        auto& images = proc.loader->images();
        for (size_t i = 0; i < images.size(); ++i) {
            auto& im = images[i];
            const auto& s = im.stats;
            rep << "    {\"path\": " << q(im.path) << ", \"state\": " << q(im.state) << ", \"error\": " << q(im.error)
                << ", \"base\": " << q(hexs(im.base)) << ", \"slide\": " << q(hexs(uint64_t(im.slide)))
                << ", \"size\": " << (im.vm_end - im.vm_start) << ", \"exports\": " << im.exports.size()
                << ", \"initializers\": " << im.initializers.size()
                << ", \"chained\": " << (im.mach && im.mach->chained_fixups.present() ? "true" : "false")
                << ", \"fixup_ms\": " << im.fixup_ms << ", \"stats\": {\"rebases\": " << s.rebases
                << ", \"binds\": " << s.binds << ", \"lazy_binds\": " << s.lazy_binds << ", \"weak_binds\": " << s.weak_binds
                << ", \"chained_rebases\": " << s.chained_rebases << ", \"chained_binds\": " << s.chained_binds
                << ", \"bound_to_bundle\": " << s.bound_to_bundle << ", \"bound_to_system\": " << s.bound_to_system
                << ", \"missing_strong\": " << s.missing_strong << ", \"missing_weak\": " << s.missing_weak << "}}"
                << (i + 1 < images.size() ? "," : "") << "\n";
            std::fprintf(stderr, "[load] %-60s %s base=%s rebase=%llu bind=%llu lazy=%llu chained=%llu/%llu missing=%llu %.1fms\n",
                         im.path.c_str(), im.state.c_str(), hexs(im.base).c_str(), (unsigned long long)s.rebases,
                         (unsigned long long)s.binds, (unsigned long long)s.lazy_binds,
                         (unsigned long long)s.chained_rebases, (unsigned long long)s.chained_binds,
                         (unsigned long long)s.missing_strong, im.fixup_ms);
        }
        rep << "  ],\n";
        const auto& names = proc.loader->traps().names();
        rep << "  \"missing_symbol_count\": " << names.size() << ",\n  \"missing_symbols\": [";
        for (size_t i = 0; i < names.size(); ++i) rep << (i ? ", " : "") << q(names[i]);
        rep << "],\n";
    }
    rep << "  \"guest_mapped_bytes\": " << proc.mem.mapped_bytes() << ",\n";
    if (!loaded) {
        std::fprintf(stderr, "load failed: %s\n", error.c_str());
        write_report("  \"result\": {\"status\": \"load_failed\", \"error\": " + q(error) + "}\n");
        return 3;
    }
    std::fprintf(stderr, "[load] %zu image(s), %zu missing strong symbol(s), %.1f ms\n", proc.loader->images().size(),
                 proc.loader->traps().count(), load_ms);
    if (args.load_only) {
        write_report("  \"result\": {\"status\": \"loaded\"}\n");
        return 0;
    }

    auto main_thread = proc.create_thread(args.opts.main_stack, error);
    if (!main_thread) {
        std::fprintf(stderr, "cannot create main thread: %s\n", error.c_str());
        return 3;
    }
    GuestThread::current = main_thread.get();
    const auto gargs = build_args(proc, proc.loader->executable, args.guest_args);

    std::string status = "exited";
    int exit_code = 0;
    double init_ms = 0, run_ms = 0;
    std::ostringstream extra;
    auto finish_fault = [&]() {
        auto f = main_thread->fault ? main_thread->fault : proc.first_fault();
        status = "fault";
        exit_code = 134;
        if (f) {
            std::fprintf(stderr, "guest fault: %s\n  pc=%s\n  lr=%s\n", f->what.c_str(), proc.describe(f->pc).c_str(),
                         proc.describe(f->lr).c_str());
            extra << "    \"fault\": {\"what\": " << q(f->what) << ", \"pc\": " << q(proc.describe(f->pc))
                  << ", \"lr\": " << q(proc.describe(f->lr)) << "},\n";
        }
    };
    auto handle_stop = [&](const RunResult& r) -> bool {  // true = keep going
        if (r.stop == Stop::Returned) return true;
        if (r.stop == Stop::Exit && !proc.first_fault()) {
            exit_code = proc.exit_code;
            return false;
        }
        finish_fault();
        return false;
    };

    bool go = true;
    const auto t_init = Clock::now();
    size_t init_count = 0;
    if (!args.no_init) {
        for (int idx : proc.loader->init_order()) {
            auto& im = proc.loader->images()[size_t(idx)];
            for (uint64_t fn : im.initializers) {
                ++init_count;
                RunResult r = main_thread->call(fn, {gargs[0], gargs[1], gargs[2], gargs[3], 0});
                if (!handle_stop(r)) {
                    go = false;
                    extra << "    \"failed_initializer\": " << q(proc.describe(fn)) << ",\n";
                    break;
                }
            }
            if (!go) break;
        }
    }
    init_ms = ms_since(t_init);

    if (go) {
        const auto t_run = Clock::now();
        if (!args.call.empty()) {
            std::optional<uint64_t> fn;
            const std::string sym = args.call[0] == '_' ? args.call : "_" + args.call;
            for (size_t i = 0; i < proc.loader->images().size() && !fn; ++i) fn = proc.loader->find_export(int(i), sym);
            if (!fn) {
                std::fprintf(stderr, "symbol not exported: %s\n", sym.c_str());
                status = "symbol_not_found";
                exit_code = 4;
            } else {
                uint64_t a[8] = {};
                for (size_t i = 0; i < args.call_args.size() && i < 8; ++i) a[i] = args.call_args[i];
                std::vector<double> times;
                RunResult r;
                for (int k = 0; k < args.repeat && go; ++k) {
                    const auto t = Clock::now();
                    r = main_thread->call(*fn, {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]});
                    times.push_back(ms_since(t));
                    go = handle_stop(r);
                }
                if (go) {
                    std::sort(times.begin(), times.end());
                    const double median = times[times.size() / 2];
                    std::printf("%s -> %llu (0x%llx)\n", sym.c_str(), (unsigned long long)r.x0, (unsigned long long)r.x0);
                    std::fprintf(stderr, "[call] %s x%d: median %.4f ms, min %.4f ms\n", sym.c_str(), args.repeat, median,
                                 times.front());
                    extra << "    \"call\": {\"symbol\": " << q(sym) << ", \"result\": " << r.x0 << ", \"repeat\": "
                          << args.repeat << ", \"median_ms\": " << median << ", \"min_ms\": " << times.front() << "},\n";
                    status = "returned";
                }
            }
        } else if (auto entry = proc.loader->main_entry()) {
            RunResult r = main_thread->call(*entry, {gargs[0], gargs[1], gargs[2], gargs[3]});
            if (handle_stop(r)) exit_code = int(r.x0);
        } else {
            status = "no_entry_point";
            exit_code = 5;
        }
        run_ms = ms_since(t_run);
    }

    // atexit handlers run on normal exit, newest first.
    if (status == "exited" || status == "returned") {
        std::vector<Process::AtExit> handlers;
        {
            std::lock_guard lock(proc.atexit_mutex);
            handlers = proc.atexit_handlers;
        }
        proc.exiting = false;
        for (auto it = handlers.rbegin(); it != handlers.rend(); ++it) {
            RunResult r = it->has_arg ? main_thread->call(it->fn, {it->arg}) : main_thread->call(it->fn, {});
            if (r.stop == Stop::Fault) {
                finish_fault();
                break;
            }
        }
    }

    std::fprintf(stderr, "[run] status=%s exit=%d init=%zu (%.1f ms) run=%.1f ms threads-left=%zu\n", status.c_str(),
                 exit_code, init_count, init_ms, run_ms, proc.thread_count() - 1);
    std::ostringstream tail;
    tail << "  \"init_ms\": " << init_ms << ",\n  \"run_ms\": " << run_ms << ",\n  \"initializers_run\": " << init_count
         << ",\n  \"hle_calls\": {";
    auto counts = proc.hle.call_counts();
    std::sort(counts.begin(), counts.end(), [](auto& a, auto& b) { return a.calls > b.calls; });
    for (size_t i = 0; i < counts.size() && i < 64; ++i) tail << (i ? ", " : "") << q(counts[i].name) << ": " << counts[i].calls;
    tail << "},\n  \"guest_stdout\": " << q(proc.captured_stdout) << ",\n  \"result\": {\n" << extra.str()
         << "    \"status\": " << q(status) << ", \"exit_code\": " << exit_code << "}\n";
    proc.files.stop_dns();
    write_report(tail.str());
    if (proc.frame_summary) proc.frame_summary->finish(stderr);
    std::fflush(stdout);
    std::fflush(stderr);
    // Detached guest threads may still be running or blocked: leave without
    // destructors, like a real process exit.
    KernelFiles::report_lock_statistics(), std::_Exit(exit_code);
}

#ifdef _WIN32
// A game paces itself in milliseconds. Keep the timer resolution and the full
// clock speed also while the window is not in the foreground.
static void configure_scheduling() {
    timeBeginPeriod(1);
    PROCESS_POWER_THROTTLING_STATE throttling{PROCESS_POWER_THROTTLING_CURRENT_VERSION};
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4 /* IGNORE_TIMER_RESOLUTION, SDK 10.0.22000 */;
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling)) {
        throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling);
    }
}

// The host's own frames, for host failures that end the process without an
// exception: the CRT reports an invalid parameter by fast-failing, which no
// terminate handler sees. Symbols come from the runner's PDB when present.
static void print_host_backtrace(const CONTEXT* fault = nullptr) {
    void* frames[48];
    USHORT count = 0;
    const HANDLE self = GetCurrentProcess();
    if (!fault) count = CaptureStackBackTrace(1, 48, frames, nullptr);
    else for (CONTEXT at = *fault; count < 48;) { // from the faulting code, not from the filter that reports it
        frames[count++] = reinterpret_cast<void*>(at.Rip);
        DWORD64 image = 0, establisher = 0;
        void* handler = nullptr;
        if (auto* function = at.Rip ? RtlLookupFunctionEntry(at.Rip, &image, nullptr) : nullptr)
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, at.Rip, function, &at, &handler, &establisher, nullptr);
        else { // a leaf function, or a call through a null pointer: the caller's address is on top of the stack
            if (!ReadProcessMemory(self, reinterpret_cast<void*>(at.Rsp), &at.Rip, sizeof at.Rip, nullptr)) break;
            at.Rsp += 8;
        }
        if (!at.Rip) break;
    }
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(self, nullptr, TRUE);
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256];
    for (USHORT i = 0; i < count; ++i) {
        const auto address = DWORD64(frames[i]);
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;
        DWORD64 offset = 0;
        IMAGEHLP_LINE64 line{sizeof(IMAGEHLP_LINE64)};
        DWORD column = 0;
        const bool named = SymFromAddr(self, address, &offset, symbol);
        if (named && SymGetLineFromAddr64(self, address, &column, &line)) {
            std::fprintf(stderr, "  host #%u %s+%#llx (%s:%lu)\n", i, symbol->Name, (unsigned long long)offset,
                         line.FileName, line.LineNumber);
            continue;
        }
        // Without a PDB the name is only that of the nearest export. The module and the offset in it are exact.
        IMAGEHLP_MODULE64 module{sizeof(IMAGEHLP_MODULE64)};
        if (SymGetModuleInfo64(self, address, &module))
            std::fprintf(stderr, "  host #%u %s+%#llx (%s)\n", i, module.ModuleName,
                         (unsigned long long)(address - module.BaseOfImage), named ? symbol->Name : "?");
        else std::fprintf(stderr, "  host #%u %p\n", i, frames[i]);
    }
}

int wmain(int argc, wchar_t** wargv) {
    std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16); // Process::guest_write flushes it
    _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
        std::fprintf(stderr, "[exec] stopped: invalid parameter passed to a host C runtime function\n");
        print_host_backtrace();
        std::fflush(stdout);
        std::fflush(stderr);
        stop_gamepad_motors();
        TerminateProcess(GetCurrentProcess(), 3);
    });
    // Guest faults are handled before this; only a host fault reaches it.
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* info) -> LONG {
        const auto* record = info->ExceptionRecord;
        std::fprintf(stderr, "[exec] stopped: host exception %#lx at %p", record->ExceptionCode, record->ExceptionAddress);
        if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2)
            std::fprintf(stderr, " (%s %#llx)", record->ExceptionInformation[0] == 1 ? "write" : record->ExceptionInformation[0] == 8 ? "execute" : "read",
                         (unsigned long long)record->ExceptionInformation[1]);
        std::fprintf(stderr, " on thread %lu\n", GetCurrentThreadId());
        // A worker inside the graphics stack may have no unwind symbols.
        // Preserve the module and relative PC even when DbgHelp cannot.
        MEMORY_BASIC_INFORMATION memory{};
        if (VirtualQuery(record->ExceptionAddress, &memory, sizeof memory) && memory.Type == MEM_IMAGE) {
            char module[MAX_PATH + 1]{};
            if (GetModuleFileNameA(static_cast<HMODULE>(memory.AllocationBase), module, MAX_PATH))
                std::fprintf(stderr, "  host image %s+%#llx\n", module,
                             (unsigned long long)(uintptr_t(record->ExceptionAddress) - uintptr_t(memory.AllocationBase)));
        }
        print_host_backtrace(info->ContextRecord);
        std::fflush(stdout);
        std::fflush(stderr);
        stop_gamepad_motors();
        return EXCEPTION_CONTINUE_SEARCH;
    });
    SetConsoleOutputCP(CP_UTF8);
    std::set_terminate([] {
        std::string reason = "unknown";
        try { if (const auto error = std::current_exception()) std::rethrow_exception(error); }
        catch (const std::exception& e) { reason = e.what(); }
        catch (...) {}
        std::fprintf(stderr, "[exec] stopped: unhandled host exception: %s\n", reason.c_str());
        report_host_memory(0);
        std::fflush(stdout);
        std::fflush(stderr);
        stop_gamepad_motors();
        std::abort();
    });
    configure_scheduling();
    std::vector<std::string> argv;
    for (int i = 0; i < argc; ++i) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(size_t(std::max(n, 1)) - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        argv.push_back(std::move(s));
    }
    try {
        return run(argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "ipa-runner: %s\n", e.what());
        return 2;
    }
}
#else
int main(int argc, char** argv) { return run(std::vector<std::string>(argv, argv + argc)); }
#endif
