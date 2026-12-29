#include "device_tree.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <span>

#include "code_signature.h"

namespace ipa {
namespace {

// SHA-256 of the 21D61 D84AP (iPhone16,2) device tree: the LZFSE payload of
// usr/standalone/firmware/devicetree.img4 (IM4P dtre,
// EmbeddedDeviceTrees-8408.82.1), decompressed.
constexpr std::array<uint8_t, 32> kD84apDigest = {
    0x5d, 0xb2, 0x1f, 0xfa, 0x9d, 0x49, 0xa7, 0x0a, 0xbf, 0x09, 0x70, 0x6f, 0x12, 0xe1, 0xdd, 0x64,
    0xcf, 0x8e, 0xff, 0x17, 0xdf, 0x73, 0x71, 0x43, 0x1b, 0x5a, 0x21, 0xde, 0x28, 0x68, 0x92, 0x45};

// IORegistryEntry::init: gIORegistryLastID starts at kIORegistryIDReserved
// ((1 << 32) + 255); the registry root and planes take the first IDs. The
// numbers follow creation order but are not the device's.
constexpr uint64_t kFirstEntryId = (uint64_t(1) << 32) + 0x200;

struct Reader {
    std::span<const uint8_t> bytes;
    size_t at = 0;
    bool u32(uint32_t& out) {
        if (bytes.size() - at < 4) return false;
        std::memcpy(&out, bytes.data() + at, 4);
        at += 4;
        return true;
    }
};

// libkern strtouq(s, &end, 16) as matchPathLocation uses it.
uint64_t hex(const char*& s) {
    const char* p = s;
    while (*p == ' ' || *p == '\t') ++p;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && std::isxdigit(uint8_t(p[2]))) p += 2;
    uint64_t value = 0;
    const char* digits = p;
    for (; std::isxdigit(uint8_t(*p)); ++p) value = value * 16 + uint64_t(std::isdigit(uint8_t(*p)) ? *p - '0' : (*p | 0x20) - 'a' + 10);
    s = p == digits ? s : p;
    return value;
}

// IORegistryEntry::matchPathLocation.
const char* match_location(const DeviceTreeEntry& entry, const char* cmp) {
    if (!entry.location) return nullptr;
    const char* str = entry.location->c_str();
    char last_path = cmp[0], last_location = str[0];
    while (true) {
        uint64_t a = 0, b = 0;
        if (last_path) { a = hex(cmp); last_path = *cmp++; }
        if (last_location) { b = hex(str); last_location = *str++; }
        if (a != b) return nullptr;
        if (!last_path && !last_location) return cmp - 1;
        if (last_path != ',' && last_path != ':') last_path = 0;
        if (last_path && last_location && last_path != last_location) return nullptr;
    }
}

// IORegistryEntry::getChildFromComponent.
const DeviceTreeEntry* child_from_component(const DeviceTreeEntry& entry, const char*& path) {
    for (const auto& child : entry.children) {
        const char* cmp = path;
        if (*cmp != '@') {
            const auto& name = child->name;
            if (std::strncmp(name.c_str(), cmp, name.size())) continue;
            cmp += name.size();
            const char c = *cmp;
            if (c == 0 || c == '/' || c == ':') { path = cmp; return child.get(); }
            if (c != '@') continue;
        }
        ++cmp;
        if ((cmp = match_location(*child, cmp))) { path = cmp; return child.get(); }
    }
    return nullptr;
}

std::string c_string(const std::vector<uint8_t>& value) {
    const auto end = std::find(value.begin(), value.end(), uint8_t(0));
    return std::string(value.begin(), end);
}

}

const DeviceTreeEntry::Property* DeviceTreeEntry::property(std::string_view key) const {
    for (const auto& property : properties)
        if (property.key == key) return &property;
    return nullptr;
}

std::shared_ptr<const DeviceTree> DeviceTree::load(const std::filesystem::path& file, std::string& error) {
    std::ifstream in(file, std::ios::binary);
    if (!in) { error = "cannot read the device tree"; return {}; }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!matches_sha256(bytes, kD84apDigest)) {
        error = "the device tree is not the decompressed 21D61 D84AP devicetree.img4 payload";
        return {};
    }
    auto tree = std::make_shared<DeviceTree>();
    Reader reader{bytes};
    uint64_t next_id = kFirstEntryId;
    bool interrupt_map = false;
    // SecureDTIterateEntries walks depth first, parents before children;
    // MakeReferenceTable turns each node into an entry.
    auto node = [&](auto& self, DeviceTreeEntry* parent) -> std::unique_ptr<DeviceTreeEntry> {
        uint32_t property_count = 0, child_count = 0;
        if (!reader.u32(property_count) || !reader.u32(child_count)) return {};
        auto entry = std::make_unique<DeviceTreeEntry>();
        entry->parent = parent;
        entry->id = next_id++;
        bool has_unit = false;
        for (uint32_t i = 0; i < property_count; ++i) {
            if (bytes.size() - reader.at < 36) return {};
            const char* raw = reinterpret_cast<const char*>(bytes.data() + reader.at);
            std::string key(raw, strnlen(raw, 32));
            reader.at += 32;
            uint32_t length = 0;
            reader.u32(length);
            const bool from_template = length & 0x80000000u;
            length &= 0x7fffffffu;
            if (bytes.size() - reader.at < length) return {};
            std::vector<uint8_t> value(bytes.begin() + reader.at, bytes.begin() + reader.at + length);
            reader.at += (size_t(length) + 3) & ~size_t(3);
            if (reader.at > bytes.size()) return {};
            if (from_template) { ++tree->template_properties; continue; }
            if (key == "name") entry->name = entry->global_name = c_string(value);
            if (key == "AAPL,unit-string") {
                // Not NUL terminated; at most 31 bytes; removed from the table.
                entry->location = std::string(value.begin(), value.begin() + std::min<size_t>(value.size(), 31));
                has_unit = true;
                continue;
            }
            if (key == "reg" && !has_unit && value.size() >= 4) {
                uint32_t reg = 0;
                std::memcpy(&reg, value.data(), 4);
                char location[32];
                std::snprintf(location, sizeof location, "%X", reg);
                entry->location = location;
            }
            if (key == "interrupt-parent") interrupt_map = true;
            entry->properties.push_back({std::move(key), std::move(value)});
        }
        // IODeviceTreeAlloc marks these always-on-capable nodes.
        if (entry->name == "sep" || entry->name == "aop" || entry->name == "disp0")
            entry->properties.push_back({"aot-power", {1, 0, 0, 0}});
        for (uint32_t i = 0; i < child_count; ++i) {
            auto child = self(self, entry.get());
            if (!child) return {};
            entry->children.push_back(std::move(child));
        }
        return entry;
    };
    tree->root_ = node(node, nullptr);
    if (!tree->root_ || reader.at != bytes.size()) {
        error = "the device tree is malformed";
        return {};
    }
    // What this device does not have: no assistantd runs here, so neither Siri nor dictation. A phone without them has
    // a tree without these (MobileGestalt "assistant", "dictation"). With them the first keyboard asks for the missing
    // service again after every refusal, for a minute.
    for (auto& child : tree->root_->children)
        if (child->name == "product")
            std::erase_if(child->properties, [](const auto& property) {
                return property.key == "assistant" || property.key == "dictation" || property.key == "offline-dictation";
            });
    auto& root = *tree->root_;
    // "make root name first compatible entry": the plane keeps the old name.
    if (const auto* compatible = root.property("compatible")) root.global_name = c_string(compatible->value);
    if (interrupt_map) {
        // IODTMapInterruptsSharing found an interrupt-parent: the root gets
        // IONWInterrupts = the symbol of the same name.
        const std::string_view symbol = "IONWInterrupts";
        root.properties.push_back({std::string(symbol), std::vector<uint8_t>(symbol.begin(), symbol.end()), true});
    }
    return tree;
}

const DeviceTreeEntry* DeviceTree::from_path(std::string_view text) const {
    // IORegistryEntry::fromPath: an alias first (dealiasPath reads the
    // /aliases entry), then one component per '/', no residual path.
    const std::string storage(text);
    const char* path = storage.c_str();
    const DeviceTreeEntry* where = nullptr;
    if (path[0] != '/') {
        const char* end = path;
        while (*end && *end != '/' && *end != ':') ++end;
        if (end - path < 32 /* kIOMaxPlaneName */) {
            const auto* aliases = from_path("/aliases");
            const auto* alias = aliases ? aliases->property(std::string(path, end)) : nullptr;
            if (alias && !alias->value.empty()) {
                where = from_path(c_string(alias->value));
                if (where) path = end;
            }
        }
    }
    const DeviceTreeEntry* from = nullptr;
    const DeviceTreeEntry* next = nullptr;
    do {
        if (!where) {
            if (*path++ != '/') return nullptr;
            from = where = root_.get();
        } else {
            const char c = *path++;
            if (c != '/') {
                if (c && c != ':') where = nullptr;
                break;
            }
        }
        next = child_from_component(*where, path);
        if (next) where = next;
    } while (next);
    if (!where) return nullptr;
    if (where != from) --path;
    return path[0] ? nullptr : where;
}

}
