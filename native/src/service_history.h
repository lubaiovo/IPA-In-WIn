#pragma once
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>
namespace ipa {
// The LaunchDaemons that an App asked for in its last launches, kept in the host cache.
//
// On a device most of them run before the App does: the system or another App needed them. Here the first message to one
// starts it, and the thread that sent it, often the App's main thread, waits until the daemon is up: half a second for
// mediaserverd. So they start with the App the next time.
class ServiceHistory {
public:
    using Clock = std::chrono::steady_clock;
    explicit ServiceHistory(std::filesystem::path file);
    // Each is wanted two seconds before the moment the last launch asked for it, to leave the processors to the App
    // until then, and at the latest when the App has settled.
    struct Wanted { std::string label; std::chrono::milliseconds at; };
    std::vector<Wanted> wanted() const;
    void used(const std::string& label);
    void save() const; // at the end of the launch
private:
    struct Entry { int64_t after = 0; int unused = 0; bool used = false; }; // milliseconds into the launch, launches without it
    std::filesystem::path file_;
    const Clock::time_point began_ = Clock::now();
    mutable std::mutex mutex_;
    std::map<std::string, Entry> entries_;
};
}
