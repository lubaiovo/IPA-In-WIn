#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace ipa {
// Index from the sealed device's /System/Library/xpc/launchd.plist.
struct LaunchdServiceBundle {
    std::string identifier, executable;
    std::map<std::string, std::variant<std::string, bool>> configuration;
    bool supported = false;
    bool system = false;
    std::string role_account;
    bool multiple_instances = false;
};
using LaunchdLibraryTree = std::map<std::string, std::vector<LaunchdServiceBundle>>;
std::optional<LaunchdLibraryTree> read_launchd_library_tree(std::span<const uint8_t> plist);
struct Process;
using LaunchdSearchPaths = std::map<std::string, uint64_t>;
std::string discover_launchd_services(Process&, const LaunchdSearchPaths&, std::optional<LaunchdLibraryTree>&,
                                      std::map<std::string, LaunchdServiceBundle>& local,
                                      std::map<std::string, LaunchdServiceBundle>& system, std::map<std::string, int64_t>&);
// A LaunchDaemons job of the sealed /System/Library/xpc/launchd.plist that
// launchd loads (its Disabled condition evaluated). launchd starts the job
// when one of its MachServices is first looked up.
// One LaunchEvents entry: stream, event name and its descriptor as an
// inline version-5 XPC dictionary (type word first), which is what launchd
// hands to the stream's publisher (21D61 launchd 0x10003b898..0x10003b8c4).
struct LaunchdEvent {
    std::string stream, name;
    std::vector<uint8_t> descriptor;
};
struct LaunchdDaemon {
    std::string label, program, user = "root";
    std::vector<std::string> arguments; // argv[1...]
    std::vector<std::string> mach_services;
    std::vector<std::pair<std::string, std::string>> environment; // EnvironmentVariables
    std::vector<std::string> publishes;                           // PublishesEvents streams
    std::vector<LaunchdEvent> events;                             // LaunchEvents, plist order
    std::optional<uint32_t> umask;                                // Umask
    // SoftResourceLimits / HardResourceLimits NumberOfFiles (RLIMIT_NOFILE).
    std::optional<uint64_t> soft_nofile, hard_nofile;
    std::string group;                                            // GroupName; empty: the user's
    std::string unsupported; // a job key whose behaviour is not provided here
};
using LaunchdDaemonIndex = std::map<std::string, std::shared_ptr<const LaunchdDaemon>>; // by Mach service
// Every loaded job (Disabled and other-session jobs left out), in plist
// order, besides the index of their Mach services.
std::string read_launchd_daemons(Process&, LaunchdDaemonIndex&, std::vector<std::shared_ptr<const LaunchdDaemon>>& loaded);
// launchd's per-process XPC domain, populated by libxpc routine 802.
struct LaunchdProcessDomain {
    uint64_t type = 0, handle = 0;
    std::string origin;
    LaunchdSearchPaths paths;
    std::map<std::string, std::string> environment;
    bool has_paths = false;
    static std::optional<LaunchdProcessDomain> decode(std::span<const uint8_t> dictionary, bool initialization);
};
// Inline version-5 XPC objects retained by launchd service routine 710.
// The dictionary bytes include their size and count, so 711 can return them
// without changing values, strings or nested objects.
struct LaunchdBootstrapRequest {
    uint64_t type = 0, handle = 0;
    std::string name;
    bool self = false;
    std::vector<uint8_t> bootstrap;
    static std::optional<LaunchdBootstrapRequest> decode(std::span<const uint8_t>, std::string& error);
};
// libxpc xpc_set_event (21D61 0x1f1f30a88) sends routine 400 with the
// stream, the event name, flags and, to register, a "descriptor".
struct LaunchdEventRequest {
    std::string stream, name;
    bool has_stream = false, has_name = false; // as strings (xpc_dictionary_get_string)
    uint32_t descriptor_type = 0;              // wire type of "descriptor"; 0 when absent
    std::vector<uint8_t> descriptor; // validated inline dictionary, including its type
    static std::optional<LaunchdEventRequest> decode(std::span<const uint8_t>, std::string& error);
};
// vproc_swap_integer/complex/string (21D61 libxpc 0x1f1f3d7b0..0x1f1f3db70),
// launchd routine 301: "outgsk" names the key to read, "ingsk" the one to
// write with "in"; "get"/"set" accompany them.
struct LaunchdSwapRequest {
    uint64_t outgsk = 0, ingsk = 0;
    bool has_in = false;
    static std::optional<LaunchdSwapRequest> decode(std::span<const uint8_t>, std::string& error);
};
// Only true for a fully decoded inline dictionary that fails launchd demux.
bool launchd_rejects_route(uint32_t routine, std::span<const uint8_t> dictionary);
struct LaunchdSignalRequest {
    uint64_t type = 0, handle = 0;
    int64_t signal = 0;
    std::string name;
    bool has_name = false;
    static std::optional<LaunchdSignalRequest> decode(std::span<const uint8_t>, std::string& error);
};
}
