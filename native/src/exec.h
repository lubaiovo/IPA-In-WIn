// Kernel exec preparation for route B. No dylib binding or initializers here.
#pragma once

#include <filesystem>
#include <cstdint>
#include <string>
#include <vector>

namespace ipa {
struct Process;
class GuestThread;
struct ExecImage {
    uint64_t header = 0, entry = 0, stack = 0, dyld_header = 0;
    std::string executable;
};
// The two files of the LaunchServices database: what lsd's getServerStore and getSystemContentStore answer with.
inline constexpr const char* kLaunchServicesFiles[] = {"SystemContent.csstore", "LaunchServices.csstore"};

struct ExecInput {
    std::string guest_path; // explicit vnode path for an unbundled Mach-O
    std::vector<std::string> environment;
    std::vector<std::string> insert_libraries; // bundle-relative paths, loaded by the original dyld
    std::vector<std::string> mach_services; // host job's ordinary MachServices entries
    std::vector<std::string> system_services; // a LaunchDaemon's MachServices, in the system domain
    // Host directory with the firmware's LaunchServices database, for a bundle that serves it (exec.cpp).
    std::filesystem::path launch_services;
    // launchd's spawn attribute _POSIX_SPAWN_NANO_ALLOCATOR. 21D61 /sbin/launchd 0x100003bd0..bec has it for every job of
    // the process type App (0x100007528..50).
    bool nano_allocator = false;
    std::string static_trust_cache;
    std::string cryptex_trust_cache;
};
bool prepare_exec(Process&, GuestThread&, const std::string& path, const std::string& bootstrap,
                  const ExecInput&, const std::vector<std::string>& args, ExecImage&, std::string& error);
}
