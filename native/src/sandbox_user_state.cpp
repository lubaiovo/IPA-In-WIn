#include "sandbox_user_state.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace ipa {
namespace {

constexpr int kESRCH = 3, kEINVAL = 22, kERANGE = 34;
constexpr uint32_t kMobileUid = 501; // 0x1f5 in the foreground updates below
constexpr char kDefaultTemp[] = "/private/var/tmp"; // 0xfffffff02786beec
constexpr char kPersonaPrefix[] = "PERSONA_ID_";   // 0xfffffff02786bf34

// 0xfffffff027d93158: {uid, home} pairs ending at uid -1.
constexpr std::pair<uint32_t, const char*> kRoleAccounts[] = {
    {0, "/private/var/root"}, {1, "/private/var/root"}, {24, "/private/var/networkd"},
    {25, "/private/var/wireless"}, {33, "/private/var/installd"}, {34, "/private/var/empty"},
    {35, "/private/var/empty"}, {64, "/private/var/empty"}, {65, "/private/var/empty"},
    {75, "/private/var/empty"}, {99, "/private/var/empty"}, {241, "/private/var/empty"},
    {245, "/private/var/db/astris"}, {249, "/private/var/db/ondemand"},
    {254, "/private/var/db/findmydevice"}, {257, "/private/var/db/datadetectors"},
    {258, "/private/var/empty"}, {263, "/private/var/db/analyticsd"}, {264, "/private/var/db/timed"},
    {267, "/private/var/db/gpsd"}, {268, "/private/var/db/nearbyd"}, {270, "/private/var/empty"},
    {271, "/private/var/db/diskimagesiod"}, {272, "/private/var/db/diagnostics"},
    {276, "/private/var/empty"}, {277, "/private/var/db/rmd"}, {278, "/private/var/db/fud"},
    {279, "/private/var/db/knowledgegraphd"}, {280, "/private/var/empty"}, {281, "/private/var/empty"},
    {282, "/private/var/empty"}, {288, "/private/var/empty"},
};

uint16_t load16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
uint32_t load32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

} // namespace

SandboxUserStates::SandboxUserStates() {
    // Each state is created and then added at the head of the list
    // (0xfffffff02a172058), so the last table entry comes first.
    for (const auto& [uid, home] : kRoleAccounts) {
        auto state = std::make_shared<State>();
        state->uid = uid;
        state->home = home;
        state->temp = kDefaultTemp;
        states_.insert(states_.begin(), std::move(state));
    }
    system_ = find(0);
}

std::shared_ptr<SandboxUserStates::State> SandboxUserStates::find(uint32_t uid) const {
    for (const auto& state : states_)
        if (state->uid == uid) return state;
    return nullptr;
}

void SandboxUserStates::set(Map& map, const std::string& key, const std::string& value) {
    for (auto& entry : map)
        if (entry.first == key) { entry.second = value; return; }
    map.emplace_back(key, value);
}

void SandboxUserStates::remove(Map& map, const std::string& key) {
    const auto it = std::find_if(map.begin(), map.end(), [&](const auto& entry) { return entry.first == key; });
    if (it != map.end()) map.erase(it);
}

std::string SandboxUserStates::key_for(const std::string& key, uint32_t persona) {
    // 0xfffffff02a1729d8: a persona other than -1 is looked up and, when it
    // is a system proxy persona (type 6), replaced by the first default
    // persona (type 5); -1 asks for that default directly, and -1 remains
    // when none exists. This kernel creates no personas (persona_alloc
    // stops as not implemented), so every lookup and search finds none and
    // the given id is kept. A nonzero id prefixes "PERSONA_ID_%u:".
    if (!persona) return key;
    return kPersonaPrefix + std::to_string(persona) + ":" + key;
}

int SandboxUserStates::apply(const uint8_t* base, size_t size) {
    size_t cursor = 0;
    int error = 0;
    // 0xfffffff02a179ab0: a kind 1 item; the next item must start before
    // the end of the buffer (ERANGE), so a terminating header is required.
    auto read_u32 = [&]() -> uint32_t {
        if (cursor + 8 > size) { error = kERANGE; return 0; }
        if (load16(base + cursor) != 1) { error = kEINVAL; return 0; }
        const uint32_t value = load32(base + cursor + 4);
        if (cursor + 8 >= size) { error = kERANGE; return 0; }
        cursor += 8;
        return value;
    };
    // 0xfffffff02a179b2c: a kind 2 item of a nonzero length whose last byte
    // is NUL; the data is padded to 8 bytes. The kext uses it as a C string.
    auto read_string = [&](std::string& out) -> bool {
        if (cursor + 8 > size) { error = kERANGE; return false; }
        if (load16(base + cursor) != 2) { error = kEINVAL; return false; }
        const uint64_t length = load32(base + cursor + 4);
        const uint64_t next = cursor + 8 + ((length + 7) & ~uint64_t(7));
        if (next >= size) { error = kERANGE; return false; }
        const size_t data = cursor + 8;
        cursor = size_t(next);
        if (!length || base[data + length - 1]) { error = kEINVAL; return false; }
        out = reinterpret_cast<const char*>(base + data);
        return true;
    };
    // 0xfffffff02a179de0: a key string, the tag of the item after it, and
    // that item's string.
    auto read_pair = [&](std::string& key, uint16_t& type, std::string& value) -> bool {
        if (!read_string(key)) return false;
        type = 0;
        if (cursor + 8 <= size && load16(base + cursor)) type = load16(base + cursor + 2);
        return read_string(value);
    };

    std::shared_ptr<State> current;
    bool created = false, have_home = false, have_temp = false;
    uint32_t uid = 0x7fffffff, pending_foreground = 0, persona = UINT32_MAX;
    std::string home, temp;
    while (!error && cursor + 8 <= size && load16(base + cursor)) {
        const uint16_t tag = load16(base + cursor + 2);
        // "ustate: no ustate setting item type=%d"
        if (tag >= 3 && tag <= 15 && !current) { error = kEINVAL; break; }
        std::string key, value;
        uint16_t type = 0;
        switch (tag) {
        case 0: { // uid: selects an existing state
            const uint32_t given = read_u32();
            if (error) break;
            // "attempt to set ustate for > 1 uids"
            if (current && current->uid != given) { error = kEINVAL; break; }
            uid = given;
            current = find(given);
            break;
        }
        case 1: { // foreground
            const uint32_t foreground = read_u32();
            if (error) break;
            if (!current) { pending_foreground = foreground; break; }
            if (foreground == 1) foreground_uid_ = current->uid;
            else if (foreground_uid_ == current->uid && foreground_uid_ != kMobileUid) foreground_uid_ = kMobileUid;
            break;
        }
        case 2: have_home = read_string(home); break;
        case 16: have_temp = read_string(temp); break;
        case 18: { // persona of the group container items that follow
            const uint32_t given = read_u32();
            if (!error) persona = given;
            break;
        }
        case 3: { // invalidation: the state leaves the list
            const uint32_t token = read_u32();
            if (error) break;
            if (token) { error = kEINVAL; break; } // "invalidation token is not zero"
            if (foreground_uid_ == current->uid && foreground_uid_ != kMobileUid) foreground_uid_ = kMobileUid;
            if (!created) {
                const auto it = std::find(states_.begin(), states_.end(), current);
                if (it != states_.end()) states_.erase(it);
            }
            current.reset();
            created = false;
            break;
        }
        case 4: // data container
            if (!read_pair(key, type, value)) break;
            if (type != 5) { error = kEINVAL; break; }
            set(current->data, key_for(key, 0), value);
            break;
        case 6:
            if (read_string(key)) remove(current->data, key_for(key, 0));
            break;
        case 7: // group container
            if (!read_pair(key, type, value)) break;
            if (type != 8) { error = kEINVAL; break; }
            set(current->group, key_for(key, persona), value);
            break;
        case 9:
            if (read_string(key)) remove(current->group, key_for(key, persona));
            break;
        case 10: // system container, only through the system state
            if (!read_pair(key, type, value)) break;
            if (type != 11 || current != system_) { error = kEINVAL; break; }
            set(system_containers_, key_for(key, 0), value);
            break;
        case 12:
            if (!read_string(key)) break;
            if (current != system_) { error = kEINVAL; break; }
            remove(system_containers_, key_for(key, 0));
            break;
        case 13: // system group container
            if (!read_pair(key, type, value)) break;
            if (type != 14 || current != system_) { error = kEINVAL; break; }
            set(system_group_containers_, key_for(key, 0), value);
            break;
        case 15:
            if (!read_string(key)) break;
            if (current != system_) { error = kEINVAL; break; }
            remove(system_group_containers_, key_for(key, 0));
            break;
        case 17: { // creation: a new state from the uid, home and temp items
            const uint32_t token = read_u32();
            if (error) break;
            if (token) { error = kEINVAL; break; }   // "creation token is not zero"
            if (current) { error = kEINVAL; break; } // "already have existing ustate"
            // Below uid 501 the temp directory defaults to /private/var/tmp.
            if (!have_home || (!have_temp && uid >= kMobileUid)) { error = kEINVAL; break; }
            current = std::make_shared<State>();
            current->uid = uid;
            current->home = home;
            current->temp = have_temp ? temp : kDefaultTemp;
            created = true;
            if (pending_foreground == 1) foreground_uid_ = uid;
            else if (foreground_uid_ == uid && foreground_uid_ != kMobileUid) foreground_uid_ = kMobileUid;
            break;
        }
        default: // the value tags 5, 8, 11 and 14 and anything past 18
            error = kEINVAL;
            break;
        }
    }
    // "ustate(%u): adding to manager": a state created by this call joins
    // the list only when every item was accepted.
    if (current && !error && created) states_.insert(states_.begin(), current);
    return error;
}

int SandboxUserStates::serialize_one(const State& state, std::vector<uint8_t>& out) const {
    // 0xfffffff02a179be0: the item replaces the terminating header, which
    // follows it again.
    auto emit = [&](uint16_t kind, uint16_t tag, uint32_t value, const char* data, uint32_t length) {
        out.resize(out.size() - 8);
        uint8_t header[8];
        std::memcpy(header, &kind, 2);
        std::memcpy(header + 2, &tag, 2);
        const uint32_t word = data ? length : value;
        std::memcpy(header + 4, &word, 4);
        out.insert(out.end(), header, header + 8);
        if (data) {
            out.insert(out.end(), data, data + length);
            out.resize(out.size() + ((8 - length % 8) % 8), 0);
        }
        out.resize(out.size() + 8, 0);
    };
    auto emit_string = [&](uint16_t tag, const std::string& text) {
        emit(2, tag, 0, text.c_str(), uint32_t(std::strlen(text.c_str()) + 1));
    };
    // 0xfffffff02a17259c: group items carry their persona in a tag 18 item
    // before the key, taken back out of a "PERSONA_ID_<n>:" key prefix.
    auto emit_map = [&](uint16_t key_tag, uint16_t value_tag, const Map& map) {
        const bool group = key_tag == 7 && value_tag == 8;
        for (const auto& [stored, value] : map) {
            std::string key = stored;
            if (group) {
                uint32_t persona = 0;
                if (!key.compare(0, sizeof kPersonaPrefix - 1, kPersonaPrefix)) {
                    const auto colon = key.find(':');
                    if (colon != std::string::npos) {
                        const std::string digits = key.substr(sizeof kPersonaPrefix - 1, colon - (sizeof kPersonaPrefix - 1));
                        persona = uint32_t(std::strtoull(digits.c_str(), nullptr, 0));
                        key = key.substr(colon + 1);
                    }
                }
                emit(1, 18, persona, nullptr, 0);
            }
            emit_string(key_tag, key);
            emit_string(value_tag, value);
        }
    };
    emit(1, 0, state.uid, nullptr, 0);
    emit(1, 1, state.uid == foreground_uid_ ? 1 : 0, nullptr, 0);
    emit_string(2, state.home);
    emit_string(16, state.temp);
    emit_map(4, 5, state.data);
    emit_map(7, 8, state.group);
    if (system_.get() == &state) {
        emit_map(10, 11, system_containers_);
        emit_map(13, 14, system_group_containers_);
    }
    return 0;
}

int SandboxUserStates::serialize(uint32_t uid, std::vector<uint8_t>& out) const {
    // 0xfffffff02a179880: an empty buffer is just the terminating header.
    out.assign(8, 0);
    if (states_.empty()) return kESRCH; // "ustate: no user state!"
    if (uid == UINT32_MAX) {
        for (const auto& state : states_)
            if (const int error = serialize_one(*state, out)) return error;
        return 0;
    }
    const auto state = find(uid);
    if (!state) return kESRCH; // "ustate(%u): no user state"
    return serialize_one(*state, out);
}

} // namespace ipa
