#include "launchd_domain.h"
#include "cf_plist.h"
#include "guest_process.h"
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <set>

namespace ipa {
namespace {
// 21D61 libxpc version 5. Dictionary payload lengths include the count.
// A child reader is limited to its declared payload, including alignment.
struct Reader {
    std::span<const uint8_t> bytes;
    template<typename T> bool number(T& value) {
        if (bytes.size() < sizeof value) return false;
        std::memcpy(&value, bytes.data(), sizeof value);
        bytes = bytes.subspan(sizeof value);
        return true;
    }
    bool string(std::string& out, bool length_prefixed) {
        uint32_t length = 0;
        if (length_prefixed && !number(length)) return false;
        auto end = std::find(bytes.begin(), bytes.end(), uint8_t{0});
        if (end == bytes.end()) return false;
        const size_t size = size_t(end - bytes.begin()) + 1;
        const size_t padded = (size + 3) & ~size_t(3);
        if (padded > bytes.size() || (length_prefixed && length != size)) return false;
        out.assign(reinterpret_cast<const char*>(bytes.data()), size - 1);
        bytes = bytes.subspan(padded);
        return true;
    }
    template<class Field> bool dictionary(Field field) {
        uint32_t size, count;
        if (!number(size) || size > bytes.size()) return false;
        Reader child{bytes.first(size)};
        bytes = bytes.subspan(size);
        if (!child.number(count)) return false;
        for (uint32_t i = 0; i < count; ++i) {
            std::string key;
            uint32_t type;
            if (!child.string(key, false) || !child.number(type) || !field(key, type, child)) return false;
        }
        return child.bytes.empty();
    }
    bool inline_object(uint32_t type, unsigned depth, std::string& error) {
        if (depth > 64) { error = "XPC bootstrap nesting depth"; return false; }
        size_t size = 0;
        switch (type) {
        case 0x1000: return true; // libxpc _xpc_null_serialize
        case 0x2000: size = 4; break;
        // Signed/unsigned integers and doubles use one word. Date objects
        // do too (_xpc_date_serialize 21D61 0x1f1f38c54..38c88).
        case 0x3000: case 0x4000: case 0x5000: case 0x7000: size = 8; break;
        case 0xa000: size = 16; break;
        case 0x9000: { std::string value; return string(value, true); }
        case 0x8000: {
            // 21D61 _xpc_data_serialize 0x1f1f38080: >16 KiB uses an
            // external descriptor. Such an object needs Mach right handling.
            uint32_t length;
            if (!number(length)) return false;
            if (length > 16384) { error = "XPC bootstrap out-of-line data"; return false; }
            size = (size_t(length)+3) & ~size_t(3);
            break;
        }
        case 0xf000:
            return dictionary([&](const std::string& key, uint32_t tag, Reader& child) {
                if (child.inline_object(tag,depth+1,error)) return true;
                error += " at " + key;
                return false;
            });
        case 0xe000: {
            // 21D61 _xpc_array_serialize 0x1f1f2dd9c uses the same
            // size/count envelope as a dictionary, without element names.
            uint32_t length, count;
            if (!number(length) || length > bytes.size()) return false;
            Reader child{bytes.first(length)};
            bytes = bytes.subspan(length);
            if (!child.number(count)) return false;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t tag;
                if (!child.number(tag) || !child.inline_object(tag,depth+1,error)) return false;
            }
            return child.bytes.empty();
        }
        default: error = "XPC bootstrap object type " + std::to_string(type); return false;
        }
        if (size > bytes.size()) return false;
        bytes = bytes.subspan(size);
        return true;
    }
};
}

std::optional<LaunchdBootstrapRequest> LaunchdBootstrapRequest::decode(std::span<const uint8_t> bytes, std::string& error) {
    Reader wire{bytes};
    LaunchdBootstrapRequest result;
    std::set<std::string> keys;
    if (!wire.dictionary([&](const std::string& key, uint32_t tag, Reader& item) {
        if (!keys.insert(key).second) return false;
        if (key == "type") return tag == 0x4000 && item.number(result.type);
        if (key == "handle") return tag == 0x4000 && item.number(result.handle);
        if (key == "name") return tag == 0x9000 && item.string(result.name,true);
        if (key == "self" && tag == 0x2000) {
            uint32_t value;
            if (!item.number(value) || value > 1) return false;
            result.self = value;
            return true;
        }
        if (key == "bootstrap") {
            // xpc_dictionary_get_value accepts any object, not just a
            // dictionary. Preserve the type as well as its exact payload.
            auto before = item.bytes;
            if (!item.inline_object(tag,0,error)) return false;
            const auto size = before.size() - item.bytes.size();
            result.bootstrap.resize(4+size);
            std::memcpy(result.bootstrap.data(),&tag,4);
            std::memcpy(result.bootstrap.data()+4,before.data(),size);
            return true;
        }
        error = "XPC bootstrap request field " + key;
        return false;
    }) || !wire.bytes.empty() || (!result.self && (!keys.contains("type") || !keys.contains("handle")))) {
        if (error.empty()) error = "invalid XPC bootstrap dictionary";
        return {};
    }
    return result;
}

void LaunchdBootstrapRequest::trace(const char* operation, uint32_t pid, uint32_t creator,
                                    const std::string& name, const std::vector<uint8_t>* saved,
                                    int error, bool exiting) {
    static const bool enabled = [] {
        const char* value = std::getenv("IPA_TRACE_LAUNCH_BOOTSTRAP");
        return value && !std::strcmp(value,"1");
    }();
    if (!enabled) return;
    // No environment strings or arbitrary application data in the trace.
    uint32_t type = 0, environment = 0, count = 0;
    bool valid = true;
    if (saved && !saved->empty()) {
        Reader reader{*saved};
        std::string issue;
        valid = reader.number(type);
        if (valid && type==0xf000)
            valid = reader.dictionary([&](const auto& key, uint32_t tag, Reader& item) {
                ++count;
                if (key=="ContainerEnvironmentVariables") environment=tag;
                return item.inline_object(tag,1,issue);
            }) && reader.bytes.empty();
    }
    std::fprintf(stderr,"[launch-bootstrap] op=%s pid=%u creator=%u service=%s bytes=%zu type=%x fields=%u environment=%x valid=%d error=%d exiting=%d\n",
                 operation,pid,creator,name.c_str(),saved ? saved->size() : 0,type,count,environment,valid,error,exiting);
}

std::optional<LaunchdProcessDomain> LaunchdProcessDomain::decode(std::span<const uint8_t> dictionary, bool initialization) {
    Reader wire{dictionary};
    LaunchdProcessDomain result;
    std::set<std::string> fields;
    // 21D61 launchd 0x100032874..0x100032944 retains the paths dictionary,
    // copies origin and imports the string environment into the process domain.
    auto field = [&](const std::string& key, uint32_t type, Reader& reader) {
        if (!fields.insert(key).second) return false;
        if (key == "type") return type == 0x4000 && reader.number(result.type);
        if (key == "handle") return type == 0x4000 && reader.number(result.handle);
        if (key == "origin") return type == 0x9000 && reader.string(result.origin, true);
        if (key == "paths" && type == 0xf000) {
            result.has_paths = true;
            return reader.dictionary([&](const auto& path, uint32_t tag, Reader& item) {
                uint64_t flags;
                return tag == 0x4000 && item.number(flags) && result.paths.emplace(path, flags).second;
            });
        }
        if (key == "environment" && type == 0xf000)
            return reader.dictionary([&](const auto& name, uint32_t tag, Reader& item) {
                std::string value;
                return tag == 0x9000 && item.string(value, true) && result.environment.emplace(name, std::move(value)).second;
            });
        return false;
    };
    if (!wire.dictionary(field) || !wire.bytes.empty() || !fields.contains("handle") || !fields.contains("type") ||
        (initialization && (!result.has_paths || !fields.contains("environment")))) return {};
    return result;
}
// 21D61 launchd 0x100046fe0..47078: nonzero IDs select a subsystem by
// hundreds (groups 0, 5 and 6 excluded by 0x61). ID zero uses the low
// words of xpc_dictionary_get_uint64 (libxpc 0x1f1f3c598) instead.
bool launchd_rejects_route(uint32_t routine, std::span<const uint8_t> dictionary) {
    if (routine && routine <= 1099 && !(0x61u & (1u << (routine / 100)))) return false;
    Reader wire{dictionary};
    std::set<std::string> fields;
    std::string error;
    uint64_t subsystem = 0, operation = 0;
    if (!wire.dictionary([&](const std::string& key, uint32_t type, Reader& item) {
        if (!fields.insert(key).second) return false;
        if (type == 0x4000 && key == "subsystem") return item.number(subsystem);
        if (type == 0x4000 && key == "routine") return item.number(operation);
        return item.inline_object(type, 0, error);
    }) || !wire.bytes.empty()) return false;
    return routine || !uint32_t(subsystem) || int32_t(subsystem) > 11 || !uint32_t(operation);
}

std::optional<LaunchdSignalRequest> LaunchdSignalRequest::decode(std::span<const uint8_t> bytes, std::string& error) {
    Reader wire{bytes};
    LaunchdSignalRequest result;
    std::set<std::string> fields;
    auto field = [&](const std::string& key, uint32_t type, Reader& reader) {
        if (!fields.insert(key).second) return false;
        if (key == "type" && type == 0x4000) return reader.number(result.type);
        if (key == "handle" && type == 0x4000) return reader.number(result.handle);
        if (key == "name" && type == 0x9000) {
            result.has_name = true;
            return reader.string(result.name, true);
        }
        if (key == "signal" && type == 0x3000) return reader.number(result.signal);
        // XPC getters return zero/null for absent or differently typed fields.
        // Preserve that behaviour while validating the complete wire object.
        return reader.inline_object(type, 0, error);
    };
    if (!wire.dictionary(field) || !wire.bytes.empty()) {
        if (error.empty()) error = "invalid service signal dictionary";
        return {};
    }
    return result;
}
std::optional<LaunchdSwapRequest> LaunchdSwapRequest::decode(std::span<const uint8_t> bytes, std::string& error) {
    Reader wire{bytes};
    LaunchdSwapRequest result;
    std::set<std::string> fields;
    auto field = [&](const std::string& key, uint32_t type, Reader& reader) {
        if (!fields.insert(key).second) return false;
        if (key == "outgsk" && type == 0x4000) return reader.number(result.outgsk);
        if (key == "ingsk" && type == 0x4000) return reader.number(result.ingsk);
        if (key == "in") result.has_in = true;
        return reader.inline_object(type, 0, error);
    };
    if (!wire.dictionary(field) || !wire.bytes.empty()) {
        if (error.empty()) error = "invalid vproc swap dictionary";
        return {};
    }
    return result;
}std::optional<LaunchdEventRequest> LaunchdEventRequest::decode(std::span<const uint8_t> bytes, std::string& error) {
    Reader wire{bytes};
    LaunchdEventRequest result;
    std::set<std::string> fields;
    auto field = [&](const std::string& key, uint32_t type, Reader& reader) {
        if (!fields.insert(key).second) return false;
        if (key == "stream" && type == 0x9000) return result.has_stream = true, reader.string(result.stream, true);
        if (key == "token" && type == 0x4000) return reader.number(result.token);
        if (key == "name" && type == 0x9000) return result.has_name = true, reader.string(result.name, true);
        if (key == "descriptor") {
            result.descriptor_type = type;
            const auto start = reader.bytes.data() - sizeof(type);
            if (!reader.inline_object(type, 0, error)) return false;
            result.descriptor.assign(start, reader.bytes.data());
            return true;
        }
        // Other fields (flags) and other types read as absent, as the
        // xpc_dictionary getters return; the wire object is still validated.
        return reader.inline_object(type, 0, error);
    };
    if (!wire.dictionary(field) || !wire.bytes.empty()) {
        if (error.empty()) error = "invalid launchd event dictionary";
        return {};
    }
    return result;
}
std::string discover_launchd_services(Process& process, const LaunchdSearchPaths& paths, std::optional<LaunchdLibraryTree>& tree,
                                     std::map<std::string, LaunchdServiceBundle>& local,
                                     std::map<std::string, LaunchdServiceBundle>& system, std::map<std::string, int64_t>& errors) {
    if (!tree) {
        const auto& root = process.rootfs;
        auto file = root ? root->find("/System/Library/xpc/launchd.plist") : std::nullopt;
        if (!file || file->type != RootVolume::Type::File) return "unavailable launchd library tree";
        tree = read_launchd_library_tree({root->data(*file), size_t(file->size)});
        if (!tree) return "invalid launchd library tree";
    }
    std::map<std::string, LaunchdServiceBundle> discovered;
    for (const auto& [path, flags] : paths) {
        if (flags != 2) return "bundle search flags " + std::to_string(flags) + " for " + path;
        auto it = tree->find(path);
        if (it == tree->end()) {
            // Sealed-volume lookup, 21D61 launchd 0x100019464:
            // xpc_bundle_populate receives the entry for this image.
            // The resolver reports 148 when the cache has no entry.
            if (path.starts_with("/System/Library/")) {
                errors.emplace(path, 148);
                continue;
            }
            const auto& app = process.files.bundle_root;
            if (!app.empty() && path.starts_with(app + "/") && process.bundle) {
                const auto member = path.substr(app.size() + 1);
                const auto slash = member.rfind('/');
                const auto services = slash == std::string::npos ? "XPCServices" : member.substr(0, slash + 1) + "XPCServices";
                if (process.bundle->exists(member) && !process.bundle->has_directory(services)) continue;
            }
            return "bundle discovery outside the sealed library tree for " + path;
        }
        for (const auto& service : it->second) {
            auto [other, added] = discovered.emplace(service.identifier, service);
            if (!added && other->second.executable != service.executable)
                return "conflicting bundled service " + service.identifier;
            const auto& services = service.system ? system : local;
            auto existing = services.find(service.identifier);
            if (existing != services.end() && existing->second.executable != service.executable)
                return "bundled service replacement " + service.identifier;
        }
    }
    if (process.opts.trace_kernel)
        std::fprintf(stderr, "[bootstrap] discovered %zu services in %zu paths, %zu errors\n",
                     discovered.size(), paths.size(), errors.size());
    // 21D61 launchd 0x10000dd38..dd94 selects the System target domain
    // by ServiceType. Every registering process refers to the same system job.
    for (auto& [name, service] : discovered)
        (service.system ? system : local).try_emplace(name, std::move(service));
    return {};
}

namespace {

std::optional<CfValue> read_root_plist(const Process& process, const std::string& path, std::string& error) {
    const auto& root = process.rootfs;
    auto file = root ? root->find(path) : std::nullopt;
    if (!file || file->type != RootVolume::Type::File) return std::nullopt;
    CfValue value;
    if (!decode_plist(root->data(*file), size_t(file->size), value, error)) {
        error = path + ": " + error;
        return std::nullopt;
    }
    return value;
}

// FeatureFlags/Domain/<domain>.plist, as 21D61 libsystem_featureflags
// _os_feature_enabled_SLOWPATH reads it (0x1cf57af14..0x1cf57af98): an entry
// with only Enabled takes that boolean; one with only DevelopmentPhase is
// enabled when the phase is "FeatureComplete"; with both, or neither, or a
// feature the domain does not list, it is disabled. DisclosureRequired
// entries depend on the disclosures accepted on the device (0x1cf57aec4) and
// are reported. The only override in /private/var/preferences/FeatureFlags is
// Sharing/remote_share_sheet (device_settings.cpp), which no launchd.plist of
// 21D61 names, so the sealed definitions decide.
bool feature_enabled(const Process& process, const std::string& feature, std::string& error) {
    const auto slash = feature.find('/');
    if (slash == std::string::npos || !slash || slash + 1 == feature.size()) {
        error = "feature flag name " + feature;
        return false;
    }
    const auto domain = read_root_plist(process, "/System/Library/FeatureFlags/Domain/" + feature.substr(0, slash) + ".plist", error);
    if (!domain) return false;
    const auto* entry = domain->find(feature.substr(slash + 1));
    if (!entry || entry->type != CfValue::Type::Dictionary) return false;
    if (entry->find("DisclosureRequired")) {
        error = "feature flag " + feature + " requires a disclosure";
        return false;
    }
    const auto* enabled = entry->find("Enabled");
    const auto* phase = entry->find("DevelopmentPhase");
    if (enabled && phase) return false;
    if (enabled) return enabled->type == CfValue::Type::Bool && enabled->boolean;
    return phase && phase->type == CfValue::Type::String && phase->string == "FeatureComplete";
}

// A launchd.plist value may be conditional: {#IfFeatureFlagEnabled or
// #IfFeatureFlagDisabled = "Domain/Feature", #Then = value, #Else = value}.
// Returns the value that applies on this device, null for an absent #Else,
// or sets error for a dictionary of another shape.
const CfValue* resolve(const Process& process, const CfValue& value, std::string& error) {
    if (value.type != CfValue::Type::Dictionary || value.entries.empty() ||
        !value.entries.front().first.string.starts_with("#")) return &value;
    const CfValue* condition = nullptr;
    bool when_enabled = false;
    for (const auto& [key, item] : value.entries) {
        if (key.string == "#IfFeatureFlagEnabled" || key.string == "#IfFeatureFlagDisabled") {
            if (condition || item.type != CfValue::Type::String) { error = "launchd condition"; return nullptr; }
            condition = &item;
            when_enabled = key.string == "#IfFeatureFlagEnabled";
        } else if (key.string != "#Then" && key.string != "#Else") {
            error = "launchd condition key " + key.string;
            return nullptr;
        }
    }
    if (!condition) { error = "launchd condition without a feature"; return nullptr; }
    const bool holds = feature_enabled(process, condition->string, error) == when_enabled;
    if (!error.empty()) return nullptr;
    const auto* branch = value.find(holds ? "#Then" : "#Else");
    return branch ? resolve(process, *branch, error) : nullptr;
}

// A plist value as launchd's xpc_create_from_plist gives it, serialized as an
// inline version-5 XPC object: bool 0x2000, int64 0x3000, data 0x8000,
// string 0x9000, array 0xe000, dictionary 0xf000. Conditions are resolved; a
// conditional entry without a value for this device is left out.
bool encode_xpc(const Process& process, const CfValue& value, std::vector<uint8_t>& out, std::string& error) {
    auto word = [&](uint32_t v) {
        const auto at = out.size();
        out.resize(at + 4);
        std::memcpy(out.data() + at, &v, 4);
    };
    auto padded = [&](const void* bytes, size_t size, bool terminated) {
        const size_t total = size + (terminated ? 1 : 0);
        const auto at = out.size();
        out.resize(at + ((total + 3) & ~size_t(3)), 0);
        std::memcpy(out.data() + at, bytes, size);
    };
    switch (value.type) {
    case CfValue::Type::Bool: word(0x2000); word(value.boolean ? 1 : 0); return true;
    case CfValue::Type::Real:
        // 21D61 libxpc 0x1f1f3ea24..58: inline double, no alignment gap.
        word(0x5000);
        padded(&value.real, sizeof value.real, false);
        return true;
    case CfValue::Type::Integer:
        word(0x3000);
        out.resize(out.size() + 8);
        std::memcpy(out.data() + out.size() - 8, &value.integer, 8);
        return true;
    case CfValue::Type::Data: word(0x8000); word(uint32_t(value.data.size())); padded(value.data.data(), value.data.size(), false); return true;
    case CfValue::Type::String: word(0x9000); word(uint32_t(value.string.size() + 1)); padded(value.string.data(), value.string.size(), true); return true;
    case CfValue::Type::Array:
    case CfValue::Type::Dictionary: {
        const bool dictionary = value.type == CfValue::Type::Dictionary;
        word(dictionary ? 0xf000 : 0xe000);
        const auto length_at = out.size();
        word(0);
        word(0);
        uint32_t count = 0;
        const size_t items = dictionary ? value.entries.size() : value.items.size();
        for (size_t i = 0; i < items; ++i) {
            const CfValue& raw = dictionary ? value.entries[i].second : value.items[i];
            const CfValue* item = resolve(process, raw, error);
            if (!error.empty()) return false;
            if (!item) {
                if (!dictionary) { error = "conditional array item without a value"; return false; }
                continue;
            }
            if (dictionary) padded(value.entries[i].first.string.data(), value.entries[i].first.string.size(), true);
            if (!encode_xpc(process, *item, out, error)) return false;
            ++count;
        }
        const uint32_t length = uint32_t(out.size() - length_at - 4);
        std::memcpy(out.data() + length_at, &length, 4);
        std::memcpy(out.data() + length_at + 4, &count, 4);
        return true;
    }
    default:
        error = "plist value " + value.describe();
        return false;
    }
}

} // namespace

static std::string jetsam_properties(const Process& process) {
    const std::string& model = process.opts.display.hardware_model;
    return "/System/Library/LaunchDaemons/com.apple.jetsamproperties." +
           (model.size() > 2 && model.ends_with("AP") ? model.substr(0, model.size() - 2) : "D84") + ".plist";
}

std::optional<bool> service_nano_zone(const Process& process, const std::string& identifier) {
    std::string error;
    const auto plist = read_root_plist(process, jetsam_properties(process), error);
    const CfValue* at = plist ? &*plist : nullptr;
    for (const char* key : {"Version4", "XPCService", "Default", identifier.c_str(), "MallocNanoZone"})
        if (at) at = at->type == CfValue::Type::Dictionary ? at->find(key) : nullptr;
    if (!at || at->type != CfValue::Type::Bool) return {};
    return at->boolean;
}

std::string read_launchd_boot_task(const Process& process, const std::string& name, LaunchdBootTask& task) {
    // 21D61 launchd keeps its configuration as an XML plist in the
    // __TEXT,__config section (vm 0x10006c513, 0x22d4 bytes), the same one
    // 0x10004972c reads SIGTERMTimeout from. Its "Boot" dictionary defines
    // the boot tasks; their order is fixed in code (0x1000434fc..0x1000437b8:
    // ... darwinos-boot-task, keybag, usermanagerd, dirs_cleaner ...).
    const auto& root = process.rootfs;
    auto file = root ? root->find("/sbin/launchd") : std::nullopt;
    if (!file || file->type != RootVolume::Type::File) return "unavailable /sbin/launchd";
    const uint8_t* image = root->data(*file);
    const size_t size = size_t(file->size);
    auto u32 = [&](size_t at) { uint32_t v = 0; std::memcpy(&v, image + at, 4); return v; };
    auto u64 = [&](size_t at) { uint64_t v = 0; std::memcpy(&v, image + at, 8); return v; };
    if (size < 32 || u32(0) != 0xfeedfacfu) return "/sbin/launchd is not a 64-bit Mach-O";
    std::span<const uint8_t> config;
    size_t at = 32;
    for (uint32_t i = 0, count = u32(16); i < count && config.empty(); ++i) {
        if (at + 8 > size) return "/sbin/launchd load commands";
        const uint32_t command = u32(at), length = u32(at + 4);
        if (length < 8 || at + length > size) return "/sbin/launchd load commands";
        if (command == 0x19 /* LC_SEGMENT_64 */ && length >= 72 && std::strncmp(reinterpret_cast<const char*>(image + at + 8), "__TEXT", 16) == 0) {
            const uint32_t sections = u32(at + 64);
            if (72 + uint64_t(sections) * 80 > length) return "/sbin/launchd __TEXT sections";
            for (uint32_t s = 0; s < sections; ++s) {
                const size_t section = at + 72 + size_t(s) * 80;
                if (std::strncmp(reinterpret_cast<const char*>(image + section), "__config", 16) != 0) continue;
                const uint64_t bytes = u64(section + 40), offset = u32(section + 48);
                if (offset + bytes > size) return "/sbin/launchd __config bounds";
                config = std::span(image + offset, size_t(bytes));
                break;
            }
        }
        at += length;
    }
    if (config.empty()) return "/sbin/launchd without __TEXT,__config";
    CfValue plist;
    std::string error;
    if (!decode_plist(config.data(), config.size(), plist, error)) return "/sbin/launchd __config: " + error;
    const auto* boot = plist.find("Boot");
    if (!boot || boot->type != CfValue::Type::Dictionary) return "/sbin/launchd __config without Boot";
    const auto* entry = boot->find(name);
    if (!entry || entry->type != CfValue::Type::Dictionary) return "launchd boot task " + name + " is not defined";
    task = {};
    task.name = name;
    for (const auto& [key, value] : entry->entries) {
        const auto& field = key.string;
        if (field == "Program" && value.type == CfValue::Type::String) {
            task.program = value.string;
        } else if (field == "ProgramArguments" && value.type == CfValue::Type::Array && !value.items.empty()) {
            std::vector<std::string> arguments;
            for (const auto& item : value.items) {
                if (item.type != CfValue::Type::String) return "launchd boot task " + name + " argument";
                arguments.push_back(item.string);
            }
            // As for jobs: Program when present, else ProgramArguments[0].
            // argv[0] of the task is the program path here.
            if (task.program.empty()) task.program = arguments.front();
            task.arguments.assign(arguments.begin() + 1, arguments.end());
        } else if ((field == "AllowCrash" || field == "RequireSuccess" || field == "RequireRun" ||
                    field == "PerformAfterUserspaceReboot") && value.type == CfValue::Type::Bool) {
            // RequireRun: the boot fails if the program is missing.
            // PerformAfterUserspaceReboot: also on a userspace reboot; this
            // device performs a full boot each time.
            if (field == "AllowCrash") task.allow_crash = value.boolean;
            if (field == "RequireSuccess") task.require_success = value.boolean;
        } else {
            return "launchd boot task " + name + " key " + field;
        }
    }
    if (task.program.empty()) return "launchd boot task " + name + " without a program";
    return {};
}

namespace {
// 21D61 /sbin/launchd 0x10000d750..774, d8a8..d9e8, e434..e574.
// This is the Daemon category, including ordinary jobs with POSIXSpawnType
// App. XPC services, DriverKit, Angel and UIKit submission have other tables.
struct DaemonPolicy {
    using Settings = std::map<std::string_view, const CfValue*, std::less<>>;
    std::optional<CfValue> plist;
    Settings defaults, overrides;

    std::string load(const Process& process) {
        std::string model = process.opts.display.hardware_model;
        if (model.empty()) model = "D84AP"; // the same default as HW_MODEL
        if (!model.ends_with("AP") || model.size() <= 2 ||
            model.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos)
            return "launchd jetsamproperties unsupported hardware model " + model;
        model.resize(model.size() - 2);
        const std::string path = "/System/Library/LaunchDaemons/com.apple.jetsamproperties." + model + ".plist";
        std::string error;
        plist = read_root_plist(process, path, error);
        if (!plist) return error; // no target-specific table on this volume
        const auto* version = plist->find("Version4");
        const auto* group = version ? version->find("Daemon") : nullptr;
        if (!group || group->type != CfValue::Type::Dictionary) return path + " missing Version4.Daemon";
        for (auto key : {"Default", "Override"}) {
            const auto* table = group->find(key);
            if (!table) continue;
            if (table->type != CfValue::Type::Dictionary) return path + " invalid " + key;
            auto& target = key == std::string_view("Default") ? defaults : overrides;
            for (const auto& [label, settings] : table->entries) {
                if (settings.type != CfValue::Type::Dictionary) return path + " invalid " + key + "." + label.string;
                target.emplace(label.string, &settings);
            }
        }
        return {};
    }

    std::string apply(const CfValue& job, LaunchdDaemon& daemon,
                      std::optional<bool>& transactions, std::optional<bool>& pressure) const {
        if (!plist) return {};
        const auto& label = daemon.label;
        if (job.find("__Angel") || label.starts_with("UIKitApplication:") ||
            label.starts_with("AlternateSystemApplication:") || job.find("_JetsamPropertiesIdentifier"))
            return "launchd non-daemon policy category";
        const auto* type = job.find("POSIXSpawnType");
        if (!type) type = job.find("ProcessType");
        if (type && type->string == "Driver") return "launchd driver policy category";
        daemon.nano_allocator = type && type->string == "App";
        // 0x10000db18..dc68, keys at 0x1000737e0. Each key is resolved
        // independently. Only top-level job values enter the middle slot.
        auto get = [](const Settings& table, std::string_view name) -> const CfValue* {
            auto it = table.find(name);
            return it == table.end() ? nullptr : it->second;
        };
        const CfValue* layers[]{get(overrides, label), get(overrides, "Global"),
                                get(defaults, label), get(defaults, "Global")};
        auto flag = [&](const char* key, std::optional<bool>& value) {
            for (unsigned i = 0; i < 4; ++i) {
                if (i == 2 && value.has_value()) break;
                if (layers[i]) if (auto* setting = layers[i]->find(key)) {
                    if (setting->type != CfValue::Type::Bool) return false;
                    value = setting->boolean;
                    break;
                }
            }
            return true;
        };
        if (!flag("EnableTransactions", transactions) || !flag("EnablePressuredExit", pressure))
            return "launchd jetsamproperties transaction flags";
        // 0x10000e180: this one becomes a variable of the environment, which libmalloc takes before the spawn attribute.
        std::optional<bool> nano;
        if (!flag("MallocNanoZone", nano)) return "launchd jetsamproperties MallocNanoZone";
        if (nano) daemon.environment.emplace_back("MallocNanoZone", *nano ? "1" : "0");
        auto number = [&](const char* key) -> int32_t {
            for (const auto* layer : {layers[0], layers[1], &job, layers[2], layers[3]}) {
                if (!layer) continue;
                const auto* setting = layer->find(key);
                if (!setting) continue;
                if (setting->type != CfValue::Type::Integer || setting->integer < 0 ||
                    setting->integer > INT32_MAX) return -2;
                return int32_t(setting->integer);
            }
            return -1;
        };
        // 0x10000d140..d170, df14..e01c: between two positive limits
        // keep the smaller one (soft wins a tie). e31c..e380 records
        // the slots, hard bits 4/8 and the priority. 3984..39b4 copies
        // them to the spawn request. Only positive slot pairs are used here.
        auto limit = [&](const char* soft, const char* hard) -> LaunchdMemoryLimits::Slot {
            const int32_t a = number(soft), b = number(hard);
            if (a == -2 || b == -2 || a == 0 || b == 0) return {-2, false};
            if (b > 0 && (a < 0 || b < a)) return {b, true};
            return {a, false};
        };
        LaunchdMemoryLimits result{number("JetsamPriority"),
            limit("ActiveSoftMemoryLimit", "ActiveHardMemoryLimit"),
            limit("InactiveSoftMemoryLimit", "InactiveHardMemoryLimit")};
        if (result.priority < 0 || result.priority > 210 || result.active.mb <= 0 || result.inactive.mb <= 0)
            return "launchd jetsamproperties priority or memory limits";
        daemon.memory_limits = result;
        return {};
    }
};
}

std::string read_launchd_daemons(Process& process, LaunchdDaemonIndex& index,
                                 std::vector<std::shared_ptr<const LaunchdDaemon>>& loaded) {
    std::string error;
    const auto plist = read_root_plist(process, "/System/Library/xpc/launchd.plist", error);
    if (!plist) return error.empty() ? "unavailable launchd.plist" : error;
    const auto* daemons = plist->find("LaunchDaemons");
    if (!daemons || daemons->type != CfValue::Type::Dictionary) return "launchd.plist without LaunchDaemons";
    DaemonPolicy policy;
    if (auto why = policy.load(process); !why.empty()) return why;
    for (const auto& [path, job] : daemons->entries) {
        if (job.type != CfValue::Type::Dictionary) return "LaunchDaemons entry " + path.string;
        auto daemon = std::make_shared<LaunchdDaemon>();
        bool disabled = false, keep_alive = false;
        std::optional<bool> transactions, pressured_exit;
        // A value this reader cannot interpret makes only its job unsupported:
        // a lookup of that job's names then stops with the reason.
        auto unsupported = [&](std::string why) {
            if (daemon->unsupported.empty()) daemon->unsupported = std::move(why) + " in " + path.string;
        };
        for (const auto& [key, raw] : job.entries) {
            const auto& name = key.string;
            std::string why;
            const CfValue* value = resolve(process, raw, why);
            if (!why.empty()) { unsupported(name + ": " + why); continue; }
            if (!value) continue; // a condition without a value for this device
            auto text = [&](std::string& out) {
                if (value->type != CfValue::Type::String) return unsupported(name + " value"), false;
                out = value->string;
                return true;
            };
            if (name == "Label") text(daemon->label);
            else if (name == "Program") text(daemon->program);
            else if (name == "UserName") text(daemon->user);
            else if (name == "GroupName") text(daemon->group);
            else if (name == "WorkingDirectory") {
                // 21D61 /sbin/launchd 0x100008dd0 -> 0x10000a010 stores
                // the string in job+0x1b8. Only absolute guest paths here.
                if (text(daemon->working_directory) &&
                    (!daemon->working_directory.starts_with('/') || daemon->working_directory.find('\0') != std::string::npos))
                    unsupported(name + " path");
            } else if (name == "TransactionTimeLimitEnabled") {
                // Disabled in 21D61 nanoregistryd.plist. No transaction
                // watchdog here; reject a request to enable one.
                if (value->type != CfValue::Type::Bool || value->boolean) unsupported(name + " value");
            }
            else if (name == "ProgramArguments") {
                if (value->type != CfValue::Type::Array || value->items.empty()) { unsupported(name + " value"); continue; }
                std::vector<std::string> arguments;
                for (const auto& item : value->items) {
                    const CfValue* argument = resolve(process, item, why);
                    if (!why.empty() || !argument) { unsupported(name + " condition"); break; }
                    if (argument->type != CfValue::Type::String) { unsupported(name + " value"); break; }
                    arguments.push_back(argument->string);
                }
                if (arguments.size() != value->items.size()) continue;
                // launchd runs Program when present, else ProgramArguments[0].
                if (daemon->program.empty()) daemon->program = arguments.front();
                daemon->arguments.assign(arguments.begin() + 1, arguments.end());
            } else if (name == "MachServices") {
                if (value->type != CfValue::Type::Dictionary) { unsupported(name + " value"); continue; }
                for (const auto& [service, entry] : value->entries) {
                    // Each endpoint may itself be conditional
                    // ({#IfFeatureFlagDisabled = "CoreAudioServices/audiomxd",
                    // #Then = ...}); an absent branch removes the endpoint.
                    const CfValue* options = resolve(process, entry, why);
                    if (!why.empty()) { unsupported("MachServices condition for " + service.string); break; }
                    if (!options) continue;
                    // A dictionary carries per-endpoint options. ResetAtClose
                    // replaces the endpoint when the job exits, so its clients
                    // see the old one die (Kernel::daemon_exited). HostSpecialPort has launchd register
                    // the endpoint with host_set_special_port (host_special_ports.h).
                    // 25, HOST_CONTAINERD_PORT, is for the kernel's Sandbox
                    // upcalls; 30, HOST_FILECOORDINATIOND_PORT, for the fault
                    // on a dataless file (vfs_syscalls.c vfs_materialize_file).
                    // Here no task holds host_priv (mig.cpp 412), no Seatbelt
                    // profile makes upcalls and every file has its contents,
                    // so the registration is never observable.
                    // Every other option is not modelled.
                    if (options->type == CfValue::Type::Dictionary) {
                        for (const auto& [option, setting] : options->entries) {
                            // 21D61 launchd 0x100047e24 -> 0x100047f4c:
                            // only XPC_BOOL_TRUE sets the endpoint attribute.
                            if (option.string == "_ExperimentalNonLaunching" && setting.type == CfValue::Type::Bool) {
                                if (setting.boolean) daemon->non_launching.insert(service.string);
                                continue;
                            }
                            if (option.string == "ResetAtClose" && setting.type == CfValue::Type::Bool && setting.boolean)
                                daemon->reset_at_close.insert(service.string);
                            if (!(option.string == "ResetAtClose" && setting.type == CfValue::Type::Bool) &&
                                !(option.string == "HostSpecialPort" && setting.type == CfValue::Type::Integer &&
                                  (setting.integer == 25 || setting.integer == 30)))
                                unsupported("MachServices option " + option.string + " for " + service.string);
                        }
                    } else if (options->type != CfValue::Type::Bool || !options->boolean) {
                        unsupported("MachServices options for " + service.string);
                    }
                    daemon->mach_services.push_back(service.string);
                }
            } else if (name == "Disabled") {
                if (value->type != CfValue::Type::Bool) unsupported(name + " value");
                else disabled = value->boolean;
            } else if (name == "EnableTransactions" || name == "EnablePressuredExit") {
                if (value->type != CfValue::Type::Bool) unsupported(name + " value");
                else (name == "EnableTransactions" ? transactions : pressured_exit) = value->boolean;
            } else if (name == "JetsamProperties") {
                // 21D61 launchd 0x100009114 registers dictionary block
                // 0x100072a20, whose invoke 0x10000ae7c is a single ret.
                // The Version4 table is a separate input (DaemonPolicy).
                if (value->type != CfValue::Type::Dictionary) unsupported(name + " value");
            } else if (name == "ProcessType" || name == "POSIXSpawnType") {
                // No Jetsam scheduling bands in this domain.
            } else if (name == "ExitTimeOut") {
                // launchd.plist(5): seconds after SIGTERM. Zero (infinite) is unsupported.
                if (value->type != CfValue::Type::Integer || value->integer <= 0 || value->integer > UINT32_MAX)
                    unsupported(name + " value");
                else daemon->exit_timeout = uint32_t(value->integer);
            } else if (name == "ThrottleInterval") {
                // The least time between two launches of the job, in
                // seconds. 21D61 launchd ignores zero ("ThrottleInterval set
                // to zero. You're not that important. Ignoring.", string at
                // 0x10005d2ee) and keeps the default.
                if (value->type != CfValue::Type::Integer || value->integer < 0) unsupported(name + " value");
                else if (value->integer) daemon->throttle_interval = uint32_t(std::min<int64_t>(value->integer, UINT32_MAX));
            } else if (name == "_ExponentialThrottling") {
                // How the wait before a relaunch grows when the job keeps
                // exiting (21D61 launchd: "Exponential throttling is in
                // effect for %llu seconds."). See main.cpp relaunch_jobs
                // for the crash window and the maximum interval.
                if (value->type != CfValue::Type::Bool) unsupported(name + " value");
                else daemon->exponential_throttling = value->boolean;
            } else if (name == "PublishesEvents") {
                // Event streams the job may publish to (xpc_event_publisher),
                // one stream name or several; the declaration starts nothing,
                // and publishing goes through launchd requests that stop
                // where they are unknown.
                if (value->type == CfValue::Type::String) daemon->publishes.push_back(value->string);
                else if (value->type != CfValue::Type::Array) unsupported(name + " value");
                else for (const auto& item : value->items) {
                    // 21D61 mediaserverd.plist: the stream itself may be
                    // conditional, independently of the containing array.
                    const auto* stream = resolve(process, item, why);
                    if (!why.empty()) { unsupported(name + " condition: " + why); break; }
                    if (!stream) continue;
                    if (stream->type != CfValue::Type::String) { unsupported(name + " value"); break; }
                    daemon->publishes.push_back(stream->string);
                }
            } else if (name == "LaunchEvents") {
                // {stream = {event name = descriptor dictionary}}: launchd
                // keeps the subscriptions for the stream's publisher, which
                // fires a token to launch the job when the event happens.
                if (value->type != CfValue::Type::Dictionary) { unsupported(name + " value"); continue; }
                for (const auto& [stream, raw_events] : value->entries) {
                    const CfValue* events = resolve(process, raw_events, why);
                    if (!why.empty() || (events && events->type != CfValue::Type::Dictionary)) {
                        unsupported(name + " stream " + stream.string);
                        break;
                    }
                    if (!events) continue;
                    for (const auto& [event, raw_descriptor] : events->entries) {
                        const CfValue* descriptor = resolve(process, raw_descriptor, why);
                        if (!why.empty() || (descriptor && descriptor->type != CfValue::Type::Dictionary)) {
                            unsupported(name + " event " + event.string + " on " + stream.string);
                            break;
                        }
                        if (!descriptor) continue;
                        LaunchdEvent entry{stream.string, event.string, {}};
                        if (!encode_xpc(process, *descriptor, entry.descriptor, why)) {
                            unsupported(name + " event " + event.string + " on " + stream.string + ": " + why);
                            why.clear();
                            break;
                        }
                        daemon->events.push_back(std::move(entry));
                    }
                }
            } else if (name == "EnvironmentVariables") {
                // Set in the job's environment after its account's
                // (launch_daemon), replacing a variable of the same name.
                if (value->type != CfValue::Type::Dictionary) { unsupported(name + " value"); continue; }
                for (const auto& [variable, setting] : value->entries) {
                    const CfValue* text_value = resolve(process, setting, why);
                    if (!why.empty() || !text_value || text_value->type != CfValue::Type::String) {
                        unsupported(name + " value for " + variable.string);
                        break;
                    }
                    daemon->environment.emplace_back(variable.string, text_value->string);
                }
            } else if (name == "Umask") {
                // launchd.plist(5): the value passed to umask(2) before the
                // job runs, so its new files get mode & ~Umask.
                if (value->type != CfValue::Type::Integer || value->integer < 0 || value->integer > 07777) unsupported(name + " value");
                else daemon->umask = uint32_t(value->integer);
            } else if (name == "KeepAlive") {
                // launchd.plist(5), KeepAlive: a boolean true keeps the job
                // alive unconditionally. As for RunAtLoad we defer the first
                // start until lookup; after it exits the job is queued to
                // start again at once (Kernel::daemon_exited).
                // 21D61 launchd's boolean key table (0x100071380) handles it
                // at 0x1000093e0: true sets the keep-alive bit (job+0x518 bit
                // 2), false returns without clearing it.
                if (value->type == CfValue::Type::Bool) keep_alive = keep_alive || value->boolean;
                else if (value->type == CfValue::Type::Dictionary && value->entries.size() == 1 &&
                         value->find("PathState") && value->find("PathState")->type == CfValue::Type::Dictionary) {
                    // 21D61 launchd 0x10000ac0c..ac74 registers the
                    // {PathState: {...}} dictionary as an FSEvents
                    // subscription. This does not set unconditional
                    // KeepAlive. Like LaunchEvents above, delivery requires
                    // a publisher, which this domain does not yet run.
                    LaunchdEvent event{"com.apple.fsevents.matching", "com.apple.launchd.PathState", {}};
                    if (!encode_xpc(process, *value, event.descriptor, why)) unsupported("PathState: " + why);
                    else daemon->events.push_back(std::move(event));
                } else if (value->type == CfValue::Type::Dictionary && value->entries.size() == 1 && value->find("Crashed") &&
                           value->find("Crashed")->type == CfValue::Type::Bool && value->find("Crashed")->boolean) {
                    // launchd.plist(5): "If true, the job will be restarted as long as it exited due to a signal which
                    // is typically associated with a crash". Kernel::daemon_exited does so for every job.
                } else unsupported(name + " value");
            } else if (name == "OnDemand") {
                // The 10.4 key that KeepAlive replaced. 21D61 launchd
                // (0x1000713c0 -> 0x100009428) only logs "This key does not
                // do anything" for true; false logs "Please switch away from
                // OnDemand to KeepAlive." and sets the same keep-alive bit as
                // KeepAlive true.
                if (value->type != CfValue::Type::Bool) unsupported(name + " value");
                else keep_alive = keep_alive || !value->boolean;
            } else if (name == "RunAtLoad") {
                // launchd starts such a job when it loads it, at boot. Jobs
                // start here when their first endpoint is looked up (kernel.cpp
                // startable_daemon); a client sends to the endpoint and waits
                // for the job either way, so only the start time differs.
                if (value->type != CfValue::Type::Bool) unsupported(name + " value");
            } else if (name == "StartInterval") {
                // launchd.plist(5): launchd also starts the job every N
                // seconds. As with RunAtLoad, jobs start here at the first
                // lookup of an endpoint, which is when a client needs them;
                // the timer launches of an idle job do not happen.
                if (value->type != CfValue::Type::Integer && value->type != CfValue::Type::Real) unsupported(name + " value");
            } else if (name == "_PanicOnCrash") {
                // Panicking the device when the job crashes; InternalOnly
                // limits it to Apple-internal installs and AutomationOnly to
                // devices in automated testing. 21D61 here is a customer
                // install, so such a request has no effect.
                auto limited = [&](const char* key) {
                    const CfValue* flag = value->type == CfValue::Type::Dictionary ? value->find(key) : nullptr;
                    return flag && flag->type == CfValue::Type::Bool && flag->boolean;
                };
                if (!limited("InternalOnly") && !limited("AutomationOnly")) unsupported(name + " value");
            } else if (name == "MinimalBootProfile") {
                // The job also runs when the device boots with launchd's
                // minimal profile (a reduced boot for recovery); in a normal
                // boot it changes nothing.
                if (value->type != CfValue::Type::Bool) unsupported(name + " value");
            } else if (name == "SoftResourceLimits" || name == "HardResourceLimits") {
                // launchd.plist(5): setrlimit(2) values set before the job
                // runs, while launchd is still root. Only NumberOfFiles is
                // provided; the other resources have no limit here.
                if (value->type != CfValue::Type::Dictionary) { unsupported(name + " value"); continue; }
                for (const auto& [resource, setting] : value->entries) {
                    const CfValue* number = resolve(process, setting, why);
                    if (resource.string != "NumberOfFiles") { unsupported(name + " " + resource.string); break; }
                    if (!why.empty() || !number || number->type != CfValue::Type::Integer || number->integer < 0) {
                        unsupported(name + " " + resource.string + " value");
                        break;
                    }
                    (name == "SoftResourceLimits" ? daemon->soft_nofile : daemon->hard_nofile) = uint64_t(number->integer);
                }
            } else if ((name == "NO_StandardErrorPath" || name == "NO_StandardOutPath") &&
                       value->type == CfValue::Type::String) {
                // 21D61 launchd 0x10000705c..70e8: unknown string keys are
                // logged and ignored. These disabled paths do not redirect IO.
                if (process.opts.trace_kernel) std::fprintf(stderr, "[launchd] ignored %s\n", name.c_str());
            } else if (name == "LimitLoadToSessionType") {
                // LaunchDaemons load in the system domain, whose session
                // type is "System"; a job meant for another session is not
                // loaded there.
                if (value->type != CfValue::Type::String) unsupported(name + " value");
                else if (value->string != "System") disabled = true;
                else daemon->system_session = true;
            } else {
                unsupported("launchd key " + name);
            }
        }
        if (daemon->label.empty() || daemon->program.empty()) unsupported("job without Label or Program");
        if (disabled) continue;
        if (auto why = policy.apply(job, *daemon, transactions, pressured_exit); !why.empty()) unsupported(why);
        // 21D61 launchd 0x100006af8 normalizes both options (KeepAlive
        // excludes pressured exit, which otherwise implies transactions).
        // 0x10000e0f0/110 -> 0x100003b28..ba4 -> 0x100012688..6f0:
        // XPC_FLAGS=%llx, job bit 0, transactions bit 3, pressure bit 4.
        // libxpc 0x1f1f415a8 enables dirty tracking before main.
        const bool pressure = !keep_alive && pressured_exit.value_or(transactions.value_or(true));
        daemon->keep_alive = keep_alive;
        daemon->environment.emplace_back("XPC_FLAGS", pressure ? "19" : transactions.value_or(true) ? "9" : "1");
        for (const auto& service : daemon->mach_services) index.emplace(service, daemon);
        loaded.push_back(daemon);
    }
    return {};
}

}
