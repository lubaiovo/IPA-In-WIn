// Offline installation uses a private exec task. No initializers or dyld run.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace ipa {
struct Process;
struct ExecImage;
class Cpu;
class GuestThread;
namespace macho { struct Image; }

bool map_install_library(Process&, Cpu&, const macho::Image&, const std::string&, uint64_t& slide, std::string& error);
bool precompile_app(Process&, GuestThread&, const ExecImage&, const std::vector<std::string>& inserted,
                    std::span<const uint8_t> shim);
}
