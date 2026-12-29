// The table of features that are on, com.apple.featureflags.shm.
//
// 21D61: the boot task init_featureflags of launchd reads the 400 property
// lists of /System/Library/FeatureFlags and of /Library/Preferences/FeatureFlags
// and leaves the hashes of the features that are on in shared memory, owned by
// root, 0644. _os_feature_enabled_impl (libsystem_featureflags 0x1cf579ca8)
// looks for that memory once in each process; without it every question takes a
// lock and looks in dictionaries (0x1cf57ae44), and CFPreferences asks some
// twenty times in one read of a preference.
//
// The table depends on the firmware and on what turn_off_features stores. So
// Apple's program runs once, while the LaunchServices database of a firmware is
// built, and every later boot starts with the table that it made.
#include "device_settings.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

#include "guest_memory.h"
#include "kernel.h"
#include "kernel_files.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ipa {
namespace {
constexpr const char* kTable = "com.apple.featureflags.shm";
constexpr uint64_t kLargest = 1 << 20;

// "FEATFLAG", then at +0x10 how many hashes follow at +0x20.
bool complete(const uint8_t* bytes, uint64_t size) {
    uint64_t count = 0;
    if (size < 0x20 || size > kLargest || std::memcmp(bytes, "FEATFLAG", 8)) return false;
    std::memcpy(&count, bytes + 0x10, 8);
    return count && count <= (size - 0x20) / 8;
}

std::shared_ptr<uint8_t> view_of(const PosixShm& object) {
#ifdef _WIN32
    if (!object.backing || object.backing->pieces.size() != 1) return {};
    void* view = MapViewOfFile(object.backing->pieces.front().section.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(object.length));
    if (!view) return {};
    if (!VirtualAlloc(view, SIZE_T(object.length), MEM_COMMIT, PAGE_READWRITE)) { UnmapViewOfFile(view); return {}; }
    return {static_cast<uint8_t*>(view), [](uint8_t* p) { UnmapViewOfFile(p); }};
#else
    return {};
#endif
}
}

bool keep_feature_flags(IpcDomain& domain, const std::filesystem::path& directory) {
    std::shared_ptr<PosixShm> object;
    {
        std::lock_guard lock(domain.named_semaphore_mutex);
        if (const auto it = domain.posix_shm.find(kTable); it != domain.posix_shm.end()) object = it->second;
    }
    if (!object) { std::fprintf(stderr, "init_featureflags left no table\n"); return false; }
    std::lock_guard lock(object->mutex);
    const auto view = view_of(*object);
    if (!view || !complete(view.get(), object->length)) { std::fprintf(stderr, "the table of init_featureflags is not complete\n"); return false; }
    std::error_code ec;
    const auto name = directory / feature_flags_file();
    auto part = name;
    part += ".part";
    {
        std::ofstream out(part, std::ios::binary);
        out.write(reinterpret_cast<const char*>(view.get()), std::streamsize(object->length));
        out.close();
        if (!out) { std::fprintf(stderr, "cannot write %s\n", part.string().c_str()); std::filesystem::remove(part, ec); return false; }
    }
    std::filesystem::rename(part, name, ec);
    if (ec) { std::fprintf(stderr, "cannot keep %s: %s\n", name.string().c_str(), ec.message().c_str()); std::filesystem::remove(part, ec); return false; }
    return true;
}

void provide_feature_flags(IpcDomain& domain, const std::filesystem::path& directory) {
    std::ifstream in(directory / feature_flags_file(), std::ios::binary);
    if (!in) return; // not built yet: the features are looked up one by one
    const std::vector<char> bytes{std::istreambuf_iterator<char>(in), {}};
    if (!complete(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()) || (bytes.size() & (GuestMemory::kPage - 1))) return;
    auto object = std::make_shared<PosixShm>();
    object->mode = 0644; // of root, as the boot task makes it
    object->length = bytes.size();
    object->backing = GuestMemory::create_named_entry(object->length);
    const auto view = view_of(*object);
    if (!view) return;
    std::memcpy(view.get(), bytes.data(), bytes.size());
    object->allocated = true;
    std::lock_guard lock(domain.named_semaphore_mutex);
    domain.posix_shm.emplace(kTable, std::move(object));
}
}
