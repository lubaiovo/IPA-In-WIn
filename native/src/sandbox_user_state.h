#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ipa {

// 21D61 Sandbox kext per-user container state ("ustate"): for each uid a home
// and temporary directory, and maps from container identifiers to data and
// group container paths. containermanagerd writes it with Sandbox policy call
// 15 and reads it back with call 16 subsystem 2; the kernel keeps it for the
// virtual boot. Both directions use the kext's packed item buffer:
// {uint16 kind, uint16 tag, uint32 value or length} followed by the data
// padded to 8 bytes, and an all-zero header ends the buffer.
class SandboxUserStates {
public:
    // Policy initialization (0xfffffff02a160154) creates one state per role
    // account of a built-in table and keeps uid 0's as the system state.
    SandboxUserStates();

    // Call 15 (0xfffffff02a15eaf8). Returns 0 or a Darwin errno.
    int apply(const uint8_t* bytes, size_t size);
    // Call 16 subsystem 2 (0xfffffff02a1722f0). uid UINT32_MAX: every state.
    // ESRCH if there is no state for the uid. On success out holds the packed
    // buffer including its terminating header.
    int serialize(uint32_t uid, std::vector<uint8_t>& out) const;

private:
    // OSDictionary: insertion order; setObject replaces in place and
    // removeObject shifts the later entries down.
    using Map = std::vector<std::pair<std::string, std::string>>;
    struct State {
        uint32_t uid = 0;
        std::string home, temp;
        Map data, group;
    };

    static void set(Map& map, const std::string& key, const std::string& value);
    static void remove(Map& map, const std::string& key);
    static std::string key_for(const std::string& key, uint32_t persona);
    std::shared_ptr<State> find(uint32_t uid) const;
    int serialize_one(const State& state, std::vector<uint8_t>& out) const;

    std::vector<std::shared_ptr<State>> states_; // front: added last
    std::shared_ptr<State> system_;
    Map system_containers_, system_group_containers_;
    uint32_t foreground_uid_ = UINT32_MAX; // 0xfffffff02a769c78, initially -1
};

} // namespace ipa
