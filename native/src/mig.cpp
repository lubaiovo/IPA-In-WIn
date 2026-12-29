// Kernel-object MIG routines (what xnu's ipc_kobject_server dispatches).
//
// Request/reply layouts follow the MIG-generated structs: a request is
// header(24) + NDR_record(8) + arguments; a simple reply is
// header(24) + NDR_record(8) + RetCode(4) + out arguments. The header of
// the reply is filled in by Kernel::msg_send. Unknown routines stop the
// guest with the routine id instead of returning MIG_BAD_ID silently.
#include <algorithm>
#include <optional>
#include <chrono>
#include <cstring>
#include <thread>

#include "cf_plist.h"
#include "code_signature.h"
#include "cpu.h"
#include "device_tree.h"
#include "guest_process.h"
#include "kernel.h"
#include "key_store.h"
#include "shared_cache.h"
#include "mig_call.h"
#include "main_svc_trace.h"
#include "layout.h"
#include "iosurface.h"
#include "vt_paravirt.h"
#include "ioaudio2.h"
#include "microphone.h"
#include "media_decoder.h"
#include "media_encoder.h"
#if defined(_WIN32)
#include <d3d12.h>
#include <emmintrin.h>
#include <psapi.h>
#include <winternl.h>
#endif

namespace ipa {

namespace {

// xnu-10002.81.5 kern/ipc_kobject.c ipc_kobject_server: the request
// and destination survive the call. Only use private message data and
// retained objects here. Nested lock order is IPC -> map -> object.
// Release all map/object locks before rejoining IPC.
// msg_send rechecks the reply port under IPC before enqueueing.
struct OutsideIpc {
    IpcLock& ipc;
    explicit OutsideIpc(IpcLock& lock) : ipc(lock) { ipc.unlock(); }
    OutsideIpc(const OutsideIpc&) = delete;
    ~OutsideIpc() { acquire_ipc(ipc); }
};

unsigned host_cpus() { return std::max(1u, std::min(8u, std::thread::hardware_concurrency())); }

#if defined(_WIN32)
// xnu-10002.81.5 kern/processor.c::processor_cpu_load_info, mach/machine.h.
// Slot i samples Windows logical processor i. Windows includes idle time in
// KernelTime. XNU clock.c::clock_timebase_init uses a 10 ms tick.
bool processor_load(unsigned slots, std::vector<uint32_t>& words) {
    using Query = NTSTATUS(NTAPI*)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    if (!query) return false;
    std::vector<SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION> counters(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    ULONG bytes = 0;
    if (counters.empty() || query(SystemProcessorPerformanceInformation, counters.data(),
        ULONG(counters.size() * sizeof(counters[0])), &bytes) < 0 || bytes < slots * sizeof(counters[0])) return false;
    for (unsigned i = 0; i < slots; ++i) {
        const auto& counter = counters[i];
        const auto idle = counter.IdleTime.QuadPart;
        if (idle < 0 || counter.KernelTime.QuadPart < idle || counter.UserTime.QuadPart < 0) return false;
        constexpr int64_t units_per_tick = 100000; // 100 ns -> 10 ms
        words.insert(words.end(), {uint32_t(counter.UserTime.QuadPart / units_per_tick),
            uint32_t((counter.KernelTime.QuadPart - idle) / units_per_tick), uint32_t(idle / units_per_tick), 0});
    }
    return true;
}
#endif

const char* object_name(PortKind k) {
    switch (k) {
    case PortKind::Task: return "task";
    case PortKind::TaskName: return "task name";
    case PortKind::MemoryEntry: return "memory entry";
    case PortKind::TaskIdentityToken: return "task identity token";
    case PortKind::WorkInterval: return "work interval";
    case PortKind::FilePort: return "fileport";
    case PortKind::RegistryEntry: return "IODeviceTree entry";
    case PortKind::IOSurfaceSendRight: return "IOSurface send-right identity";
    case PortKind::IOSurfaceSharedEvent: return "IOSurface shared event";
    case PortKind::IOSurfaceMemoryPool: return "IOSurface memory pool";
    case PortKind::Host: return "host";
    case PortKind::MainDevice: return "main device";
    case PortKind::IOIterator: return "IOKit iterator";
    case PortKind::IOSurfaceRoot: return "IOCoreSurfaceRoot";
    case PortKind::IOSurfaceConnection: return "IOSurface user client";
    case PortKind::IOAccelerator: return "IOAcceleratorES";
    case PortKind::CaptureDriver: return "AppleH13CamIn";
    case PortKind::VideoToolboxDriver: return "AppleVideoToolboxParavirtualizationDriver";
    case PortKind::VideoToolboxConnection: return "AppleVideoToolboxParavirtualizationDriver user client";
    case PortKind::IOAudio2Device: return "IOAudio2Device";
    case PortKind::IOAudio2Connection: return "IOAudio2Device user client";
    case PortKind::MobileFramebuffer: return "AppleCLCD2 (IOMobileFramebuffer)";
    case PortKind::MobileFramebufferConnection: return "IOMobileFramebufferUserClient";
    case PortKind::IOMedia: return "IOMedia";
    case PortKind::KeyStore: return "AppleKeyStore";
    case PortKind::KeyStoreConnection: return "AppleKeyStore user client";
    case PortKind::Thread: return "thread";
    case PortKind::Clock: return "clock";
    case PortKind::Semaphore: return "semaphore";
    default: return "port";
    }
}

// On this virtual device the D3D12-backed surface driver is published under
// IOResources. The 21D61 IOSurfaceRoot personality in __PRELINK_INFO names
// IOResources as IOProviderClass; libIOSurface looks up IOCoreSurfaceRoot.
std::shared_ptr<Port> resource_child(IpcDomain& domain, const std::string& name) {
#if defined(_WIN32)
    if (name == "IOCoreSurfaceRoot") {
        if (!domain.surface_root) {
            domain.surface_root = std::make_shared<Port>();
            domain.surface_root->kind = PortKind::IOSurfaceRoot;
        }
        return domain.surface_root;
    }
#endif
    // 21D61 AppleKeyStore _copy_aks_client_connection 0x205214b78 opens IOService:/IOResources/AppleKeyStore.
    if (name == "AppleKeyStore") {
        if (!domain.key_store) {
            domain.key_store = std::make_shared<Port>();
            domain.key_store->kind = PortKind::KeyStore;
        }
        return domain.key_store;
    }
    return {};
}

// The GPU of this virtual device is the host's D3D12 adapter. Metal finds a
// GPU through IOAcceleratorES services: 21D61 Metal MTLRegisterDevices
// (0x1879dd130) matches IOServiceMatching("IOAcceleratorES"), reads the
// service's MetalPluginName and MetalPluginClassName (0x1879dd224), loads
// /System/Library/Extensions/<MetalPluginName>.bundle and sends the class
// -initWithAcceleratorPort: (the class must be a subclass of _MTLDevice). QuartzCore CAMetalContextCreate (0x1896b5710)
// waits up to 30 s for such a service before it asks Metal for a device.
// The service is published only when the runner supplies that driver bundle.
std::shared_ptr<Port> accelerator(IpcDomain& domain) {
    if (!domain.metal_driver) return {};
    if (!domain.accelerator) {
        domain.accelerator = std::make_shared<Port>();
        domain.accelerator->kind = PortKind::IOAccelerator;
    }
    return domain.accelerator;
}

std::string accelerator_property(const std::string& key) {
    if (key == "MetalPluginName") return "IPAMetal";
    if (key == "MetalPluginClassName") return "IPAMetalDriver";
    // OpenGL ES renderer. 21D61 libGFXShared gfxInitializeLibrary
    // (0x1f4b08d18..0x1f4b08e84) reads IOGLESBundleName and
    // IOGLESMetalBundleName; with only the latter it loads
    // /System/Library/Extensions/<name>.bundle. AppleMetalGLRenderer, the
    // renderer on Metal, is the only GLES renderer bundle in 21D61; it
    // draws through this GPU's Metal driver.
    if (key == "IOGLESMetalBundleName") return "AppleMetalGLRenderer";
    return {};
}

// The kernel object port of an IODeviceTree entry: one per entry, as an
// IORegistryEntry has one IKOT_IOKIT_OBJECT port.
std::shared_ptr<Port> registry_entry_port(IpcDomain& domain, const DeviceTreeEntry& entry) {
    auto& port = domain.registry_entries[&entry];
    if (!port) {
        port = std::make_shared<Port>();
        port->kind = PortKind::RegistryEntry;
        port->registry_entry = &entry;
    }
    return port;
}

// IOService:/ is gRootNub, the IOPlatformExpertDevice that StartIOKit makes
// from the device tree root (IORegistryEntry::init(dtTop) takes over its
// property table). Without the tree only the device's name is known: the
// root's getName() is its first compatible string, the board (J617AP).
const DeviceTreeEntry& platform_root(IpcDomain& domain, const std::string& board) {
    if (domain.device_tree) return domain.device_tree->root();
    if (!domain.virtual_platform) {
        domain.virtual_platform = std::make_shared<DeviceTreeEntry>();
        domain.virtual_platform->name = "device-tree";
        domain.virtual_platform->global_name = board;
        domain.virtual_platform->virtual_platform = true;
    }
    return *domain.virtual_platform;
}

// IODTPlatformExpert::processTopLevel excludes these nubs from the service plane.
bool service_child(const DeviceTreeEntry& parent, const DeviceTreeEntry& child) {
    static const std::set<std::string_view> excluded{"chosen", "memory", "openprom", "AAPL,ROM", "rom", "options", "aliases"};
    return parent.parent || !excluded.contains(child.name);
}

// /product of a device whose tree is not loaded (an iPad, or D84AP's identity
// with a smaller screen). Its GPU is known: the display profile names it and
// the Metal driver reports that family (DeviceIdentity.m), so the two graphics
// properties are too. D84AP's tree has "APPLE9" and the fallbacks below after
// it; iPad14,3 has the M2, Apple8 (Metal Feature Set Tables). libMobileGestalt
// answers DeviceSupportsASTC from them, and QuartzCore matches the colors of
// images only then (CA::Render::Texture, 21D61 0x1894510b4). udid-version says
// how it makes UniqueDeviceID: 2, as in D84AP's tree, takes the chip and its
// ECID (0x1a116c8b0); without it the address of a network controller, which it
// waits 5 s for (0x1a11785d0). The verified tree (audio_tree) can also
// supply the audio identity independently of the panel.
const DeviceTreeEntry* graphics_product(IpcDomain& domain, const std::string& board) {
    if (domain.device_tree || !domain.metal_driver) return nullptr;
    if (!domain.virtual_product) {
        const bool m2 = board == "J617AP";
        const auto text = [](std::string_view value) {
            std::vector<uint8_t> bytes(value.begin(), value.end());
            bytes.push_back(0);
            return bytes;
        };
        const std::string_view older = "APPLE7:APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0";
        auto product = std::make_shared<DeviceTreeEntry>();
        product->name = product->global_name = "product";
        product->parent = &platform_root(domain, board);
        product->partial = true;
        product->id = 1;
        product->properties.push_back({"name", text("product")});
        product->properties.push_back({"udid-version", {2, 0, 0, 0}});
        product->properties.push_back({"graphics-featureset-class", text(m2 ? "APPLE8" : "APPLE9")});
        product->properties.push_back({"graphics-featureset-fallbacks", text(m2 ? std::string(older) : "APPLE8:" + std::string(older))});
        // VirtualAudio selects the route from /product and /product/audio.
        // Copy only the audio identity, keeping the partial product
        // as the parent so registry traversal cannot reach the other panel.
        if (const auto& tree = domain.audio_tree) {
            if (const auto* source = tree->from_path("/product"))
                if (const auto* id = source->property("product-id")) product->properties.push_back(*id);
            if (const auto* source = tree->from_path("/product/audio")) {
                auto audio = std::make_unique<DeviceTreeEntry>();
                audio->parent = product.get();
                audio->name = source->name;
                audio->global_name = source->global_name;
                audio->id = source->id;
                audio->properties = source->properties;
                product->children.push_back(std::move(audio));
            }
        }
        domain.virtual_product = std::move(product);
    }
    return domain.virtual_product.get();
}

// /chosen without a device tree. iBoot puts the chip and its ECID there, see iboot_value.
// The device that builds the LaunchServices database has no /product and so the older kind of UniqueDeviceID, which
// InstalledContentLibrary asks for with each App that lsd registers (21D61 0x1baaeb4fc). libMobileGestalt works that out
// from two addresses (0x1a116c9d4). They are locally administered: no hardware has them.
const DeviceTreeEntry* virtual_chosen(IpcDomain& domain, const std::string& board) {
    if (!domain.virtual_chosen) {
        auto chosen = std::make_shared<DeviceTreeEntry>();
        chosen->name = chosen->global_name = "chosen";
        chosen->parent = &platform_root(domain, board);
        chosen->partial = true;
        chosen->id = 2;
        if (domain.builds_launch_services) {
            chosen->properties.push_back({"mac-address-wifi0", {2, 0, 0, 0, 0, 1}});
            chosen->properties.push_back({"mac-address-bluetooth0", {2, 0, 0, 0, 0, 2}});
        }
        domain.virtual_chosen = std::move(chosen);
    }
    return domain.virtual_chosen.get();
}

// The serial number: is_io_registry_entry_get_property_* asks the sandbox first
// (mac_iokit_check_get_property), and the names it lets an application read do not
// include it: kIOReturnNotPermitted, whether the property exists or not.
bool private_platform_key(const std::string& key) { return key == "IOPlatformSerialNumber" || key == "serial-number"; }

// What the root nub holds beyond the device tree's table (IOPlatformExpert
// publishes IOPlatformSerialNumber and IOPlatformUUID, IOService adds its
// interest keys) is not modeled, nor anything of a root without a tree:
// name the property rather than answer that it is absent.
std::string platform_gap(const DeviceTreeEntry& entry, const std::string& key) {
    if (!entry.parent && (key == "IOPlatformUUID" || private_platform_key(key))) return {}; // platform_uuid; refused
    // IOKit 21D61 0x1908102b0 tries an optional class-name override
    // before calling io_object_get_class. IOPlatformExpert.cpp::init
    // inherits the root table (or an empty one) and sets no override.
    // XNU 10002.81.5 uses kIOClassNameOverrideKey only in IONVRAM.cpp.
    if (!entry.parent && key == "IOClassNameOverride") return {};
    // IOService.cpp::nameMatching puts IONameMatch in the matching
    // dictionary. IOPlatformExpertDevice::init(dtRoot) does not publish
    // it on the root nub (nor is it in the D84AP root property table).
    if (!entry.parent && key == "IONameMatch") return {};
    if (!entry.parent && !entry.virtual_platform && key == "IORegistryEntryPropertyKeys") return {}; // serialize_registry_keys
    if (entry.virtual_platform)
        return "IOPlatformExpertDevice " + entry.global_name + " has no device tree here: property " + key + " is not modeled";
    if (!entry.parent && key.starts_with("IO") && !entry.property(key))
        return "IOPlatformExpertDevice property " + key + " (published by IOKit, not in the device tree) is not modeled";
    return {};
}

// IOPlatformExpertDevice::generatePlatformUUID (arm): a name-based UUID,
// SHA-1 over its namespace, /chosen unique-chip-id (the ECID, 8 bytes) and
// chip-id (4 bytes), version 5 bits set, as uuid_unparse (upper case) text.
// This device's ECID and CPID are those of its virtual UDID (device_identity.cpp).
// The app sandbox lets apps read it: 21D61 Sandbox.kext lists IOPlatformUUID
// among the iokit-get-properties names it allows, IOPlatformSerialNumber not.
std::string platform_uuid(const std::string& udid) {
    if (udid.size() != 25 || udid[8] != '-') return {};
    const uint32_t cpid = uint32_t(std::stoul(udid.substr(0, 8), nullptr, 16));
    const uint64_t ecid = std::stoull(udid.substr(9), nullptr, 16);
    std::vector<uint8_t> input = {0xA6, 0xDD, 0x4C, 0xCB, 0xB5, 0xE8, 0x4A, 0xF5,
                                  0xAC, 0xDD, 0xB6, 0xDC, 0x6A, 0x05, 0x42, 0xB8};
    for (int i = 0; i < 8; ++i) input.push_back(uint8_t(ecid >> (8 * i)));
    for (int i = 0; i < 4; ++i) input.push_back(uint8_t(cpid >> (8 * i)));
    auto digest = sha1(input);
    digest[6] = (digest[6] & 0x0F) | 0x50;
    digest[8] = (digest[8] & 0x3F) | 0x80;
    std::string text;
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) text += '-';
        text += "0123456789ABCDEF"[digest[i] >> 4];
        text += "0123456789ABCDEF"[digest[i] & 15];
    }
    return text;
}

// The properties of /chosen that iBoot fills in when it hands the tree to the kernel (0 in the tree of the firmware):
// the chip and its ECID, those of the virtual UDID as above. Only the programs of iOS get them. The sandbox of an App
// does not list them: IOUserClient.cpp mac_iokit_check_get_property, kIOReturnNotPermitted.
struct ChipValue {
    std::optional<DeviceTreeEntry::Property> property;
    bool refused = false;
};
ChipValue iboot_value(const Cpu& cpu, const DeviceTreeEntry& entry, const std::string& key) {
    const bool chip = key == "chip-id";
    if ((!chip && key != "unique-chip-id") || entry.name != "chosen" || !entry.parent || entry.parent->parent) return {};
    const std::string& udid = cpu.proc.opts.device_udid;
    if (udid.size() != 25 || udid[8] != '-') return {};
    if (cpu.proc.static_trust != true && cpu.proc.cryptex_trust != true) return {{}, true};
    const uint64_t value = std::stoull(chip ? udid.substr(0, 8) : udid.substr(9), nullptr, 16);
    std::vector<uint8_t> bytes(chip ? 4 : 8);
    std::memcpy(bytes.data(), &value, bytes.size());
    return {DeviceTreeEntry::Property{key, std::move(bytes)}, false};
}

// OSSerializeBinary.cpp: one object, the end bit set. OSData is type 0x0a
// with its length; an OSSymbol is type 0x08 with its length counting the NUL.
std::vector<uint8_t> serialize_registry_value(const DeviceTreeEntry::Property& property) {
    const size_t length = property.value.size() + (property.symbol ? 1 : 0);
    std::vector<uint8_t> out(8 + ((length + 3) & ~size_t(3)));
    const uint32_t header[2] = {0xd3, 0x80000000u | (property.symbol ? 0x08000000u : 0x0a000000u) | uint32_t(length)};
    std::memcpy(out.data(), header, sizeof header);
    std::memcpy(out.data() + 8, property.value.data(), property.value.size());
    return out;
}

// IORegistryEntry::copyPropertyKeys: an OSArray of the property table's
// OSSymbol keys in table order (here the device tree's order; a table with
// kSort is ordered by symbol address, which no run can reproduce).
// The root nub also has what IOPlatformExpert.cpp sets on it: the clock-frequency
// of IOPlatformExpert::start, then configureDefaults' serial number (made from
// the tree's) and UUID. The keys of drivers' interest notifications, which come
// and go with those drivers, are not among them.
std::vector<uint8_t> serialize_registry_keys(const DeviceTreeEntry& entry) {
    std::vector<std::string_view> keys;
    for (const auto& property : entry.properties) keys.push_back(property.key);
    if (!entry.parent) {
        if (!entry.property("clock-frequency")) keys.push_back("clock-frequency");
        if (entry.property("serial-number")) keys.push_back("IOPlatformSerialNumber");
        keys.push_back("IOPlatformUUID");
    }
    std::vector<uint8_t> out(4);
    const uint32_t signature = 0xd3;
    std::memcpy(out.data(), &signature, 4);
    auto word = [&](uint32_t value) {
        const auto at = out.size();
        out.resize(at + 4);
        std::memcpy(out.data() + at, &value, 4);
    };
    const auto count = uint32_t(keys.size());
    word(0x80000000u | 0x02000000u | count);
    for (uint32_t i = 0; i < count; ++i) {
        const auto& key = keys[i];
        word((i + 1 == count ? 0x80000000u : 0) | 0x08000000u | uint32_t(key.size() + 1));
        const auto at = out.size();
        out.resize(at + ((key.size() + 1 + 3) & ~size_t(3)));
        std::memcpy(out.data() + at, key.data(), key.size());
    }
    return out;
}

// OSSerialize::binarySerializeInternal of the property table: the
// dictionary (tag 0), then each key symbol and value in table order, each a
// new tag; a value already written (the root's IONWInterrupts value is its
// own key symbol) is a reference to its tag. The last value ends the dictionary.
std::vector<uint8_t> serialize_registry_table(const DeviceTreeEntry& entry) {
    std::vector<uint8_t> out;
    auto object = [&](uint32_t key, const void* bytes, size_t size) {
        const auto at = out.size();
        out.resize(at + 4 + ((size + 3) & ~size_t(3)));
        std::memcpy(out.data() + at, &key, 4);
        if (size) std::memcpy(out.data() + at + 4, bytes, size);
    };
    const uint32_t signature = 0xd3;
    object(signature, nullptr, 0);
    const auto count = uint32_t(entry.properties.size());
    object(0x80000000u | 0x01000000u | count, nullptr, 0);
    uint32_t tag = 1;
    std::map<std::string, uint32_t> symbols;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& property = entry.properties[i];
        std::string key = property.key;
        key.push_back(0);
        symbols[property.key] = tag++;
        object(0x08000000u | uint32_t(key.size()), key.data(), key.size());
        const uint32_t end = i + 1 == count ? 0x80000000u : 0;
        if (property.symbol) {
            const std::string name(property.value.begin(), property.value.end());
            if (const auto found = symbols.find(name); found != symbols.end()) {
                object(end | 0x0c000000u | found->second, nullptr, 0);
                continue;
            }
            std::string text = name;
            text.push_back(0);
            symbols[name] = tag++;
            object(end | 0x08000000u | uint32_t(text.size()), text.data(), text.size());
            continue;
        }
        ++tag;
        object(end | 0x0a000000u | uint32_t(property.value.size()), property.value.data(), property.value.size());
    }
    return out;
}

// is_io_registry_entry_get_property_bin_buf: the entry's own property, or
// with kIORegistryIterateRecursively and a plane, the first one found by
// an IORegistryIterator over that plane from the entry (preorder through
// children, or up through parents with kIORegistryIterateParents).
const DeviceTreeEntry::Property* registry_property(const DeviceTreeEntry& entry, const std::string& plane,
                                                   const std::string& key, uint32_t options, std::string& unsupported) {
    if (const auto* own = entry.property(key)) return own;
    if (!(options & 1) || plane.empty()) return nullptr;
    if (plane != "IODeviceTree") { unsupported = "property search in plane " + plane; return nullptr; }
    if (options & 2) {
        for (const auto* parent = entry.parent; parent; parent = parent->parent)
            if (const auto* found = parent->property(key)) return found;
        // Above the device tree root is the registry root, in every plane.
        unsupported = "property search reaching the registry root";
        return nullptr;
    }
    const DeviceTreeEntry::Property* found = nullptr;
    auto search = [&](auto& self, const DeviceTreeEntry& at) -> void {
        for (const auto& child : at.children) {
            if (found) return;
            found = child->property(key);
            if (!found) self(self, *child);
        }
    };
    search(search, entry);
    return found;
}

// IOService::getMatchingServices for the single-class dictionary that
// class_matching accepts: IOProviderClass names a class in the service's
// superclass chain; IONameMatch compares the entry name.
// Video decoding runs on the host: 21D61 VideoToolbox registers the decoders
// that AppleVideoToolboxParavirtualizationDriver lists (see vt_paravirt.h).
// VideoToolboxParavirtualizationSupport finds it with
// IOServiceMatching("AppleVideoToolboxParavirtualizationDriver")
// (0x21e116780). An encoder-only host also needs this service.
std::shared_ptr<Port> video_toolbox_driver(IpcDomain& domain) {
    if (HostVideoDecoder::available_codecs().empty() && !HostVideoEncoder::available()) return {};
    if (!domain.video_toolbox_driver) {
        domain.video_toolbox_driver = std::make_shared<Port>();
        domain.video_toolbox_driver->kind = PortKind::VideoToolboxDriver;
    }
    return domain.video_toolbox_driver;
}

// The audio devices. On D84AP AppleEmbeddedAudio registers an IOAudio2Device
// for each "audio-data" node of the device tree; the audio HAL matches
// IOServiceMatching("IOAudio2Device") (21D61 CoreAudio HALS_IOA2Manager::
// Activate, 0x1b90d0288) and VirtualAudio knows each by its UID. The ones this
// machine has (ioaudio2.h):
//   Speaker  the amplifier (compatible "audio-data,cs35l27"), with the host's
//            sound card behind it, so only when the host has an output.
//   Codec    the microphones of the codec (compatible "audio-data,cs42l77"),
//            for an App, also one that may not hear the microphone of the
//            PC (microphone.h): it gets silence, as on a device. Not the
//            Hawking path, which has 16 kHz.
//   Hawking  the capture path of compatible "audio-data,hawking". VirtualAudio
//            cannot finish starting without it: its first route needs the
//            Hawking device (21D61 VirtualAudio AlternateVAD.cpp), and only
//            the devices that route may use are admitted until then
//            (DeviceListener_Aspen.cpp, 0x43170c). The host has no such
//            sensor: the device describes the stream the node declares and
//            reports kIOReturnOffline when the HAL starts its IO.
// A device exists only when the tree has its node.
std::vector<std::shared_ptr<Port>> audio_devices(IpcDomain& domain) {
#if defined(_WIN32)
    if (!domain.audio_devices_made) {
        domain.audio_devices_made = true;
        auto add = [&](const DeviceTreeEntry* node, IOAudio2Device::Shape shape) {
            // D84AP: the speaker and codec run from the same 'main' I2S
            // clock. Both rings advance against mach_absolute_time. Tell
            // the HAL when it has to combine the two for duplex IO.
            if (domain.microphone && node->parent) {
                const auto* clock = node->parent->property("clock-domain");
                if (clock && clock->value.size() == sizeof(shape.clock_domain))
                    std::memcpy(&shape.clock_domain, clock->value.data(), sizeof(shape.clock_domain));
            }
            auto port = std::make_shared<Port>();
            port->kind = PortKind::IOAudio2Device;
            port->io_audio = std::make_shared<IOAudio2Device>(std::move(shape));
            domain.audio_devices.push_back(std::move(port));
        };
        const auto& tree = domain.device_tree ? domain.device_tree : domain.audio_tree;
        if (const auto* speaker = tree ? tree->from_path("/arm-io/aop-mca3/aop-mca3a/audio-speaker-top") : nullptr;
            speaker && AudioOutput::default_rate() != 0)
            add(speaker, {"Speaker", "Speaker", false, IOAudio2Device::kRate, IOAudio2Device::kChannels});
        if (const auto* codec = domain.microphone && tree ? tree->from_path("/arm-io/sio-mca1/sio-mca1a/audio-codec") : nullptr)
            add(codec, {"Codec", "Codec", true, IOAudio2Device::kRate, 4, [microphone = domain.microphone] { return microphone->open(); }});
        if (const auto* node = tree ? tree->from_path("/arm-io/sio-mca0/sio-mca0a/audio-codec-hawking") : nullptr) {
            // "data-sources" of D84AP: 'ap2h', the bytes 2, 0, 8, 0, two words,
            // the sample rate and the source's name. The 2 is taken as the
            // channel count (audio-loopback has 8 and 8 at 48 kHz there).
            const auto* sources = node->property("data-sources");
            if (sources && sources->value.size() >= 20 && sources->value[4]) {
                uint32_t rate;
                std::memcpy(&rate, sources->value.data() + 16, 4);
                add(node, {"Hawking", "Hawking", true, rate, sources->value[4]});
            }
        }
    }
    return domain.audio_devices;
#else
    (void)domain;
    return {};
#endif
}
// The display pipes. The 21D61 kernel cache has one driver personality for
// them (com.apple.driver.AppleMobileDispH16P-DCP: IOClass AppleCLCD2,
// IONameMatch "disp0,t8130" and "dispext0,t8130", provider AppleARMIODevice),
// so each such node of the device tree gets an AppleCLCD2 service. Its class
// chain, from the OSMetaClass constructors (0xfffffff029035480,
// 0xfffffff029b3ed54, 0xfffffff029b8c44c, 0xfffffff029b8c20c): AppleCLCD2,
// UnifiedPipeline2, IOMobileFramebufferAP, IOMobileFramebufferService,
// IOMobileFramebuffer, IOService.
// 21D61 IOMobileFramebuffer.framework counts the children of /arm-io whose
// device_type is "display-subsystem" or "ext-display-subsystem" and waits up
// to 30 seconds for that many services matching "IOMobileFramebuffer"
// (0x1b89b98f4), so with the tree and without these every client of the
// framework stalls.
// What a service answers is only what has been read from the driver; see the
// property routine. The order of the two in an iterator is the tree's; the
// kernel's is that of registration, which was not determined.
std::vector<std::shared_ptr<Port>> display_services(IpcDomain& domain) {
    if (!domain.display_services_made) {
        domain.display_services_made = true;
        const auto* io = domain.device_tree ? domain.device_tree->from_path("/arm-io") : nullptr;
        static const std::vector<std::unique_ptr<DeviceTreeEntry>> none;
        for (const auto& child : io ? io->children : none) {
            const auto* compatible = child->property("compatible");
            if (!compatible) continue;
            // IOService::compareNames against IONameMatch: any of the strings of "compatible".
            const std::string names(compatible->value.begin(), compatible->value.end());
            bool matched = false;
            for (size_t at = 0; at < names.size(); at += std::strlen(names.c_str() + at) + 1) {
                const std::string_view one(names.c_str() + at);
                matched |= one == "disp0,t8130" || one == "dispext0,t8130";
            }
            if (!matched) continue;
            auto port = std::make_shared<Port>();
            port->kind = PortKind::MobileFramebuffer;
            port->registry_entry = child.get(); // its provider's node
            domain.display_services.push_back(std::move(port));
        }
    }
    return domain.display_services;
}

} // namespace

std::string audio_devices_report(const IpcDomain& domain) {
    std::string out = "[";
    for (const auto& port : domain.audio_devices) out += (out.size() > 1 ? ", " : "") + port->io_audio->report();
    return out + "]";
}

namespace {

// getRegistryEntryID(). A service is found again by its number (IORegistryEntryIDMatching); the raw nodes of the device
// tree are no services, but for the root that the platform expert takes over.
uint64_t registry_entry_id(IpcDomain& domain, const std::shared_ptr<Port>& port) {
    if (!port->registry_id) {
        port->registry_id = port->kind == PortKind::IOAccelerator ? kAcceleratorRegistryID : ++domain.last_registry_id;
        if (port->kind != PortKind::RegistryEntry || !port->registry_entry->parent) domain.registry_ids[port->registry_id] = port;
    }
    return port->registry_id;
}

std::vector<std::shared_ptr<Port>> matching_services(IpcDomain& domain, const std::string& key, const std::string& value) {
    if (key == "IORegistryEntryID") {
        // IOService::matchInternal, gIORegistryEntryIDKey. Nobody can know a number that was not given out, except for
        // the accelerator's, which Metal tells.
        const auto id = std::strtoull(value.c_str(), nullptr, 10);
        if (id == kAcceleratorRegistryID) {
            const auto gpu = accelerator(domain);
            return gpu ? std::vector<std::shared_ptr<Port>>{gpu} : std::vector<std::shared_ptr<Port>>{};
        }
        const auto found = domain.registry_ids.find(id);
        const auto service = found == domain.registry_ids.end() ? nullptr : found->second.lock();
        return service ? std::vector<std::shared_ptr<Port>>{service} : std::vector<std::shared_ptr<Port>>{};
    }
    if (key == "BSD Name") {
        // IOService::matchInternal, gIOBSDNameKey: the service whose property
        // "BSD Name" is this string. The one here is the disk that holds the
        // volumes; the network interfaces have no IOKit service.
        // libMobileGestalt (21D61 0x1a117e644, NANDSize) takes its Size for
        // the capacity in DiskUsage.
        if (value != "disk0") return {};
        if (!domain.disk) {
            domain.disk = std::make_shared<Port>();
            domain.disk->kind = PortKind::IOMedia;
        }
        return {domain.disk};
    }
    if (key == "IOProviderClass" && value == "IOAudio2Device") return audio_devices(domain);
    if (key == "IOProviderClass")
        for (const char* base : {"AppleCLCD2", "UnifiedPipeline2", "IOMobileFramebufferAP", "IOMobileFramebufferService",
                                 "IOMobileFramebuffer"})
            if (value == base) return display_services(domain);
    std::shared_ptr<Port> one;
    if (key == "IOProviderClass" && value == "IOAcceleratorES") one = accelerator(domain);
    // IOService::serviceMatching. 21D61 CMCapture 0x1a7ee9a3c uses this
    // class to locate the H13 capture plug-in, supplied by the runner.
    else if (key == "IOProviderClass" && value == "AppleH13CamIn") one = domain.capture_driver;
    else if (key == "IOProviderClass" && value == "AppleVideoToolboxParavirtualizationDriver") one = video_toolbox_driver(domain);
    else one = resource_child(domain, value);
    return one ? std::vector<std::shared_ptr<Port>>{one} : std::vector<std::shared_ptr<Port>>{};
}

// An IOServiceMatching/IONameMatching dictionary in libkern/c++/
// OSSerializeBinary.cpp form at req[pos, end): one symbol key and one string
// value closing the dictionary (symbol length includes NUL, string excludes
// it). bad maps to kIOReturnBadArgument; unsupported names what is not
// evaluated here (iokit/Kernel/IOService.cpp::serviceMatching / nameMatching).
// partial: additional predicates can matter only for a service matching
// the one in fields (the caller then stops with why).
// none: the dictionary matches no service of this registry.
enum class Matching { ok, bad, unsupported, partial, none };

// Whether a service of this registry publishes the property. IOAcceleratorES
// has the table served by io_registry_entry_get_property_bin_buf below;
// IOCoreSurfaceRoot has its 21D61 __PRELINK_INFO personality
// (com.apple.iokit.IOSurface, FirstPersonality) and IOService's IOProbeScore;
// the paravirtualization driver, which exists only on this virtual device,
// takes the same personality keys.
bool published_property(const std::string& key) {
    for (const char* known : {"MetalPluginName", "MetalPluginClassName", "IOGLESMetalBundleName", "CFBundleIdentifier", "IOClass",
                              "IOMatchCategory", "IOPersonalityPublisher", "IOProviderClass", "IOResourceMatch", "IOProbeScore"})
        if (key == known) return true;
    return false;
}
Matching class_matching(const std::vector<uint8_t>& req, size_t pos, size_t end, std::string fields[2], std::string& why) {
    // OSUnserializeXML hands a buffer starting with the binary signature to
    // OSUnserializeBinary; a result that is not an OSDictionary is a bad
    // argument (IOUserClient.cpp).
    CfValue matching;
    std::string error;
    if (end - pos < 4) return Matching::bad;
    if (req[pos] != 0xd3) {
        why = req[pos] == 0xd4 ? "indexed matching serialization" : "XML matching serialization";
        return Matching::unsupported;
    }
    if (!decode_osserialize_binary(req.data() + pos, end - pos, matching, error) ||
        matching.type != CfValue::Type::Dictionary) return Matching::bad;
    const auto& entries = matching.entries;
    if (entries.size() == 1 && entries[0].second.type == CfValue::Type::String &&
        (entries[0].first.string == "IOProviderClass" || entries[0].first.string == "IONameMatch" ||
         entries[0].first.string == "BSD Name")) {
        fields[0] = entries[0].first.string;
        fields[1] = entries[0].second.string;
        return Matching::ok;
    }
    if (entries.size() == 1 && entries[0].first.string == "IORegistryEntryID" && entries[0].second.type == CfValue::Type::Integer) {
        fields[0] = "IORegistryEntryID";
        fields[1] = std::to_string(uint64_t(entries[0].second.integer));
        return Matching::ok;
    }
    why = "matching " + matching.describe();
    // IOService::matchInternal, gIOPropertyMatchKey: the service's property
    // table must hold every key of the dictionary with an equal value. A
    // dictionary naming a property that no service here publishes matches
    // nothing; comparing the values of published properties is not evaluated.
    if (entries.size() == 1 && entries[0].first.string == "IOPropertyMatch" &&
        entries[0].second.type == CfValue::Type::Dictionary && !entries[0].second.entries.empty()) {
        for (const auto& [key, value] : entries[0].second.entries)
            if (!published_property(key.string)) return Matching::none;
        return Matching::unsupported;
    }
    // IOService::matchInternal ANDs the predicates, and without
    // IOCompatibilityMatch a provider class outside the service's class chain
    // fails it whatever the others say. When no service here is of that
    // class, the dictionary matches nothing; the rest need not be evaluated.
    const auto* provider = matching.find("IOProviderClass");
    if (provider && provider->type == CfValue::Type::String && !matching.find("IOCompatibilityMatch")) {
        fields[0] = "IOProviderClass";
        fields[1] = provider->string;
        return Matching::partial;
    }
    // xnu-10002.81.5 iokit/Kernel/IOService.cpp matchInternal,
    // propMatch(gIOBSDNameKey) at 7792: the named service must also
    // satisfy IOPropertyMatch. An absent BSD name rules it out entirely.
    const auto* bsd = matching.find("BSD Name");
    const auto* properties = matching.find("IOPropertyMatch");
    if (entries.size() == 2 && bsd && bsd->type == CfValue::Type::String &&
        properties && properties->type == CfValue::Type::Dictionary) {
        fields[0] = "BSD Name";
        fields[1] = bsd->string;
        return Matching::partial;
    }
    return Matching::unsupported;
}

}  // namespace

int32_t Kernel::register_restartable_ranges(Cpu& cpu, const std::vector<uint8_t>& req) {
    // xnu-10002.81.5 osfmk/mach/restartable.defs: subsystem 8000, an
    // inline variable array of up to 64 two-word ranges following NDR/count.
    const auto count = get<uint32_t>(req, 32);
    if ((get<uint32_t>(req, 0) & 0x80000000u) || count > 64 ||
        req.size() != 36 + count * sizeof(RestartableRange)) return MIG_BAD_ARGUMENTS;
    if (!count) return KERN_INVALID_ARGUMENT;
    std::vector<RestartableRange> ranges(count);
    std::memcpy(ranges.data(), req.data() + 36, ranges.size() * sizeof(RestartableRange));
    // osfmk/kern/restartable.c _ranges_cmp, _ranges_validate and
    // task_restartable_ranges_register (release kernel, 64-bit task).
    std::sort(ranges.begin(), ranges.end(), [](auto& a, auto& b) {
        return a.location == b.location ? a.length < b.length : a.location < b.location;
    });
    uint64_t previous_end = 0;
    for (const auto& range : ranges) {
        if (range.flags || range.length > 4096 || range.recovery_offset > 4096 ||
            range.location > UINT64_MAX - std::max(range.length, range.recovery_offset) ||
            range.location < previous_end) return KERN_INVALID_ARGUMENT;
        previous_end = range.location + range.length;
    }
    if (cpu.proc.thread_count() > 1 || !restartable_ranges_.empty())
        return 46; // osfmk/mach/kern_return.h: KERN_NOT_SUPPORTED
    restartable_ranges_ = std::move(ranges);
    return KERN_SUCCESS;
}

std::optional<uint64_t> Kernel::restartable_recovery(uint64_t pc) const {
    for (const auto& r : restartable_ranges_)
        if (pc >= r.location && pc - r.location < r.length) return r.location + r.recovery_offset;
    return std::nullopt;
}

int32_t Kernel::synchronize_restartable_ranges(Cpu& cpu, IpcLock& ipc) {
    // xnu-10002.81.5 osfmk/kern/restartable.c task_restartable_ranges_synchronize:
    // no ranges -> success; concurrent use -> KERN_ALREADY_WAITING; otherwise
    // every other thread gets AST_RESET_PCS and the caller waits for each
    // thread that is running user code to acknowledge. A thread inside a
    // kernel entry is not in a range (ranges contain no svc) and needs no
    // acknowledgement; its pending AST is handled when it resumes.
    if (restartable_ranges_.empty()) return KERN_SUCCESS;
    if (restartable_sync_in_flight_) return 30; // KERN_ALREADY_WAITING
    restartable_sync_in_flight_ = true;
    std::vector<std::shared_ptr<GuestThread>> waiting;
    for (auto& t : cpu.proc.threads()) {
        if (t.get() == &cpu.thread || t->finished) continue;
        t->reset_pcs_pending = true;
        if (t->request_reset_pcs()) waiting.push_back(std::move(t));
        else t->reset_pcs_pending = false;
    }
    if (!waiting.empty()) {
        // thread_rr_wait_if_needed drops the task lock while it waits. So must
        // this: a thread outside of a kernel entry (a memory exception) can
        // need IPC before it acknowledges. One in a host call of the shim
        // (touches, audio, Metal) runs no guest code, like one in the kernel.
        // The request, the thread and the in-flight mark survive the wait.
        ipc.unlock();
        for (auto& t : waiting)
            while (t->reset_pcs_pending && !t->in_kernel && !t->in_bridge && !t->finished) std::this_thread::yield();
        acquire_ipc(ipc);
    }
    restartable_sync_in_flight_ = false;
    return KERN_SUCCESS;
}

bool IpcDomain::count_wired(uint64_t& wired) {
    // kern_mib.c HW_USERMEM: retired tasks contribute no live mappings.
    // Snapshot under IPC, then pin just the maps until the query completes.
    std::lock_guard sample(vm_wire_sampling);
    std::vector<const GuestMemory*> maps;
    {
        IpcLock lock(mutex, std::defer_lock);
        acquire_ipc(lock);
        maps.reserve(live_tasks.size());
        for (const auto& [_, task] : live_tasks) maps.push_back(&task->mem);
    }
    GuestMemory::VmPageCounts pages;
    for (const auto* map : maps)
        if (!map->count_vm_pages(pages, true)) return false;
    wired = pages.wired;
    return true;
}

static uint64_t host_working_set() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS memory{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof memory)) return memory.WorkingSetSize;
#endif
    return 0;
}

bool IpcDomain::count_vm(std::array<uint64_t, 15>& counts, uint64_t& external, const GuestMemory& caller) {
    // XNU keeps these as counters: kern.memorystatus_level is a variable that
    // vm_pressure_response sets now and then, and an App gets host_statistics
    // up to a second old. Here every task is walked. With an App and its
    // services that takes 5 to 200 ms, and it is asked on the main thread, also
    // by mediaserverd while the App waits for its first video. So they get the
    // last walk at once, with what Windows gave this process since then, and a
    // thread makes a new one. A few tasks are walked quickly, and each time.
    constexpr auto fresh = std::chrono::milliseconds(1000);
    {
        std::lock_guard lock(vm_sample_mutex);
        if (vm_sample.tasks >= kManyTasks) {
            counts = vm_sample.counts;
            external = vm_sample.external;
            const int64_t since = (int64_t(host_working_set()) - int64_t(vm_sample.working_set)) / int64_t(GuestMemory::kPage);
            const int64_t movable = int64_t(counts[0] + counts[1]);
            counts[1] = uint64_t(std::clamp(int64_t(counts[1]) + since, std::min(int64_t(external), movable), movable));
            counts[0] = uint64_t(movable) - counts[1];
            if (std::chrono::steady_clock::now() - vm_sample.time >= fresh) renew_vm_sample(&caller);
            return true;
        }
    }
    return walk_vm(counts, external, &caller);
}

void IpcDomain::renew_vm_sample(const GuestMemory* caller) {
    if (vm_sample_renewing) return;
    // The earlier one has set the flag back as its last step, so this waits for nothing. Without a thread the
    // sample stays as it is until the next call; the constructor of a Kernel must not fail for that.
    try {
        vm_sample_task = std::async(std::launch::async, [this, caller] {
            const WaitCleanup done{[this] {
                std::lock_guard lock(vm_sample_mutex);
                vm_sample_renewing = false;
            }};
            const BelowNormalPriority quiet;
            std::array<uint64_t, 15> ignored{};
            uint64_t also = 0;
            walk_vm(ignored, also, caller);
        });
        vm_sample_renewing = true; // vm_sample_mutex is held here
    } catch (const std::system_error&) {
    } catch (const std::bad_alloc&) {
    }
}

// `caller` may be gone when another thread does this: only its address is looked at.
bool IpcDomain::walk_vm(std::array<uint64_t, 15>& counts, uint64_t& external, const GuestMemory* caller) {
    std::lock_guard sample(vm_sampling);
    const HoldTrace::Timed timed{"walk_vm"};
    // xnu-10002.81.5 kern/host.c get_host_vm_stats / vm_stats: sample
    // live VM counters without serializing unrelated Mach port traffic.
    // Snapshot retired events and live maps together so a task that exits
    // during the walk contributes to exactly one side. vm_sampling pins
    // GuestMemory, not the rest of Process. Each map has its own lock.
    GuestMemory::VmPageCounts pages;
    std::vector<const GuestMemory*> maps;
    {
        IpcLock lock(mutex, std::defer_lock);
        acquire_ipc(lock);
        pages.zero_fills = retired_zero_fills;
        pages.purges = retired_purges;
        maps.reserve(live_tasks.size());
        for (const auto& [_, task] : live_tasks) maps.push_back(&task->mem);
    }
    for (const auto* map : maps)
        if (!map->count_vm_pages(pages, false, map == caller)) return false;
    GuestMemory::add_cache_pages(pages);
    constexpr uint64_t total_pages = (uint64_t(6) << 30) / GuestMemory::kPage;
    // The guest has no inactive/speculative queues or asynchronous pager.
    // Windows COW is observable by page, not as a cumulative fault counter.
    // Zero fills are guest commit events.
    external = pages.external;
    counts = {total_pages - std::min(total_pages, pages.active + pages.wired), pages.active, 0, pages.wired,
        pages.zero_fills, 0, 0, 0, 0, 0, 0, 0, pages.purgeable, pages.purges, 0};
    std::lock_guard lock(vm_sample_mutex);
    vm_sample = {counts, external, maps.size(), host_working_set(), std::chrono::steady_clock::now()};
    return true;
}

// xnu-10002.81.5 kern/ipc_kobject.c ipc_kobject_server calls the routine without
// the port's lock, and kern/thread_act.c thread_suspend waits in thread_wait for
// the target to stop. Never wait for that while holding IPC: the target can need
// it to leave a host call (touches for the shim, a memory exception).
static int suspend_other(GuestThread& target, IpcLock& ipc) {
    ipc.unlock();
    const int result = target.suspend(false);
    acquire_ipc(ipc);
    return result;
}

bool Kernel::kobject_call(Cpu& cpu, const std::shared_ptr<Port>& port, const std::vector<uint8_t>& req,
                          MachMessage& answer, IpcLock& ipc) {
    const int32_t id = get<int32_t>(req, 20);
    MigCall m{req, answer.bytes};
    // The reply of io_registry_entry_get_property(ies)_bin_buf: the
    // serialization copied to the caller's buffer when it fits, else out of
    // line (OOL descriptor, then NDR, bufsize, propertiesCnt).
    const auto bin_buf_reply = [&](const std::vector<uint8_t>& serialized, uint64_t buffer, uint64_t capacity) {
        m.begin_complex(1);
        const auto descriptor = m.reply.size();
        uint64_t written = 0;
        if (buffer && serialized.size() <= capacity) {
            if (!cpu.proc.mem.write(buffer, serialized.data(), serialized.size())) {
                m.begin(int32_t(0xe00002c9u)); // kIOReturnVMError
                return true;
            }
            written = serialized.size();
            m.push<uint64_t>(0);
            m.push<uint32_t>(0x01000100);
            m.push<uint32_t>(0);
        } else {
            m.push<uint64_t>(0);
            m.push<uint32_t>(0x01000100); // mach/message.h: virtual-copy OOL descriptor
            m.push(uint32_t(serialized.size()));
            answer.ool.push_back({descriptor, serialized});
        }
        m.ndr();
        m.push<uint64_t>(written);
        m.push<uint32_t>(written ? 0 : uint32_t(serialized.size()));
        return true;
    };
    const auto discard_request_ports = [&] {
        // ipc_kobject_server/ipc_kmsg_destroy cleans body rights when MIG
        // rejects a request's shape. copy_body already validated these
        // descriptors and acquired the input refs before this dispatch.
        if (req.size() < 28 || !(get<uint32_t>(req, 0) & 0x80000000u)) return;
        size_t at = 28;
        for (uint32_t i = 0; i < get<uint32_t>(req, 24) && at + 12 <= req.size(); ++i) {
            const auto type = req[at + 11];
            if (type == 0) {
                const auto name = get<uint32_t>(req, at);
                if (name && name != UINT32_MAX) {
                    if (req[at + 10] == 17) port_deallocate(task_port_, name);
                    else if (req[at + 10] == 18) {
                        const auto* e = entry(name);
                        const auto right = e ? e->port : nullptr;
                        port_mod_refs(cpu, task_port_, name, 2 /* SEND_ONCE */, -1);
                        if (right) send_name_notification(right, 71, 0);
                    }
                }
                at += 12;
            } else if ((type == 1 || type == 2 || type == 3) && at + 16 <= req.size()) at += 16;
            else return;
        }
    };
    if (port->kind == PortKind::Task && id == 3457) {
        // xnu-10002.81.5 mach/task.defs, kern/task_ident.c:
        // task_create_identity_token creates a fresh proc_ident snapshot.
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto found = domain_->live_tasks.find(uint32_t(port->object));
        if (found == domain_->live_tasks.end() || found->second->exiting) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        auto& task = *found->second;
        auto* control = task.kernel.entry(task.kernel.task_port_);
        if (!control || control->port != port) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto token = std::make_shared<Port>();
        token->kind = PortKind::TaskIdentityToken;
        token->task_identity = TaskIdentity{task.unique_id, task.pid, task.pid_version};
        // convert_task_id_token_to_port donates a send right to the reply.
        // Allocate the receiver's name only at copyout; reply destruction
        // must release the token without leaving an unreachable space entry.
        token->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, std::move(token)});
        return true;
    }
    if (id == 3458) {
        // xnu-10002.81.5 osfmk/mach/task.defs, mach/mach_types.h and
        // kern/task_ident.c task_identity_token_get_task_port. The destination
        // send right holds the token through dispatch, including MOVE_SEND.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto flavor = get<uint32_t>(req, 32);
        if (port->kind != PortKind::TaskIdentityToken || !port->task_identity || flavor > 3) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        // proc_find_ident must match the original process, even after pid reuse.
        const auto& identity = *port->task_identity;
        const auto found = domain_->live_tasks.find(identity.pid);
        if (found == domain_->live_tasks.end() || found->second->exiting ||
            found->second->unique_id != identity.unique_id || found->second->pid_version != identity.pid_version) {
            m.begin(56); // KERN_NOT_FOUND
            return true;
        }
        if (found->second != &cpu.proc || (flavor != 0 && flavor != 3)) {
            // Other tasks need task_conversion_eval and MAC checks. READ and
            // INSPECT require distinct restricted ports, never substitute CONTROL.
            cpu.fault("task_identity_token_get_task_port for another task or restricted flavor " +
                      std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        // CONTROL for self returns the pinned port. NAME is the same right as
        // TASK_NAME_PORT. Only coalesce the name if the reply is received.
        const auto* control = entry(task_port_);
        if (!control || !control->port || !control->port->active) {
            cpu.fault("missing pinned task port", cpu.pc() - 4, 0);
            return false;
        }
        m.port_reply(0);
        answer.rights.push_back({28, flavor == 0 ? control->port : task_name_port(identity.pid)});
        return true;
    }
    if (port->kind == PortKind::Task && id == 3200) {
        // xnu-10002.81.5 mach/mach_port.defs mach_port_names, ipc/mach_port.c.
        // The domain lock holds the named task's space stable for both arrays.
        if (req.size() != 24 || (get<uint32_t>(req,0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        auto task = domain_->live_tasks.find(uint32_t(port->object));
        if (task == domain_->live_tasks.end()) { m.begin(16); return true; } // KERN_INVALID_TASK
        auto& owner = task->second->kernel;
        auto* control = owner.entry(owner.task_port_);
        if (!control || control->port != port) { m.begin(16); return true; }
        std::vector<uint32_t> names, types;
        for (const auto& [name, right] : owner.space_) {
            const uint32_t type = right.right_types();
            if (!type) continue;
            names.push_back(name);
            types.push_back(type);
        }
        m.reply.assign(24, 0);
        m.reply[3] = 0x80;
        m.push<uint32_t>(2);
        for (const auto* values : {&names,&types}) {
            const size_t size = values->size() * sizeof(uint32_t);
            MachMessage::Ool array{m.reply.size(), std::vector<uint8_t>(size)};
            if (size) std::memcpy(array.data.data(),values->data(),size);
            m.push<uint64_t>(0);
            m.push<uint32_t>(0x01000100); // mach_msg_ool_descriptor_t, virtual copy
            m.push<uint32_t>(uint32_t(size));
            answer.ool.push_back(std::move(array));
        }
        m.push<uint32_t>(0);
        m.push<uint32_t>(1); // little-endian NDR
        m.push<uint32_t>(uint32_t(names.size()));
        m.push<uint32_t>(uint32_t(types.size()));
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3617) {
        // xnu-10002.81.5 mach/thread_act.defs and mach/mach_types.defs:
        // NDR, flavor, count, then up to 16 inline integers.
        const auto flavor = get<uint32_t>(req, 32), count = get<uint32_t>(req, 36);
        const auto value = get<int32_t>(req, 40);
        if (count > 16 || req.size() != 40 + count * 4 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        auto target = port->thread_object.lock();
        // kern/thread_policy.c::thread_policy_set{,_internal}, release iOS.
        if (!target) m.begin(KERN_INVALID_ARGUMENT);
        else if (target->workqueue_thread) m.begin(51); // KERN_POLICY_STATIC, kern/thread.c TH_OPTION_WORKQ
        else if (target->finished) m.begin(37); // KERN_TERMINATED, mach/kern_return.h
        else if (flavor == 1) { // THREAD_EXTENDED_POLICY, mach/thread_policy.h
            if (const int error = target->set_time_constraint(cpu.thread, {})) {
                m.begin(error);
                return true;
            }
            std::lock_guard priorities(target->proc.waiter_priority_mutex);
            target->timeshare = !count || value == 1;
            target->pthread_priority = 0;
            target->refresh_host_schedule();
            m.begin(KERN_SUCCESS);
        } else if (flavor == 2) { // THREAD_TIME_CONSTRAINT_POLICY
            // xnu-10002.81.5 thread_policy.c::thread_policy_set_internal and
            // sched_prim.c::sched_realtime_timebase_init set 50 us and 50 ms limits.
            constexpr uint32_t ticks_per_us = 24;
            const auto computation = get<uint32_t>(req, 44), constraint = get<uint32_t>(req, 48);
            if (count < 4 || computation < 50 * ticks_per_us || computation > 50000 * ticks_per_us ||
                constraint < computation) {
                m.begin(KERN_INVALID_ARGUMENT);
            } else {
                GuestThread::TimeConstraint policy{get<uint32_t>(req,40),
                    std::max(computation,std::min(constraint/2,50000*ticks_per_us)),
                    constraint,get<uint32_t>(req,52)};
                const int error = target->set_time_constraint(cpu.thread,policy);
                if (!error) {
                    std::lock_guard priorities(target->proc.waiter_priority_mutex);
                    target->timeshare = false;
                    target->pthread_priority = 0;
                    target->refresh_host_schedule();
                }
                m.begin(error);
            }
        } else if (flavor == 3) { // THREAD_PRECEDENCE_POLICY
            if (!count) m.begin(KERN_INVALID_ARGUMENT);
            else {
                std::lock_guard priorities(target->proc.waiter_priority_mutex);
                target->importance = value;
                target->pthread_priority = 0;
                target->refresh_host_schedule();
                m.begin(KERN_SUCCESS);
            }
        } else if (flavor == 4) { // affinity hints disabled on iOS (kern/affinity.c)
            m.begin(28); // KERN_INVALID_POLICY
        } else if (flavor == 5) { // THREAD_BACKGROUND_POLICY (not on macOS)
            // thread_policy_set_internal: only a thread of the caller's task;
            // the priority THREAD_BACKGROUND_POLICY_DARWIN_BG (0x1000) enables
            // DARWIN_BG, any other value disables it, internally when the
            // thread sets itself, externally otherwise.
            if (!count) m.begin(KERN_INVALID_ARGUMENT);
            else if (&target->proc != &cpu.proc) m.begin(2); // KERN_PROTECTION_FAILURE
            else {
                std::lock_guard priorities(target->proc.waiter_priority_mutex);
                (target.get() == &cpu.thread ? target->darwin_bg_internal : target->darwin_bg_external) = value == 0x1000;
                target->pthread_priority = 0; // thread_policy_set removes the requested QoS first
                target->refresh_host_schedule();
                m.begin(KERN_SUCCESS);
            }
        } else if (flavor == 7 || flavor == 8) {
            // THREAD_LATENCY_QOS_POLICY, THREAD_THROUGHPUT_QOS_POLICY: timer coalescing and
            // core selection hints. The tiers of task_policy.h are 1 to 6 with a mark.
            const uint32_t tier = uint32_t(value), mark = flavor == 7 ? 0xff0000u : 0xfe0000u;
            if (!count || (tier && (tier < (mark | 1) || tier > (mark | 6)))) m.begin(KERN_INVALID_ARGUMENT);
            else {
                std::lock_guard priorities(target->proc.waiter_priority_mutex);
                (flavor == 7 ? target->latency_tier : target->throughput_tier) = tier;
                target->pthread_priority = 0;
                target->refresh_host_schedule();
                m.begin(KERN_SUCCESS);
            }
        } else if (flavor == 9) { // THREAD_QOS_POLICY, mach/thread_policy_private.h
            m.begin(KERN_INVALID_ARGUMENT);
        } else {
            cpu.fault("thread_policy_set flavor " + std::to_string(flavor) + " is not implemented", cpu.pc()-4, 0);
            return false;
        }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3618) {
        // xnu-10002.81.5 mach/thread_act.defs thread_policy_get: NDR, flavor,
        // policy_infoCnt (CountInOut, at most 16) and get_default (inout).
        // kern/thread_policy.c::thread_policy_get leaves the count alone; a
        // thread that is not realtime reports the defaults for the time
        // constraint flavor (period 0, computation std_quantum / 2,
        // constraint std_quantum, preemptible) and sets get_default.
        if (req.size() != 44 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto flavor = get<uint32_t>(req, 32);
        const auto count = std::min<uint32_t>(get<uint32_t>(req, 36), 16);
        uint32_t get_default = get<uint32_t>(req, 40);
        std::array<uint32_t, 16> info{};
        auto target = port->thread_object.lock();
        int32_t result = KERN_SUCCESS;
        if (!target) result = KERN_INVALID_ARGUMENT;
        else if (target->finished) result = 37; // KERN_TERMINATED
        else if (flavor == 1) { // THREAD_EXTENDED_POLICY
            uint32_t timeshare = 1;
            if (!get_default) {
                if (target->time_constraint) get_default = 1;
                else timeshare = target->timeshare;
            }
            if (count >= 1) info[0] = timeshare;
        } else if (flavor == 2) { // THREAD_TIME_CONSTRAINT_POLICY
            constexpr uint32_t std_quantum = 240000; // sched_timeshare_timebase_init: 10 ms at 24 MHz
            if (count < 4) result = KERN_INVALID_ARGUMENT;
            else {
                if (!get_default) {
                    if (const auto& policy = target->time_constraint)
                        info = {policy->period, policy->computation, policy->constraint, policy->preemptible};
                    else get_default = 1;
                }
                if (get_default) info = {0, std_quantum / 2, std_quantum, 1};
            }
        } else if (flavor == 3) { // THREAD_PRECEDENCE_POLICY
            if (count < 1) result = KERN_INVALID_ARGUMENT;
            else info[0] = get_default ? 0 : uint32_t(target->importance);
        } else if (flavor == 7 || flavor == 8) {
            if (count < 1) result = KERN_INVALID_ARGUMENT;
            else info[0] = get_default ? 0 : flavor == 7 ? target->latency_tier : target->throughput_tier;
        } else if (flavor == 4) { // thread_affinity_is_supported() is false on iOS
            result = 46; // KERN_NOT_SUPPORTED
        } else {
            cpu.fault("thread_policy_get flavor " + std::to_string(flavor) + " is not implemented", cpu.pc()-4, 0);
            return false;
        }
        m.begin(result);
        if (result == KERN_SUCCESS) {
            m.push<uint32_t>(count);
            for (uint32_t i = 0; i < count; ++i) m.push<uint32_t>(info[i]);
            m.push<uint32_t>(get_default);
        }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3616) {
        // xnu-10002.81.5 mach/thread_act.defs thread_policy (policy_base_t
        // has at most 5 integers), kern/mk_sp.c::thread_policy/thread_set_policy.
        const auto policy = get<uint32_t>(req, 32), count = get<uint32_t>(req, 36);
        const int priority = get<int32_t>(req, 40);
        const bool set_limit = get<uint32_t>(req, 40 + size_t(count)*4) != 0;
        auto target = port->thread_object.lock();
        if (count > 5 || req.size() != 44 + count*4 || (get<uint32_t>(req, 0) & 0x80000000u))
            m.begin(MIG_BAD_ARGUMENTS);
        else if (!target) m.begin(KERN_INVALID_ARGUMENT);
        else if (policy != 1 && policy != 2 && policy != 4) m.begin(28); // KERN_INVALID_POLICY
        else if (count != (policy == 2 ? 2 : 1)) m.begin(KERN_INVALID_ARGUMENT);
        else if (!set_limit && priority > 63) m.begin(27); // KERN_POLICY_LIMIT before invalid_pri
        else if (priority < 0 || priority > 127) m.begin(KERN_INVALID_ARGUMENT);
        else if (target->workqueue_thread) m.begin(51); // thread.c TH_OPTION_WORKQ sets static_param
        else if (const int error = target->set_time_constraint(cpu.thread, {})) m.begin(error);
        else {
            // thread_policy.c::thread_set_mode_and_absolute_pri: legacy policies
            // remove requested QoS. RR and FIFO both select fixed scheduling.
            std::lock_guard priorities(target->proc.waiter_priority_mutex);
            target->pthread_priority = 0;
            target->timeshare = policy == 1;
            target->importance = std::min(priority, 63) - 31;
            target->refresh_host_schedule();
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3618 && get<uint32_t>(req,32) == 2) {
        // mach/thread_act.defs CountInOut plus an inout boolean. The MIG reply
        // carries the returned word count and inline data before get_default.
        auto target = port->thread_object.lock();
        if (req.size() != 44 || (get<uint32_t>(req,0) & 0x80000000u)) m.begin(MIG_BAD_ARGUMENTS);
        else if (!target || get<uint32_t>(req,36) < 4) m.begin(KERN_INVALID_ARGUMENT);
        else {
            const bool use_default = get<uint32_t>(req,40) || !target->time_constraint;
            // sched_prim.c::sched_timeshare_timebase_init: 100 Hz preemption,
            // std_quantum/2 computation and std_quantum constraint, at 24 MHz.
            const GuestThread::TimeConstraint defaults{0,120000,240000,1};
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(4);
            m.push(use_default ? defaults : *target->time_constraint);
            m.push<uint32_t>(use_default);
        }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3603) {
        // mach/thread_act.defs thread_get_state, kern/thread_act.c
        // thread_get_state_internal, arm64/status.c handle_get_arm64_thread_state.
        const auto flavor = get<uint32_t>(req, 32), capacity = get<uint32_t>(req, 36);
        // Counts of 32-bit words for a 64-bit thread; 0 is a flavor that it does not have.
        const uint32_t count = flavor == 0 || flavor == 128 ? 4 : flavor == 129 ? 5 : flavor == 1 ? 70 : flavor == 6 ? 68 :
                               flavor == 7 ? 4 : flavor == 15 ? 130 : flavor == 17 ? 132 : flavor == 27 ? 1 :
                               flavor == 2 ? (capacity >= 65 ? 65 : 33) : 0; // ARM_VFP_STATE_COUNT, ARM_VFPV2_STATE_COUNT
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) m.begin(MIG_BAD_ARGUMENTS);
        else if (!count || capacity < count) m.begin(KERN_INVALID_ARGUMENT);
        else if (auto t = port->thread_object.lock()) {
            const bool self = t.get() == &cpu.thread;
            const int held = self ? 0 : suspend_other(*t, ipc);
            if (held) { m.begin(held); return true; }
            const auto state = t->stopped_state();
            const auto vectors = flavor == 17 || flavor == 2 ? t->stopped_vectors() : VectorState{};
            if (!self) t->resume();
            if (!state) {
                cpu.fault("thread_get_state flavor " + std::to_string(flavor) +
                          ": no saved user register context on " + (self ? "calling " : "other ") +
                          (t->workqueue_thread ? "workqueue thread" : "thread"), cpu.pc()-4, 0);
                return false;
            }
            m.begin(KERN_SUCCESS);
            m.push(count);
            switch (flavor) {
            case 0: for (uint32_t v : {1u, 2u, 3u, 4u}) m.push(v); break;
            case 128: case 129:
                for (uint32_t v : {1u, 2u, 7u, 15u}) m.push(v);
                if (flavor == 129) m.push(27u);
                break;
            case 1: m.push(6u); m.push(68u); m.push(*state); break;
            case 6: m.push(*state); break;
            case 7: m.push(uint64_t(0)); m.push(0x56000080u); m.push(0u); break; // in a system call: ESR of svc #0x80
            case 15: m.push(std::array<uint32_t, 130>{}); break; // no thread has debug registers: thread_set_state is not implemented
            case 17: m.push(vectors); break;
            case 2: // the first words of the 64-bit save area, which starts with v0
                for (uint32_t i = 0; i < count; ++i)
                    m.push(uint32_t(vectors.v[i / 4][(i % 4) / 2] >> (i % 2 * 32)));
                break;
            case 27: m.push(0u); break;
            }
        } else m.begin(KERN_INVALID_ARGUMENT);
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3604) {
        // mach/thread_act.defs thread_set_state, kern/thread_act.c
        // thread_set_state_internal, arm64/status.c machine_thread_set_state.
        const auto flavor = get<uint32_t>(req, 32), count = get<uint32_t>(req, 36);
        if (count > 1296 || req.size() != 40 + size_t(count) * 4 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        auto t = port->thread_object.lock();
        if (!t) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (t->finished) { m.begin(37); return true; } // KERN_TERMINATED
        ArmThreadState64 registers{};
        VectorState vectors{};
        const uint8_t* state = req.data() + 40;
        bool accepted = false;
        switch (flavor) {
        case 1: // ARM_THREAD_STATE: the unified structure, with the flavor of what it holds
            accepted = count >= 70 && get<uint32_t>(req, 40) == 6;
            if (accepted) std::memcpy(&registers, state + 8, sizeof registers);
            break;
        case 6: // ARM_THREAD_STATE64
            accepted = count == 68;
            if (accepted) std::memcpy(&registers, state, sizeof registers);
            break;
        case 7: accepted = count == 4; break; // ARM_EXCEPTION_STATE64 is taken and not kept
        case 15: { // ARM_DEBUG_STATE64: bvr, bcr, wvr, wcr[16], mdscr_el1
            accepted = count == 130;
            bool enabled = false;
            if (accepted) for (unsigned i = 0; i < 16; ++i)
                enabled |= ((get<uint64_t>(req, 40 + (16 + i) * 8) | get<uint64_t>(req, 40 + (48 + i) * 8)) & 1) != 0;
            if (accepted && (enabled || (get<uint64_t>(req, 40 + 64 * 8) & 1))) {
                cpu.fault("thread_set_state of hardware breakpoints is not implemented", cpu.pc() - 4, 0);
                return false;
            }
            break;
        }
        case 17: // ARM_NEON_STATE64
            accepted = count == 132;
            if (accepted) std::memcpy(&vectors, state, sizeof vectors);
            break;
        case 2:
            cpu.fault("thread_set_state flavor ARM_VFP_STATE is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        if (!accepted) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (flavor == 7 || flavor == 15) { m.begin(KERN_SUCCESS); return true; }
        const bool self = t.get() == &cpu.thread;
        const int held = self ? 0 : suspend_other(*t, ipc);
        if (held) { m.begin(held); return true; }
        const bool done = t->set_stopped_state(flavor == 17 ? nullptr : &registers, flavor == 17 ? &vectors : nullptr);
        if (!self) t->resume();
        if (!done) {
            cpu.fault("thread_set_state of a thread without a saved context is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        m.begin(KERN_SUCCESS);
        return true;
    }
    // thread_abort (3607) differs from thread_abort_safely for a wait inside a page
    // fault or a Mach message copy alone; neither is a wait here.
    if (port->kind == PortKind::Thread && (id == 3605 || id == 3606 || id == 3607 || id == 3608)) {
        // xnu-10002.81.5 mach/thread_act.defs: header-only request and
        // a simple NDR/RetCode reply for suspend, resume and abort_safely.
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) m.begin(MIG_BAD_ARGUMENTS);
        else if (auto t = port->thread_object.lock()) {
            if (id == 3607 || id == 3608) {
                m.begin(t->abort_safely());
                t->proc.kernel.interrupt_safe_wait(*t);
            } else if (id == 3606) m.begin(t->resume());
            else m.begin(t.get() == &cpu.thread ? t->suspend(true) : suspend_other(*t, ipc));
        } else m.begin(KERN_INVALID_ARGUMENT);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3240) {
        // xnu-10002.81.5 mach/mach_port.defs, ipc/mach_port.c
        // mach_port_is_connection_for_service. For host-declared services
        // the Seatbelt payload is absent: XNU writes policy 0 before trying
        // to translate the connection name. Both names must still be valid.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto connection = get<uint32_t>(req, 32), service = get<uint32_t>(req, 36);
        if (!connection || connection == UINT32_MAX || !service || service == UINT32_MAX) {
            m.begin(15); // KERN_INVALID_NAME
            return true;
        }
        auto provider = entry(service);
        if (!provider || (!provider->is_pset && (!provider->port || !provider->port->active))) m.begin(15);
        else if (!provider->receive) m.begin(17); // KERN_INVALID_RIGHT
        else if (!provider->port->host_service_port()) m.begin(20); // KERN_INVALID_CAPABILITY
        else { m.begin(KERN_SUCCESS); m.push<uint64_t>(0); }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3625) {
        // xnu-10002.81.5 mach/thread_act.defs, kern/thread.c
        // thread_get_mach_voucher: selector is unused. Transfer the reference
        // in a descriptor; allocate its name in the receiver's space.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        auto thread = port->thread_object.lock();
        if (!thread) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        m.port_reply(0);
        if (thread->voucher) answer.rights.push_back({28, thread->voucher});
        return true;
    }
    if (port->kind == PortKind::Task && id == 3213) {
        // xnu-10002.81.5 mach/mach_port.defs, mach_port_request_notification.
        // The fast trap falls back to MIG for a null notify descriptor.
        if (req.size() != 60 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 18 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto kind = get<uint32_t>(req, 52), notify_name = get<uint32_t>(req, 28);
        // mach_port.c: DEAD_NAME uses the same request slot, without send-possible options.
        if (kind != 66 && kind != 70 && kind != 72) {
            cpu.fault("mach_port_request_notification MIG id " + std::to_string(kind) + " is not implemented",
                      cpu.pc() - 4, notify_name);
            return false;
        }
        std::shared_ptr<Port> notify;
        if (notify_name) {
            auto* e = entry(notify_name);
            if (!e || !e->send_once) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            notify = e->port;
            if (!--e->send_once && !e->send_refs && !e->receive) {
                delete_name_request(*e);
                space_.erase(notify_name);
            }
        }
        uint32_t previous = 0;
        const auto target = get<uint32_t>(req, 48), sync = get<uint32_t>(req, 56);
        auto kr = kind == 70 ? request_no_senders(cpu, target, sync, notify, previous)
                             : request_send_possible(target, sync != 0, notify, previous, kind == 72);
        if (kr) { send_name_notification(notify, 71, 0); m.begin(kr); }
        else m.port_reply(previous, 18); // MACH_MSG_TYPE_MOVE_SEND_ONCE
        return true;
    }
    if (id == 4800 || id == 4801 || id == 4802 || id == 4818) {
        // XNU 10002.81.5 mach/mach_vm.defs, mach/mach_types.defs:
        // header + NDR + address, then size/flags or control/state.
        // Unlike a fast trap miss, a MIG request to a non-map kobject
        // gets KERN_INVALID_ARGUMENT from vm/vm_user.c. See vm_map.c
        // convert_port_entry_to_map (no named submaps are issued here)
        // and mach_vm_purgable_control_external for the GET read flavor.
        const size_t expected = id == 4800 ? 52 : id == 4802 ? 56 : 48;
        if (req.size() != expected || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (port->kind != PortKind::Task) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (port->object != cpu.proc.pid) {
            cpu.fault("Mach VM routine " + std::to_string(id) + " between tasks is not implemented", cpu.pc()-4, 0);
            return false;
        }
        auto address = get<uint64_t>(req, 32);
        if (id == 4818) {
            int state = get<int32_t>(req, 44);
            std::string unsupported;
            const int kr = cpu.proc.mem.purgable_control(address, get<int32_t>(req, 40), state, unsupported);
            if (!unsupported.empty()) {
                cpu.fault("mach_vm_purgable_control: " + unsupported, cpu.pc()-4, address);
                return false;
            }
            m.begin(kr);
            if (!kr) m.push<int32_t>(state);
        } else {
            const auto size = get<uint64_t>(req, 40);
            if (id == 4800) {
                const auto kr = vm_allocate_address(cpu, address, size, get<uint32_t>(req, 48));
                m.begin(int32_t(kr));
                if (!kr) m.push(address);
            } else if (id == 4801) {
                m.begin(vm_deallocate_address(address, size));
            } else {
                m.begin(vm_protect_address(cpu, address, size, get<uint32_t>(req, 48) != 0, get<uint32_t>(req, 52)));
            }
        }
        return true;
    }
    if (port->kind == PortKind::Task && id == 4811) {
        // 21D61 libsystem_kernel 0x1cf5431d0..0x1cf54328c builds the
        // 100-byte mach_vm.defs request. The null memory-object descriptor
        // arrives as a send right, followed by NDR and 4-byte-aligned arguments.
        if (req.size() != 100 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 17 || req[39] != 0) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto object = get<uint32_t>(req, 28), inherit = get<uint32_t>(req, 96);
        // mach_types.defs memory_object_t is an input send right. Preserve
        // the object before consuming the request reference, including the
        // last MOVE_SEND reference (mach_memory_entry_no_senders).
        std::shared_ptr<MemoryEntryBacking> backing;
        uint64_t entry_size = 0, data_offset = 0;
        uint32_t entry_protection = 0;
        if (object && object != UINT32_MAX) {
            const auto* e = entry(object);
            if (e && e->port && e->port->active && e->port->kind == PortKind::MemoryEntry) {
                backing = e->port->memory_backing;
                entry_size = e->port->memory_size;
                data_offset = e->port->memory_data_offset;
                entry_protection = e->port->memory_prot;
            }
            port_deallocate(task_port_, object);
        }
        const auto size = get<uint64_t>(req, 56), mask = get<uint64_t>(req, 64);
        const auto flags = get<uint32_t>(req, 72);
        if (inherit > 2 || (flags & ~0xff97509fu)) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto address = get<uint64_t>(req, 48);
        if (!object || object == UINT32_MAX) {
            const auto kr = map_anonymous(cpu, address, size, mask, flags,
                                          get<uint32_t>(req, 88), get<uint32_t>(req, 92));
            m.begin(int32_t(kr));
            if (kr == KERN_SUCCESS) m.push(address);
            return true;
        }
        // vm_map.c::vm_map_enter_mem_object_helper: basic argument checks
        // precede conversion; named-entry permissions precede offset bounds.
        auto current = get<uint32_t>(req, 88), maximum = get<uint32_t>(req, 92);
        if (!size || !GuestMemory::page_ceil(size) || ((current | maximum) & ~0x47u)) {
            m.begin(KERN_INVALID_ARGUMENT); return true;
        }
        if (!backing) { m.begin(29 /* KERN_INVALID_OBJECT */); return true; }
        const bool mask_current = current & 0x40, mask_maximum = maximum & 0x40;
        current &= ~0x40u;
        maximum &= ~0x40u;
        if (current & kProtExec) current |= kProtRead; // arm64 execute implies read
        if (mask_current) current &= entry_protection;
        if (mask_maximum) maximum &= entry_protection;
        if ((current & ~entry_protection) || (maximum & ~entry_protection)) {
            m.begin(17 /* KERN_INVALID_RIGHT */); return true;
        }
        auto offset = get<uint64_t>(req, 76);
        constexpr uint32_t return_data = 0x100000, return_4k_data = 0x800000;
        if (flags & (return_data | return_4k_data)) {
            if (offset > UINT64_MAX - data_offset) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            offset += data_offset;
        }
        const auto rounded_size = GuestMemory::page_ceil(size);
        if (offset + rounded_size <= offset || offset > entry_size || size > entry_size - offset) {
            m.begin(KERN_INVALID_ARGUMENT); return true;
        }
        // vm_map_enter_mem_object_helper: an is_object handle maps the
        // requested object subrange; an is_copy handle maps its entire list.
        const auto object_offset = backing->single_object ? GuestMemory::page_floor(offset) : 0;
        const auto map_size = backing->single_object ? GuestMemory::page_ceil(offset + size) - object_offset : entry_size;
        // VM_SHARE is an entry list. XNU accepts just these mapping flags,
        // then reserves/maps the entire list even when initial_size is small.
        if (flags & ~(1u | 0x4000u | return_data | return_4k_data)) {
            m.begin(KERN_INVALID_ARGUMENT); return true;
        }
        // vm_map.c vm_map_enter, VM_MAP_POLICY_WX_FAIL: these entry-list
        // mappings are not MAP_JIT allocations.
        if ((current & kProtWrite) && (current & kProtExec)) {
            m.begin(2 /* KERN_PROTECTION_FAILURE */); return true;
        }
        if (current & kProtExec) {
            cpu.fault("mach_vm_map executable named memory object is not implemented", cpu.pc() - 4, address);
            return false;
        }
        // copy: for an is_copy handle too, each object of the list is
        // entered with needs_copy (vm_map_enter(..., copy_object, copy_offset,
        // copy, ...)), so the mapping is a private copy of the whole list.
        const bool private_copy = get<uint32_t>(req, 84) != 0;
        const bool anywhere = flags & 1;
        auto target = GuestMemory::page_floor(address);
        const auto limit = cpu.proc.map_limit();
        if (anywhere) target = std::max(target, layout::kMmapBase);
        else {
            if (target & mask) { m.begin(3 /* KERN_NO_SPACE */); return true; }
            if (target < (cpu.proc.native_exec ? layout::kMainImage : GuestMemory::kPage) ||
                target >= limit || map_size > limit - target) {
                m.begin(1 /* KERN_INVALID_ADDRESS */); return true;
            }
        }
        if (mask & (mask + 1)) {
            cpu.fault("mach_vm_map named memory object noncontiguous alignment mask is not implemented",
                      cpu.pc() - 4, address);
            return false;
        }
        uint64_t within_page = 0;
        if (flags & (return_data | return_4k_data)) {
            within_page = offset & (GuestMemory::kPage - 1);
            if (flags & return_4k_data) within_page &= ~uint64_t(0xfff);
        }
        std::string unsupported;
        const auto kr = cpu.proc.mem.map_memory_entry(target, map_size, backing, object_offset,
            int(current), int(maximum), !anywhere && (flags & 0x4000), unsupported,
            anywhere, false, mask, limit, private_copy, uint8_t(inherit));
        if (!unsupported.empty()) {
            cpu.fault("mach_vm_map named memory object " + unsupported, cpu.pc() - 4, address);
            return false;
        }
        m.begin(int32_t(kr));
        if (kr == KERN_SUCCESS) m.push(target + within_page);
        return true;
    }
    if (port->kind == PortKind::Task && (id == 4813 || id == 4821)) {
        // xnu-10002.81.5 osfmk/mach/mach_vm.defs: subsystem 4800, legacy
        // mach_vm_remap. MIG packs the source task port ahead of NDR and
        // aligns inline 64-bit arguments on four-byte boundaries (mach/message.h).
        // 4821, mach_vm_remap_new (dyld's process snapshots use it), has the
        // protections in and out, between `copy` and the inheritance.
        const bool asks = id == 4821;
        if (req.size() != (asks ? 100 : 92) || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 17 || req[39] != 0) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto src_task = get<uint32_t>(req, 28);
        const bool own_map = src_task == task_port_;
        // vm_map_t's server conversion consumes the incoming descriptor
        // right (mach/mach_types.defs, kern/ipc_tt.c).
        port_deallocate(task_port_, src_task);
        const auto address = get<uint64_t>(req, 48), size = get<uint64_t>(req, 56);
        const auto mask = get<uint64_t>(req, 64), source = get<uint64_t>(req, 76);
        const auto flags = get<uint32_t>(req, 72), inherit = get<uint32_t>(req, asks ? 96 : 88);
        const bool copy = get<uint32_t>(req, 84) != 0;
        int current = asks ? get<int32_t>(req, 88) : 0, maximum = asks ? get<int32_t>(req, 92) : 0;
        if (asks) {
            // vm_user.c mach_vm_remap_new_external: the arguments, then "wx".
            int kr = 0;
            if ((flags & ~0x104069u) || ((current | maximum) & ~7) || (current & maximum) != current) kr = KERN_INVALID_ARGUMENT;
            else if ((maximum & 6) == 6) kr = 2; // KERN_PROTECTION_FAILURE
            if (kr) { m.begin(kr); return true; }
        }
        // vm_map_remap_extract: none in both is what the old interface passes.
        const bool wanted = asks && (current | maximum);
        // vm/vm_user.c mach_vm_remap_kernel_helper, mach/vm_statistics.h
        // VM_FLAGS_USER_REMAP and vm/vm_map.c vm_map_remap.
        if (!own_map || !size || inherit > 2 || (flags & ~0x104069u) ||
            ((flags & 0x40) && !copy)) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        const bool anywhere = flags & 1, random = flags & 8;
        // VM_FLAGS_RESILIENT_CODESIGN (0x20) and _MEDIA (0x40) are about pages
        // that fail to arrive from a file; a copy here has its bytes at once.
        if (!copy && (flags & 0x60)) {
            const auto src = cpu.proc.mem.region_at(source), dst = cpu.proc.mem.region_at(address);
            std::fprintf(stderr, "[mach-vm-remap] source=%#llx (%s %d/%d) target=%#llx (%s) size=%#llx mask=%#llx copy=%u flags=%#x\n",
                         source, src ? src->tag.c_str() : "unmapped", src ? src->prot : 0, src ? src->max_prot : 0,
                         address, dst ? dst->tag.c_str() : "unmapped", size, mask, unsigned(copy), flags);
            cpu.fault("mach_vm_remap unsupported copy=" + std::to_string(copy) +
                      " flags=" + std::to_string(flags), cpu.pc() - 4, source);
            return false;
        }
        auto& mem = cpu.proc.mem;
        const auto limit = cpu.proc.map_limit();
        auto target = GuestMemory::page_floor(address);
        const auto start = GuestMemory::page_floor(source);
        // vm_map_remap rejects vm_map_range_overflows before extraction.
        if (source + size < source || GuestMemory::page_ceil(source + size) <= start) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        if (source >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - source) {
            m.begin(1); // KERN_INVALID_ADDRESS
            return true;
        }
        // This kernel sets VM_FLAGS_RETURN_DATA_ADDR for the old interface
        // too. The source offset counts toward both size and returned address.
        const auto span = GuestMemory::page_ceil(source + size) - start;
        if (copy && !anywhere && (target & mask)) { m.begin(3); return true; } // KERN_NO_SPACE
        if (copy && !anywhere && (target >= limit || span > limit - target)) { m.begin(1); return true; }
        std::string unsupported;
        if (copy && (flags & 0x20)) current = maximum = 1; // vm_map_remap: no code signing, read only
        const bool given = wanted || (copy && (flags & 0x20));
        const int want_current = current, want_maximum = maximum;
        // vm_map_remap_range_allocate looks for room from the address given; a random start is
        // only another place. Another thread can take what find_free has found.
        const auto copy_anywhere = [&] {
            for (int attempt = 0; attempt < 16; ++attempt) {
                const auto free = mem.find_free(span, std::max(target, layout::kMmapBase), std::max(mask + 1, GuestMemory::kPage));
                if (!free || *free >= limit || span > limit - *free) return 3; // KERN_NO_SPACE
                const int kr = mem.remap_copy(*free, start, span, false, current, maximum, unsupported, uint8_t(inherit), given);
                if (kr != 3) { target = *free; return kr; }
            }
            return 3;
        };
        if (!copy && wanted && !anywhere) {
            cpu.fault("mach_vm_remap_new sharing at a fixed address", cpu.pc() - 4, target);
            return false;
        }
        int kr = copy && anywhere ? copy_anywhere()
                     : copy ? mem.remap_copy(target, start, span, flags & 0x4000, current, maximum, unsupported, uint8_t(inherit), given)
                            : mem.remap_shared(target, start, span, flags & 0x4000, current, maximum, unsupported,
                                               anywhere, random, mask, limit, uint8_t(inherit));
        if (!unsupported.empty()) {
            cpu.fault("mach_vm_remap: " + unsupported, cpu.pc() - 4, target);
            return false;
        }
        if (kr == KERN_SUCCESS && !copy && wanted) {
            // The source has to allow what is asked for, and the new entries get just that.
            if ((want_current & ~current) || (want_maximum & ~maximum)) {
                vm_deallocate_address(target, span);
                kr = 2; // KERN_PROTECTION_FAILURE
            } else {
                current = want_current;
                maximum = want_maximum;
                mem.protect(target, span, current);
                mem.protect(target, span, maximum, true);
            }
        }
        m.begin(kr);
        if (kr == KERN_SUCCESS) {
            m.push(target + (source - start));
            m.push<int32_t>(current);
            m.push<int32_t>(maximum);
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[mach-vm-remap] source=%#llx target=%#llx size=%#llx copy=%u kr=%d prot=%d/%d\n",
                         source, target, size, unsigned(copy), kr, current, maximum);
        return true;
    }
    if (port->kind == PortKind::Task && id == 4804) {
        // xnu-10002.81.5 mach/mach_vm.defs, vm/vm_user.c::mach_vm_read:
        // header + NDR + address:u64 + size:u64. The successful reply has
        // one OOL descriptor, NDR and dataCnt, without an inline RetCode.
        if (req.size() != 48 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS); return true;
        }
        const auto source = get<uint64_t>(req, 32), size = get<uint64_t>(req, 40);
        if (size > UINT32_MAX) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto& mem = cpu.proc.mem;
        const auto map_end = cpu.proc.map_limit();
        if (size && (source >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - source ||
                     !mem.check(source, size, kProtNone))) {
            m.begin(1); return true; // KERN_INVALID_ADDRESS
        }
        // vm_map.c::vm_map_copyin_internal selects a kernel buffer for
        // small in-map reads. copyin failures there return INVALID_ADDRESS;
        // the entry-list path returns PROTECTION_FAILURE for unreadable pages.
        const bool kernel_buffer = size <= 32 * 1024 &&
            (!cpu.proc.native_exec || GuestMemory::page_floor(source) >= layout::kMainImage) &&
            source < map_end && size < map_end - source && GuestMemory::page_ceil(source + size) < map_end;
        if (size && !mem.check(source, size, kProtRead)) {
            m.begin(kernel_buffer ? 1 : 2); return true;
        }
        MachMessage::Ool data{28, std::vector<uint8_t>(static_cast<size_t>(size))};
        if (size && !mem.read(source, data.data.data(), size)) {
            m.begin(1); return true;
        }
        // mach/message.h: 16-byte LP64 OOL descriptor (virtual copy).
        // Snapshot actual bytes; the common IPC receiver owns the new mapping
        // and mach_vm_deallocate releases it independently of the source.
        m.reply.assign(24, 0);
        m.reply[3] = 0x80;
        m.push<uint32_t>(1);
        m.push<uint64_t>(0);
        m.push<uint32_t>(0x01000100); // type=OOL, copy=VIRTUAL_COPY
        m.push<uint32_t>(uint32_t(size));
        m.push<uint32_t>(0);
        m.push<uint32_t>(1); // NDR int_rep (fifth byte) little endian
        m.push<uint32_t>(uint32_t(size));
        answer.ool.push_back(std::move(data));
        return true;
    }
    if (port->kind == PortKind::Task && id == 4807) {
        // xnu-10002.81.5 osfmk/mach/mach_vm.defs mach_vm_copy (subsystem 4800 + 7):
        // header, NDR, source@32, size@40, dest@48 (four-byte aligned u64s).
        // vm/vm_user.c mach_vm_copy: vm_map_copyin (snapshot of the source)
        // then vm_map_copy_overwrite, so overlapping ranges behave like memmove.
        // Unmapped -> KERN_INVALID_ADDRESS, source not readable or destination
        // not writable -> KERN_PROTECTION_FAILURE; size 0 succeeds.
        if (req.size() != 56 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto source = get<uint64_t>(req, 32), size = get<uint64_t>(req, 40), dest = get<uint64_t>(req, 48);
        auto& mem = cpu.proc.mem;
        int32_t kr = KERN_SUCCESS;
        if (size) {
            const bool overflow = source >= GuestMemory::kAddressLimit || dest >= GuestMemory::kAddressLimit ||
                                  size > GuestMemory::kAddressLimit - source || size > GuestMemory::kAddressLimit - dest;
            // vm_map_copyin_internal uses vm_map_copyout_kernel_buffer for
            // small in-map copies (ipc_init.c::msg_ool_size_small, arm64
            // kern/kalloc.h::KHEAP_MAX_SIZE). Ordinary copyout requires write
            // access; it doesn't replace the destination mapping.
            const auto map_end = cpu.proc.map_limit();
            const bool kernel_buffer = !overflow && size <= 32 * 1024 &&
                (!cpu.proc.native_exec || source >= layout::kMainImage) &&
                GuestMemory::page_ceil(source + size) < map_end;
            if (overflow || !mem.check(source, size, kProtNone) || !mem.check(dest, size, kProtNone)) kr = 1;
            else if (!mem.check(source, size, kProtRead) || !mem.check(dest, size, kProtWrite)) kr = kernel_buffer ? 1 : 2;
            else {
                // vm_map.c::vm_map_entry_is_overwritable on arm64 rejects
                // permanent destinations on the virtual-copy path.
                if (!kernel_buffer)
                    for (const auto& r : mem.regions(dest, dest + size))
                        if (r.permanent || r.immutable_submap_entry) { kr = 2; break; }
                if (!kr) {
                    std::vector<uint8_t> snapshot(static_cast<size_t>(size));
                    mem.read(source, snapshot.data(), snapshot.size());
                    mem.write(dest, snapshot.data(), snapshot.size());
                }
            }
        }
        m.begin(kr);
        return true;
    }
    if (port->kind == PortKind::Voucher && id == 5403) {
        // xnu-10002.81.5 mach/mach_voucher.defs mach_voucher_attr_command:
        // key, command, variable inline byte array, CountInOut capacity.
        // bank/bank.c bank_command and bank/bank_types.h supply the layouts.
        if (req.size() < 48 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS); return true;
        }
        const auto key = get<uint32_t>(req, 32), cmd = get<uint32_t>(req, 36), size = get<uint32_t>(req, 40);
        if (size > 4096 || req.size() != 48 + ((size + 3) & ~3u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        if (key != 3 || cmd < 1 || cmd > 4) {
            cpu.fault("mach_voucher_attr_command key " + std::to_string(key) + " command " + std::to_string(cmd) +
                      " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        const uint32_t needed = cmd == 2 ? 2 * sizeof(BankTask) : sizeof(uint32_t);
        if (get<uint32_t>(req, req.size() - 4) < needed) { m.begin(3); return true; } // KERN_NO_SPACE
        // bank_command checks capacity first. No bank value yields
        // KERN_INVALID_VALUE for commands 1..3; ADOPT_ANY queries the caller.
        if (!port->bank && cmd != 4) { m.begin(18); return true; }
        if (cmd == 4) {
            m.begin(KERN_SUCCESS); m.push(needed); m.push(uint32_t(bank_task()->flags & 1));
            return true;
        }
        const auto& bank = *port->bank;
        if (cmd == 2 && (!bank.holder || bank.is_task())) { m.begin(29); return true; } // KERN_INVALID_OBJECT
        m.begin(KERN_SUCCESS);
        m.push(needed);
        auto holder = bank.holder ? bank.holder : bank_task();
        switch (cmd) {
        case 1: m.push(holder->pid); break;               // BANK_ORIGINATOR_PID (holder)
        case 2: m.push(*bank.originator); m.push(*bank.proximate); break; // BANK_PERSONA_TOKEN
        case 3: m.push(bank.originator ? bank.originator->persona_id : holder->persona_id); break;
        case 4: m.push(uint32_t(bank_task()->flags & 1)); break; // BANK_PERSONA_ADOPT_ANY
        }
        return true;
    }
    // xnu-10002.81.5 osfmk/mach/mach_port.defs mach_port_{get,set}_context.
    // 64-bit context is four-byte aligned on the MIG wire.
    if (port->kind == PortKind::Task && (id == 3228 || id == 3229)) {
        const bool set = id == 3229;
        if (req.size() != (set ? 44u : 36u) || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        uint64_t context = set ? get<uint64_t>(req, 36) : 0;
        const auto result = port_context(cpu, get<uint32_t>(req, 32), set, context);
        m.begin(result);
        if (!set && result == KERN_SUCCESS) m.push(context);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3209) {
        // XNU 10002.81.5 mach_port.defs, mach_port.c::mach_port_peek and
        // ipc_mqueue.c::ipc_mqueue_peek_locked. The queue stays locked here.
        if (req.size() != 48 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto name = get<uint32_t>(req, 32);
        if (!name || name == UINT32_MAX) { m.begin(17 /* KERN_INVALID_RIGHT */); return true; }
        const auto elements = (get<uint32_t>(req, 36) >> 24) & 15;
        constexpr uint32_t lengths[] = {8, 12, 20, 52};
        if (elements > 3 || lengths[elements] > get<uint32_t>(req, 44)) { m.begin(18); return true; }
        const auto* e = entry(name);
        if (!e) { m.begin(15); return true; }
        if (!e->receive || !e->port || !e->port->active) { m.begin(17); return true; }
        const auto& src = *e->port;
        const uint32_t seq = get<uint32_t>(req, 40);
        const uint32_t index = seq ? seq - src.seqno : 0;
        if ((seq && seq < src.seqno) || index >= src.queue.size()) { m.begin(KERN_FAILURE); return true; }
        const auto& msg = src.queue[index];
        // ipc_kmsg_get_from_user and ipc_kmsg_copyin_body expand the LP64
        // header by eight bytes and each 12-byte port descriptor by four.
        uint32_t size = uint32_t(msg.bytes.size()) + 8;
        if (get<uint32_t>(msg.bytes, 0) & 0x80000000u) {
            size_t at = 28;
            const auto count = get<uint32_t>(msg.bytes, 24);
            for (uint32_t i = 0; i < count; ++i) {
                if (at + 12 > msg.bytes.size()) { m.begin(KERN_FAILURE); return true; }
                const bool port_descriptor = msg.bytes[at + 11] == 0;
                if (port_descriptor) size += 4;
                at += port_descriptor ? 12 : 16;
            }
        }
        const uint32_t sequence = src.seqno + index;
        m.begin(KERN_SUCCESS);
        m.push(sequence);
        m.push(size);
        m.push(get<int32_t>(msg.bytes, 20));
        m.push(lengths[elements]);
        m.push<uint32_t>(0);
        m.push<uint32_t>(8); // ipc_kmsg_init_trailer stores MINIMUM_SIZE internally
        if (elements >= 1) m.push(sequence);
        if (elements >= 2) m.push(msg.security);
        if (elements >= 3) m.push(msg.audit);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3205) {
        // xnu-10002.81.5 mach/mach_port.defs: mach_port_destroy is 3205
        // (mach_port_type is 3201). The task port selects the target IPC space.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto task = domain_->live_tasks.find(uint32_t(port->object));
        if (task == domain_->live_tasks.end()) { m.begin(16 /* KERN_INVALID_TASK */); return true; }
        auto& owner = task->second->kernel;
        const auto* control = owner.entry(owner.task_port_);
        if (!control || control->port != port) { m.begin(16); return true; }
        m.begin(int32_t(owner.port_destroy(cpu, get<uint32_t>(req, 32))));
        if (!owner.notify_event_queues(EventSource::Mach))
            cpu.fault("mach_port_destroy could not schedule event queues", cpu.pc() - 4, 0);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3207) {
        // xnu-10002.81.5 ipc/mach_port.c mach_port_get_refs; the right is a
        // MACH_PORT_RIGHT_* of mach/port.h.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto name = get<uint32_t>(req, 32), right = get<uint32_t>(req, 36);
        const auto* e = entry(name);
        uint32_t count = 0;
        if (right >= 6) { m.begin(18 /* KERN_INVALID_VALUE */); return true; }
        if (!name || name == UINT32_MAX) {
            if (right != 0 && right != 2) { m.begin(15 /* KERN_INVALID_NAME */); return true; }
            count = 1;
        } else if (!e) { m.begin(15); return true; }
        else {
            const bool dead = e->port && !e->port->active && !e->receive;
            if (right == 0) count = dead ? 0 : e->send_refs;
            else if (right == 1) count = e->receive;
            else if (right == 2) count = !dead && e->send_once;
            else if (right == 3) count = e->is_pset;
            else if (right == 4) count = dead ? e->send_refs + e->send_once : 0;
        }
        m.begin(KERN_SUCCESS);
        m.push(count);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3215) {
        // xnu-10002.81.5 ipc/mach_port.c mach_port_extract_right: the right is
        // copied in with the disposition and copied out again to the caller.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        constexpr uint32_t move_receive = 16, move_send = 17, move_send_once = 18, copy_send = 19, make_send = 20, make_send_once = 21;
        const auto name = get<uint32_t>(req, 32), disposition = get<uint32_t>(req, 36);
        if (disposition < move_receive || disposition > make_send_once) { m.begin(18 /* KERN_INVALID_VALUE */); return true; }
        if (!name || name == UINT32_MAX) { m.begin(17 /* KERN_INVALID_RIGHT */); return true; }
        auto* e = entry(name);
        if (!e) { m.begin(15 /* KERN_INVALID_NAME */); return true; }
        const bool sends = disposition == move_send || disposition == copy_send;
        const bool held = sends ? e->send_refs != 0 : disposition == move_send_once ? e->send_once != 0 : e->receive;
        if (!e->port || !held) { m.begin(17); return true; }
        if (disposition == move_receive || !e->port->active) {
            cpu.fault(disposition == move_receive ? "mach_port_extract_right of a receive right is not implemented"
                                                  : "mach_port_extract_right of a dead name is not implemented", cpu.pc() - 4, name);
            return false;
        }
        if (disposition == move_send) { m.port_reply(name, 17); return true; } // leaves and returns under its name
        if (disposition == copy_send || disposition == make_send) {
            if (disposition == make_send) ++e->port->make_send_count;
            set_named_sends(*e, e->send_refs + 1);
            m.port_reply(name, 17);
            return true;
        }
        const auto target = e->port;
        const auto loan = disposition == move_send_once ? std::exchange(e->reply_loan, {}).lock() : nullptr;
        if (disposition == move_send_once && !--e->send_once && !e->send_refs && !e->receive) {
            delete_name_request(*e);
            space_.erase(name);
        }
        m.port_reply(copyout_send_right(target, 18, loan), 18);
        return true;
    }
    if (port->kind == PortKind::Task && (id == 3217 || id == 3218)) {
        // xnu-10002.81.5 osfmk/mach/mach_port.defs: get/set_attributes.
        // mach_types.defs limits the inline array to 17 natural_t elements.
        const bool set = id == 3218;
        auto count = get<uint32_t>(req, 40);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || (set && count > 17) ||
            req.size() != 44 + (set ? count * 4 : 0)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto name = get<uint32_t>(req, 32), flavor = get<uint32_t>(req, 36);
        if (!set && (flavor == 2 || flavor == 7)) {
            std::array<uint32_t, 11> status{};
            const auto result = get_port_status(name, flavor, count, status);
            m.begin(result);
            if (!result) { m.push(count); for (uint32_t i = 0; i < count; ++i) m.push(status[i]); }
            return true;
        }
        if (!flavor || flavor > 9) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (flavor != 1) {
            cpu.fault(std::string(set ? "mach_port_set_attributes" : "mach_port_get_attributes") +
                      " flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        // ipc/mach_port.c MACH_PORT_LIMITS_INFO, ipc_object_translate:
        // count and the proposed limit are checked before name translation.
        if (!set) {
            uint32_t limit = 0;
            const auto result = get_queue_limit(name, count, limit);
            m.begin(result);
            if (!result) { m.push(count); if (count) m.push(limit); }
            return true;
        }
        const auto limit = get<uint32_t>(req, 44);
        if (!count) m.begin(KERN_FAILURE);
        else if (limit > Port::max_limit) m.begin(18); // KERN_INVALID_VALUE
        else if (!name || name == UINT32_MAX) m.begin(17); // KERN_INVALID_RIGHT
        else {
            const auto* e = entry(name);
            if (!e) m.begin(15); // KERN_INVALID_NAME
            else if (!e->receive || !e->port || !e->port->active) m.begin(17);
            else {
                auto& p = *e->port;
                if (limit > p.queue_limit) grant_senders(p, limit - p.queue_limit);
                p.queue_limit = limit;
                if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[mach-port] name=%#x qlimit=%u\n", name, limit);
                m.begin(KERN_SUCCESS);
            }
        }
        return true;
    }

    if (port->kind == PortKind::Task && id == 4817) {
        // xnu-10002.81.5 osfmk/mach/mach_vm.defs mach_make_memory_entry_64
        // (4800 + 17): parent_entry port descriptor, then NDR, inout size,
        // offset, permission (four-byte aligned u64s). vm/vm_user.c
        // mach_make_memory_entry_internal, MAP_MEM_VM_SHARE path:
        // vm_map_copy_extract of the page-rounded range; an unmapped range
        // is KERN_INVALID_ADDRESS; the requested protection must be present
        // unless VM_PROT_IS_MASK (0x40) makes it a mask. The reply carries a
        // send right to the named entry and the rounded size.
        if (req.size() != 68 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39] != 0) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const uint64_t size = get<uint64_t>(req, 48), offset = get<uint64_t>(req, 56);
        const uint32_t permission = get<uint32_t>(req, 64);
        const auto parent = get<uint32_t>(req, 28);
        bool copy_parent = false;
        bool object_parent = false;
        if (parent && parent != UINT32_MAX) {
            const auto* e = entry(parent);
            if (e && e->port && e->port->active && e->port->kind == PortKind::MemoryEntry) {
                object_parent = e->port->memory_backing && e->port->memory_backing->single_object;
                copy_parent = !object_parent;
            }
            port_deallocate(task_port_, parent);
        }
        // memory_object_types.h MAP_MEM_FLAGS_MASK / MAP_MEM_FLAGS_USER.
        // Reject unknown flag bits before the is_copy parent and range checks.
        if ((permission & 0x00ffff00u) & ~0x00ffe000u) { m.begin(18 /* KERN_INVALID_VALUE */); return true; }
        if (copy_parent) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        constexpr uint32_t vm_share = 0x400000, vm_copy = 0x200000, use_data = 0x100000, use_4k_data = 0x800000,
                           is_mask = 0x40;
        const auto start = GuestMemory::page_floor(offset);
        const auto sum = offset + size, end = GuestMemory::page_ceil(sum);
        // vm_map_range_overflows excludes empty intervals, even at a
        // non-page-aligned address. Preserve that distinction for size zero.
        if (size && (sum < offset || end <= start)) { m.begin(1 /* KERN_INVALID_ADDRESS */); return true; }
        // On this path (no MAP_MEM_ONLY, NAMED_CREATE or VM_COPY, no parent)
        // PURGABLE, PURGABLE_KERNEL_ONLY and GRAB_SECLUDED only matter to
        // NAMED_CREATE. GET_MAP_MEM (the top byte) sets the single object's
        // WIMG cache mode through vm_prot_to_wimg, which these coherent host
        // pages do not observe; with VM_SHARE it is unused.
        constexpr uint32_t ignored = 0x40000 | 0x4000 | 0x8000 | 0xff000000u;
        if ((permission & vm_copy) && !(permission & ~(vm_copy | use_data | use_4k_data | is_mask | ignored | 7u))) {
            // MAP_MEM_VM_COPY (without MAP_MEM_ONLY or NAMED_CREATE, which
            // are taken first): vm_map_copyin_internal of the rounded range.
            // The parent is not looked at, the sum offset + size overflowing
            // is KERN_INVALID_ARGUMENT, as are an empty range and one
            // rounding up to 0, and the entry's protection is the requested
            // bits as given: they are not checked against the source, nor is
            // VM_PROT_IS_MASK applied. The entry is an is_copy list.
            if (sum < offset || end == start || !end) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            if (start >= GuestMemory::kAddressLimit || end > GuestMemory::kAddressLimit) {
                m.begin(1 /* KERN_INVALID_ADDRESS */); return true;
            }
            std::shared_ptr<MemoryEntryBacking> copy;
            if (const auto kr = cpu.proc.mem.snapshot_memory_entry(start, end - start, copy)) { m.begin(kr); return true; }
            auto data_offset = (permission & (use_data | use_4k_data)) ? offset - start : 0;
            if (permission & use_4k_data) data_offset &= ~uint64_t(0xfff);
            auto entry_port = std::make_shared<Port>();
            entry_port->kind = PortKind::MemoryEntry;
            entry_port->memory_size = copy->size;
            entry_port->memory_prot = permission & 7u;
            entry_port->memory_data_offset = data_offset;
            entry_port->memory_backing = std::move(copy);
            m.port_reply(insert_port(entry_port, false, 1));
            m.ndr();
            m.push(uint64_t(entry_port->memory_size - data_offset));
            return true;
        }
        if (object_parent) {
            cpu.fault("mach_make_memory_entry_64 deriving an object parent is not implemented", cpu.pc() - 4, offset);
            return false;
        }
        if (permission & ~(vm_share | use_data | use_4k_data | is_mask | ignored | 7u)) {
            cpu.fault("mach_make_memory_entry_64 permission " + std::to_string(permission) +
                      " is not implemented", cpu.pc() - 4, offset);
            return false;
        }
        if (end == start || !end) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (start >= GuestMemory::kAddressLimit || end > GuestMemory::kAddressLimit) {
            m.begin(1 /* KERN_INVALID_ADDRESS */); return true;
        }
        std::shared_ptr<MemoryEntryBacking> backing;
        int prot = 0;
        std::string unsupported;
        const auto kr = cpu.proc.mem.export_memory_entry(start, end - start, int(permission & 7u),
                                                         permission & is_mask, backing, prot, unsupported,
                                                         !(permission & vm_share));
        if (!unsupported.empty()) {
            const auto source = cpu.proc.mem.region_at(start);
            std::fprintf(stderr, "[memory-entry] source=%#llx size=%#llx permission=%#x region=%s %d/%d\n",
                         start, end - start, permission, source ? source->tag.c_str() : "unmapped",
                         source ? source->prot : 0, source ? source->max_prot : 0);
            cpu.fault("mach_make_memory_entry_64 " + unsupported, cpu.pc() - 4, offset);
            return false;
        }
        if (kr != KERN_SUCCESS) { m.begin(kr); return true; }
        auto data_offset = (permission & (use_data | use_4k_data)) ? offset - start : 0;
        if (permission & use_4k_data) data_offset &= ~uint64_t(0xfff);
        auto entry_port = std::make_shared<Port>();
        entry_port->kind = PortKind::MemoryEntry;
        entry_port->memory_size = backing->size;
        entry_port->memory_prot = uint32_t(prot);
        entry_port->memory_data_offset = data_offset;
        entry_port->memory_backing = std::move(backing);
        m.port_reply(insert_port(entry_port, false, 1));
        m.ndr();
        m.push(uint64_t(entry_port->memory_size - data_offset));
        return true;
    }
    if (port->kind == PortKind::Task && id == 8000) {
        m.begin(register_restartable_ranges(cpu, req));
        return true;
    }
    if (port->kind == PortKind::Task && id == 8001) {
        // restartable.defs routine 1, task_restartable_ranges_synchronize(task):
        // no arguments past the header.
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        m.begin(synchronize_restartable_ranges(cpu, ipc));
        return true;
    }

    if (port->kind == PortKind::Task && id == 3409) {
        // xnu-10002.81.5 osfmk/mach/task.defs task_get_special_port,
        // mach/task_special_ports.h and kern/ipc_tt.c: task_get_special_port_internal
        // copies the itk_bootstrap send right, or IP_NULL for a parentless task.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const int which = get<int32_t>(req, 32);
        if (which == 4 || which == 10) {
            const auto& special = which == 4 ? bootstrap_endpoint_ : debug_control_port_;
            if (!special || !special->active) {
                m.port_reply(special || (which == 10 && debug_control_dead_) ? UINT32_MAX : 0);
                return true;
            }
            // ipc_right_copyout coalesces with an existing receive/send name.
            for (auto& [name, e] : space_) {
                if (e.port == special && (e.receive || e.send_refs)) {
                    set_named_sends(e, e.send_refs + 1);
                    m.port_reply(name);
                    return true;
                }
            }
            m.port_reply(insert_port(special, false, 1));
            return true;
        }
        const bool own = uint32_t(port->object) == cpu.proc.pid;
        if (own && which >= 1 && which <= 3) { // TASK_KERNEL_PORT, TASK_HOST_PORT, TASK_NAME_PORT
            m.port_reply(copyout_send_right(which == 1 ? port : which == 2 ? host_port_for(host_port_object() == kHostPrivObject)
                                                                           : task_name_port(cpu.proc.pid), 17));
            return true;
        }
        if (which == 9) { // TASK_ACCESS_PORT: nothing sets one
            m.port_reply(0);
            return true;
        }
        if (which < 1 || which == 7 || which == 8 || which > 11) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        cpu.fault("task_get_special_port selector " + std::to_string(which) + " is not implemented",
                  cpu.pc() - 4, 0);
        return false;
    }

    if (port->kind == PortKind::Task && id == 3230) {
        // mach/mach_port.defs: mach_port_kernel_object is a skip in the kernel's
        // table (ipc_kobject.c: no routine, MIG_BAD_ID), but still in the library.
        m.begin(uint32_t(-303));
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3600) {
        // kern/thread_act.c thread_terminate_from_user: KERN_DENIED for a thread
        // that pthread manages, and thread_create makes no other here.
        m.begin(port->thread_object.lock() ? 53 : KERN_INVALID_ARGUMENT);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3433) {
        // mach/task.defs task_get_state, 21D61 libsystem_kernel 0x1cf56bb6c:
        // flavor and CountInOut. kern/task.c checks active before flavor.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = domain_->live_tasks.find(uint32_t(port->object));
        if (task == domain_->live_tasks.end() || task->second->exiting) m.begin(KERN_FAILURE);
        else if (get<uint32_t>(req, 32) != 15 || get<uint32_t>(req, 36) != 130) m.begin(KERN_INVALID_ARGUMENT);
        else {
            // arm64/machine_task.c machine_task_get_state: LP64 accepts only
            // ARM_DEBUG_STATE64 with exact count. task_debug is NULL until
            // task_set_state (still unsupported); XNU zeroes all 65 uint64_t.
            m.begin(KERN_SUCCESS);
            m.push(130u);
            m.push(std::array<uint32_t, 130>{});
        }
        return true;
    }
    if (port->kind == PortKind::Task && id == 3420) {
        // mach/task.defs task_policy_set, kern/task_policy.c.
        const auto flavor = get<uint32_t>(req, 32), count = get<uint32_t>(req, 36);
        if (count > 16 || req.size() != 40 + size_t(count) * 4 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (uint32_t(port->object) != cpu.proc.pid) {
            cpu.fault("task_policy_set of another task is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        // TASK_CATEGORY_POLICY: a task cannot change its own role on iOS. TASK_BASE_QOS_POLICY
        // (8), OVERRIDE (9), BASE_LATENCY (10), BASE_THROUGHPUT (11) are hints for the
        // timers and cores of the device. TASK_SUPPRESSION_POLICY (3) is for macOS.
        int32_t result = KERN_INVALID_ARGUMENT;
        if (flavor >= 8 && flavor <= 11 && count >= 2) {
            const auto latency = get<uint32_t>(req, 40), throughput = get<uint32_t>(req, 44);
            if ((!latency || (latency > 0xff0000u && latency <= 0xff0006u)) &&
                (!throughput || (throughput > 0xfe0000u && throughput <= 0xfe0006u))) result = KERN_SUCCESS;
        }
        m.begin(result);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3421) {
        // xnu-10002.81.5 mach/task.defs + mach_types.defs: task_policy_get,
        // CountInOut array[*:16] followed by the inout boolean get_default.
        if (req.size() != 44 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto flavor = get<uint32_t>(req, 32);
        const auto count = std::min<uint32_t>(get<uint32_t>(req, 36), 16);
        const auto defaults = get<uint32_t>(req, 40);
        const auto found = domain_->live_tasks.find(uint32_t(port->object));
        if (found == domain_->live_tasks.end() || found->second->exiting) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        auto& task = *found->second;
        const auto* control = task.kernel.entry(task.kernel.task_port_);
        if (!control || control->port != port) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        // kern/task_policy.c and mach/task_policy.h: TASK_CATEGORY_POLICY (1)
        // leaves count and get_default unchanged. Only the presented app has
        // an assigned role (TASK_FOREGROUND_APPLICATION); default is TASK_UNSPECIFIED.
        if (flavor != 1) {
            cpu.fault("task_policy_get flavor " + std::to_string(flavor) + " is not implemented", cpu.pc()-4, 0);
            return false;
        }
        if (!count) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(count);
        m.push<uint32_t>(!defaults && task.foreground_application ? 1 : 0);
        for (uint32_t i = 1; i < count; ++i) m.push<uint32_t>(0);
        m.push<uint32_t>(defaults);
        return true;
    }

    if (port->kind == PortKind::Task && id == 3410) {
        // xnu-10002.81.5 osfmk/mach/task.defs task_set_special_port:
        // one send descriptor, NDR, which. ipc_tt.c task_set_special_port_internal
        // replaces itk_debug_control and releases its old send right.
        if (req.size() != 52 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[39] != 0 || req[38] != 17) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto which = get<int32_t>(req, 48);
        if (which != 10) {
            cpu.fault("task_set_special_port selector " + std::to_string(which) + " is not implemented",
                      cpu.pc() - 4, 0);
            return false;
        }
        const auto name = get<uint32_t>(req, 28);
        auto* e = entry(name);
        if (name && name != UINT32_MAX && (!e || !e->port || e->port->kind != PortKind::Receive)) {
            cpu.fault("task_set_special_port with a non-ordinary send right is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        if (e) ++e->port->send_rights;
        if (debug_control_port_) release_send(*debug_control_port_);
        debug_control_port_ = e ? e->port : nullptr;
        debug_control_dead_ = name == UINT32_MAX;
        // msg_send holds a transferred send reference under the local name.
        // The task slot now owns the Port independently of that name.
        if (e) port_deallocate(task_port_, name);
        m.begin(KERN_SUCCESS);
        return true;
    }

    // xnu-10002.81.5 osfmk/mach/task.defs: subsystem 3400, task_info 3405.
    // osfmk/kern/task.c TASK_DYLD_INFO and mach/task_info.h (pack 4):
    // legacy count 4, current count 5; { uint64 addr, uint64 size, int format }.
    if ((port->kind == PortKind::Task || port->kind == PortKind::TaskName) &&
        id == 3405 && get<int32_t>(req, 32) == 2) {
        // xnu-10002.81.5 task.c::task_info_from_user accepts task name
        // rights. TASK_EVENTS_INFO clamps its eight signed words at INT32_MAX.
        constexpr uint32_t words = 8;
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto it = domain_->live_tasks.find(uint32_t(port->object));
        if (get<uint32_t>(req, 36) < words || it == domain_->live_tasks.end()) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        const auto& events = it->second->task_events;
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(words);
        const auto push = [&](uint64_t value) { m.push<int32_t>(int32_t(std::min<uint64_t>(value, INT32_MAX))); };
        push(events.faults.load(std::memory_order_relaxed));
        // Memory is backed by the host's VM. There is no guest pager or
        // guest fault-driven copy-on-write, and no guest CPU dispatcher.
        push(0); // pageins
        push(0); // cow_faults
        push(events.messages_sent);
        push(events.messages_received);
        push(events.syscalls_mach.load(std::memory_order_relaxed));
        push(events.syscalls_unix.load(std::memory_order_relaxed));
        push(0); // csw
        return true;
    }
#ifdef _WIN32
    if (id == 3405 && (port->kind == PortKind::Task || port->kind == PortKind::TaskName) && task_statistics(port, m)) return true;
    if (port->kind == PortKind::Task && id == 3402) return task_threads(cpu, m, answer), true;
    if (port->kind == PortKind::Task && (id == 3403 || id == 3404)) return registered_ports(cpu, id, m, answer), true;
    if ((port->kind == PortKind::Task && id >= 3413 && id <= 3415) ||
        (port->kind == PortKind::Thread && id >= 3613 && id <= 3615))
        return exception_ports(port, id, m), true;
    if (id == 4808) {
        // mach_vm.defs requires vm_map_read_t. XNU ipc_tt.c::convert_port_to_map_read
        // yields VM_MAP_NULL for non-task kobjects and task-name rights.
        // vm_user.c::mach_vm_read_overwrite rejects that map before copying.
        if (req.size() != 56 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (port->kind != PortKind::Task) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (port->object != cpu.proc.pid) {
            cpu.fault("mach_vm_read_overwrite between tasks is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        // vm/vm_user.c mach_vm_read_overwrite: copyin and overwrite
        // need only the referenced map and the caller's map (both self).
        if (get<uint64_t>(req, 40) > 32 * 1024) { // beyond the small kernel buffer path
            OutsideIpc outside(ipc);
            return vm_query(cpu, id, m);
        }
    }
    if (port->kind == PortKind::Task && id / 100 == 48 && vm_query(cpu, id, m)) return true;
    if (port->kind == PortKind::Thread && id == 3612) return thread_statistics(port, m), true;
#endif
    const auto task_flavor = get<int32_t>(req, 32);
    const bool vm_info = task_flavor == 22 || task_flavor == 23;
    if (id == 3405 && (port->kind == PortKind::Task || ((vm_info || task_flavor == 15) && port->kind == PortKind::TaskName))) {
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto flavor = get<int32_t>(req, 32);
        const auto count = get<uint32_t>(req, 36);
        // xnu-10002.81.5 osfmk/kern/task.c, case TASK_AUDIT_TOKEN.
        // osfmk/mach/task_info.h defines the count in units of natural_t.
        if (flavor == 15) {
            auto token = cpu.proc.audit_token;
            const auto job = domain_->jobs.find(uint32_t(port->object));
            if (port->kind == PortKind::TaskName && job != domain_->jobs.end()) token = job->second.audit_token;
            if (count < token.size() || (port->kind == PortKind::TaskName && job == domain_->jobs.end())) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(uint32_t(token.size()));
            for (auto word : token) m.push<uint32_t>(word);
            return true;
        }
        if (vm_info) {
            // xnu-10002.81.5 osfmk/kern/task.c TASK_VM_INFO / TASK_VM_INFO_PURGEABLE and
            // mach/task_info.h struct task_vm_info: fill up to the caller's
            // revision (counts in natural_t), report the revision filled.
            // Old iOS SDK callers have revision caps to protect short buffers.
            // #pragma pack(4): 356 bytes = 89 natural_t; rev0 ends after
            // compressed_lifetime (144 bytes = 36).
            constexpr uint32_t rev6 = 89, rev5 = rev6 - 2, rev4 = rev5 - 1, rev3 = rev4 - 2,
                               rev2 = rev3 - 42, rev1 = rev2 - 4, rev0 = rev1 - 2;
            const auto it = domain_->live_tasks.find(uint32_t(port->object));
            if (it == domain_->live_tasks.end()) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            Process& task = *it->second;
            uint32_t want = std::min(count, rev6);
            if (cpu.proc.executable_platform == 2 && cpu.proc.executable_sdk) {
                const auto sdk = cpu.proc.executable_sdk >> 16;
                if (sdk <= 12) want = std::min(want, rev2);
                else if (sdk <= 15) want = std::min(want, rev5);
            }
            if (want < rev0) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            // vm_map_adjusted_size excludes the shared region. Private sparse
            // reservations increase virtual size; only touched pages enter
            // their internal ledger. No guest swap or compressor.
            // task.c TASK_VM_INFO drops the task lock to read the map.
            // The calling thread pins its own task. Foreign live_tasks
            // pointers are only valid under IPC.
            GuestMemory::TaskUsage usage;
            if (&task == &cpu.proc) {
                uint64_t version;
                {
                    OutsideIpc outside(ipc);
                    version = task.mem.map_version();
                    usage = task.mem.task_usage();
                }
                const auto live = domain_->live_tasks.find(task.pid);
                if (live == domain_->live_tasks.end() || live->second != &task) {
                    m.begin(KERN_INVALID_ARGUMENT);
                    return true;
                }
                // An IOSurface mapping may have appeared or disappeared.
                // Never combine a pre-change map with the new surface ledger.
                // Fall back once under IPC so a busy map cannot starve us.
                if (want >= rev1 && version != task.mem.map_version()) usage = task.mem.task_usage();
            } else {
                usage = task.mem.task_usage();
            }
            const auto [internal, external, regions, virtual_size] = usage;
            SurfaceLedger surfaces;
            if (want >= rev1 && !surface_ledger(*domain_, task.pid, surfaces)) {
                m.begin(KERN_FAILURE);
                return true;
            }
            const uint64_t footprint = surfaces.task_footprint(internal);
            if (want >= rev1) task.observe_footprint(footprint);
            std::vector<uint8_t> info(rev6 * 4, 0);
            auto at = [&](size_t offset, auto value) { std::memcpy(info.data() + offset, &value, sizeof value); };
            at(0, virtual_size);
            at(8, int32_t(regions));
            at(12, int32_t(GuestMemory::kPage));
            at(16, internal + external);   // resident_size
            at(24, internal + external);   // resident_size_peak (current; no history kept)
            at(48, internal); at(56, internal);
            at(64, external); at(72, external);
            if (flavor == 23 || want >= rev3) {
                GuestMemory::VmPageCounts pages;
                if (!task.mem.count_purgeable_pages(pages)) { m.begin(KERN_FAILURE); return true; }
                if (flavor == 23) {
                    at(96, pages.volatile_pmap);
                    at(104, pages.volatile_resident);
                    at(112, pages.volatile_virtual);
                }
                at(176, int64_t(pages.ledger_nonvolatile) + surfaces.nonvolatile[0]);
                at(192, int64_t(pages.ledger_volatile) + surfaces.other[0]);
                // task_info.h rev3 exports network, media, graphics and neural.
                for (size_t tag = 2; tag <= 5; ++tag) {
                    const size_t offset = 208 + (tag - 2) * 32;
                    at(offset, surfaces.nonvolatile[tag] + pages.tagged_footprint[tag]);
                    at(offset + 16, surfaces.other[tag] + pages.tagged_nofootprint[tag]);
                }
            }
            uint32_t filled = rev0;
            if (want >= rev1) { at(144, footprint); filled = rev1; }
            if (want >= rev2) {
                at(152, uint64_t(0));
                at(160, uint64_t(task.map_limit()));
                filled = rev2;
            }
            if (want >= rev3) { at(168, int64_t(task.peak_footprint)); filled = rev3; }
            if (want >= rev4) {
                // xnu-10002.81.5 task.c TASK_VM_INFO_REV4_COUNT queries the
                // target task, including its dirty tracking and surface ledger.
                at(336, task.kernel.available_memory(footprint));
                filled = rev4;
            }
            if (want >= rev5) filled = rev5; // decompressions: 0, no compressor
            if (want >= rev6) filled = rev6; // ledger_swapins: 0, no guest swap
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(filled);
            for (size_t i = 0; i < size_t(filled) * 4; ++i) m.push<uint8_t>(info[i]);
            return true;
        }
        if (flavor == 13) { // TASK_SECURITY_TOKEN: the effective user and group, as in the audit token
            if (count < 2) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(2);
            m.push<uint32_t>(cpu.proc.audit_token[1]);
            m.push<uint32_t>(cpu.proc.audit_token[2]);
            return true;
        }
        if (flavor == 12) { m.begin(count < 5 ? KERN_INVALID_ARGUMENT : 28); return true; } // TASK_SCHED_FIFO_INFO: KERN_INVALID_POLICY
        if (flavor == 27 || (flavor >= 29 && flavor <= 31)) { m.begin(46); return true; } // of development kernels: KERN_NOT_SUPPORTED
        // TASK_SCHED_INFO, and what task_info does not know.
        if (flavor <= 0 || flavor == 8 || flavor == 9 || flavor == 14 || flavor == 24 || flavor > 31) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (flavor != 17) {
            cpu.fault("task_info flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        if (count < 4) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(count >= 5 ? 5 : 4);
        m.push<uint64_t>(dyld_info_address);
        m.push<uint64_t>(dyld_info_size);
        if (count >= 5) m.push<int32_t>(1); // TASK_DYLD_ALL_IMAGE_INFO_64
        return true;
    }

    if (port->kind == PortKind::Host && id == 204) {
        // xnu-10002.81.5 mach/mach_host.defs::host_processor_info.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto flavor = get<int32_t>(req, 32);
        const unsigned slots = host_cpus();
        std::vector<uint32_t> words;
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[host_processor_info] flavor=%d slots=%u\n", flavor, slots);
        if (flavor == 1) { // PROCESSOR_BASIC_INFO, mach/processor_info.h
            for (unsigned i = 0; i < slots; ++i)
                words.insert(words.end(), {0x0100000c, 2, 1, i, uint32_t(i == 0)});
#if defined(_WIN32)
        } else if (flavor == 2) { // PROCESSOR_CPU_LOAD_INFO
            if (!processor_load(slots, words)) { m.begin(KERN_FAILURE); return true; }
#endif
        } else if (flavor == 2 || flavor == 0x10000003 || flavor == 0x10000004) {
            // mach/arm/processor_info.h, CPU_STAT and CPU_STAT64 exception counters.
            cpu.fault("host_processor_info flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        } else {
            m.begin(KERN_FAILURE); // arm/cpu_common.c::cpu_info_count
            return true;
        }
        m.begin_complex(1);
        const auto bytes = uint32_t(words.size() * sizeof(uint32_t));
        MachMessage::Ool array{m.reply.size(), std::vector<uint8_t>(bytes)};
        std::memcpy(array.data.data(), words.data(), bytes);
        m.push<uint64_t>(0);
        m.push<uint32_t>(0x01000100); // mach/message.h: virtual-copy OOL descriptor
        m.push(bytes);
        answer.ool.push_back(std::move(array));
        m.ndr();
        m.push<uint32_t>(slots);
        m.push<uint32_t>(uint32_t(words.size()));
        return true;
    }
    if (port->kind == PortKind::Host && (id == 216 || id == 219)) {
        // mach_host.defs host_statistics: NDR, flavor, output word capacity.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto flavor = get<int32_t>(req, 32);
        const bool vm64 = id == 219 && flavor == 4;
        if (id == 216 && flavor == 4) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (flavor == 1) { // HOST_LOAD_INFO: avenrun[3] and mach_factor[3]
            if (get<uint32_t>(req, 36) < 6) { m.begin(KERN_FAILURE); return true; }
            sample_load_average(*domain_, cpu.GetCNTPCT());
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(6);
            for (const auto v : domain_->mach_load) m.push<uint32_t>(v);
            for (const auto v : domain_->mach_factor) m.push<uint32_t>(v);
            return true;
        }
        // host_statistics64 knows HOST_VM_INFO64 (4) and HOST_EXTMOD_INFO64 (5) and
        // passes the rest on; host_statistics HOST_EXPIRED_TASK_INFO (6) and the
        // zone figures of development kernels.
        if (flavor <= 0 || flavor > 9) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (flavor == 3) { // mach/host_info.h HOST_CPU_LOAD_INFO
            // xnu-10002.81.5 kern/host.c::host_statistics adds every processor's
            // four 32-bit tick counters. host_statistics64 falls back to that
            // same implementation and returns the same four-word structure.
            if (get<uint32_t>(req, 36) < 4) { m.begin(KERN_FAILURE); return true; }
#if defined(_WIN32)
            auto& cache = domain_->cpu_stats_cache;
            const bool rate_limit = !cpu.proc.static_trust.value_or(false);
            auto reply = [&](const auto& ticks) {
                m.begin(KERN_SUCCESS);
                m.push<uint32_t>(4);
                for (unsigned state = 0; state < 4; ++state) m.push<uint32_t>(ticks[state]);
            };
            if (rate_limit) {
                // host.c::rate_limit_host_statistics: one shared cache for this
                // flavor, independent of VM revisions; 2..10 samples per second.
                const auto now = std::chrono::steady_clock::now();
                if (!cache.valid || now - cache.window >= std::chrono::seconds(1)) {
                    cache.window = now;
                    cache.requests = 0;
                    cache.limit = 2 + unsigned(cpu.GetCNTPCT() % 9);
                    cache.valid = false;
                }
                if (cache.requests >= cache.limit && cache.valid) { reply(cache.words); return true; }
                ++cache.requests;
            }
            std::vector<uint32_t> per_cpu;
            if (!processor_load(host_cpus(), per_cpu)) { m.begin(KERN_FAILURE); return true; }
            std::array<uint32_t, 4> ticks{};
            for (size_t i = 0; i < per_cpu.size(); ++i) ticks[i % ticks.size()] += per_cpu[i];
            // processor_load uses the same real Windows logical-CPU counters
            // as host_processor_info, in 10 ms ticks. Unsigned addition keeps
            // XNU's 32-bit wraparound; processor.c leaves NICE at zero.
            if (rate_limit) {
                std::copy(ticks.begin(), ticks.end(), cache.words.begin());
                cache.valid = true;
            }
            reply(ticks);
            return true;
#else
            cpu.fault("host_statistics HOST_CPU_LOAD_INFO is not implemented on this host", cpu.pc() - 4, 0);
            return false;
#endif
        }
        if (flavor == 2 || vm64) {
            // xnu-10002.81.5 kern/host.c::host_statistics HOST_VM_INFO.
            // Revisions end after hits, purges and speculative_count.
            const auto capacity = get<uint32_t>(req, 36);
            if (capacity < (vm64 ? 24u : 12u)) { m.begin(KERN_FAILURE); return true; }
            const uint32_t filled = vm64 ? (capacity >= 38 ? 38 : 24) : capacity >= 15 ? 15 : capacity >= 14 ? 14 : 12;
            // ipc_kobject.c ipc_kobject_server: the copied request and
            // destination survive the call. msg_send rechecks the reply
            // right after rejoining IPC. Never hold IPC while waiting for
            // the sampler, scanning pages or freeing the accounting maps.
            OutsideIpc outside(ipc);
            std::lock_guard sample(domain_->vm_statistics);
            // host.c::rate_limit_host_statistics keeps one sampling window
            // per revision, shared across non-platform tasks.
            auto& cache = domain_->vm_stats_cache[vm64 ? (filled == 24 ? 3 : 4) : filled == 12 ? 0 : filled == 14 ? 1 : 2];
            const bool rate_limit = !cpu.proc.static_trust.value_or(false);
            auto reply = [&](const auto& words) {
                m.begin(KERN_SUCCESS);
                m.push<uint32_t>(filled);
                for (uint32_t i = 0; i < filled; ++i) m.push<uint32_t>(words[i]);
            };
            if (rate_limit) {
                const auto now = std::chrono::steady_clock::now();
                if (!cache.valid || now - cache.window >= std::chrono::seconds(1)) {
                    cache.window = now;
                    cache.requests = 0;
                    cache.limit = 2 + unsigned(cpu.GetCNTPCT() % 9);
                    cache.valid = false;
                }
                if (cache.requests >= cache.limit && cache.valid) { reply(cache.words); return true; }
                ++cache.requests;
            }
            // host.c::host_statistics_from_user only serves a cached reply
            // after the revision-specific request limit above is reached.
            std::array<uint64_t, 15> counts{};
            uint64_t external = 0;
            if (!domain_->count_vm(counts, external, cpu.proc.mem)) { m.begin(KERN_FAILURE); return true; }
            std::array<uint32_t, 38> words{};
            if (vm64) {
                // xnu-10002.81.5 mach/vm_statistics.h and kern/host.c::vm_stats:
                // rev0 uses 64-bit event counters, including purges before purgeable_count.
                for (unsigned i = 0; i < 4; ++i) words[i] = uint32_t(counts[i]);
                for (unsigned i = 4; i < 12; ++i)
                    std::memcpy(&words[4 + 2 * (i - 4)], &counts[i], sizeof(uint64_t));
                std::memcpy(&words[20], &counts[13], sizeof(uint64_t));
                words[22] = uint32_t(counts[12]);
                words[23] = uint32_t(counts[14]);
                // This VM has no compressed pager, swap or throttled queues.
                // Shared file/cache views are external, private host commits internal.
                words[34] = uint32_t(external);
                words[35] = uint32_t(counts[1] - external);
            } else {
                for (uint32_t i = 0; i < filled; ++i)
                    words[i] = uint32_t(std::min<uint64_t>(counts[i], UINT32_MAX));
            }
            if (rate_limit) { cache.words = words; cache.valid = true; }
            reply(words);
            return true;
        }
        cpu.fault(std::string(id == 219 ? "host_statistics64 flavor " : "host_statistics flavor ") + std::to_string(flavor) +
                  " count " + std::to_string(get<uint32_t>(req, 36)) + " is not implemented", cpu.pc() - 4, 0);
        return false;
    }
    if (port->kind == PortKind::Host && id == 217) {
        // xnu-10002.81.5 mach/mach_host.defs host_request_notification:
        // received send-once descriptor followed by NDR and host_flavor_t.
        if (req.size() != 52 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 18 || req[39] != 0) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto type = get<uint32_t>(req, 48), name = get<uint32_t>(req, 28);
        auto* e = entry(name);
        if (!e || !e->send_once || !e->port || !e->port->active) {
            m.begin(20); // host_notify.c: KERN_INVALID_CAPABILITY
            return true;
        }
        auto notify = e->port;
        if (!--e->send_once && !e->send_refs && !e->receive) {
            delete_name_request(*e);
            space_.erase(name);
        }
        if (type >= domain_->calendar_requests.size()) {
            // MIG error cleanup releases the copied-in send-once right.
            send_name_notification(notify, 71, 0);
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        if (!register_calendar_notification(cpu, notify, type)) return false;
        m.begin(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::Host && id == 201) {
        // mach/mach_host.defs host_kernel_version: kernel_version_t is
        // c_string[*:512]. 21D61 libsystem_kernel 0x1cf560408..440 checks
        // the count at +40 and rounded payload length after +44.
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        static_assert(sizeof kKernelVersion <= 512);
        m.begin(KERN_SUCCESS);
        m.push(0u);
        m.push(uint32_t(sizeof kKernelVersion));
        const auto at = m.reply.size();
        m.reply.resize(at + ((sizeof kKernelVersion + 3) & ~size_t(3)));
        std::memcpy(m.reply.data() + at, kKernelVersion, sizeof kKernelVersion);
        return true;
    }
    if (port->kind == PortKind::Host && id == 200) {  // host_info(host, flavor, host_info_out[], *count)
        const int32_t flavor = get<int32_t>(req, 32);
        const uint32_t count = get<uint32_t>(req, 36);
        std::vector<int32_t> out;
        const unsigned n = host_cpus();
        switch (flavor) {
        case 1: {  // HOST_BASIC_INFO: max_cpus avail_cpus memory_size cpu_type cpu_subtype cpu_threadtype
                   //                 physical_cpu physical_cpu_max logical_cpu logical_cpu_max max_mem(u64)
            const uint64_t max_mem = uint64_t(6) << 30;
            out = {int32_t(n), int32_t(n), int32_t(0x80000000u), 0x0100000C /* CPU_TYPE_ARM64 */,
                   2 /* CPU_SUBTYPE_ARM64E */, 0, int32_t(n), int32_t(n), int32_t(n), int32_t(n),
                   int32_t(uint32_t(max_mem)), int32_t(uint32_t(max_mem >> 32))};
            if (count < 12) out.resize(5);  // HOST_BASIC_INFO_OLD_COUNT
            break;
        }
        case 3:  // HOST_SCHED_INFO: min_timeout (ms), min_quantum (ms)
            out = {1, 10};
            break;
        case 5:  // HOST_PRIORITY_INFO: kernel system server user depress idle minimum maximum
            out = {95, 81, 63, 31, 0, 0, 0, 127};
            break;
        case 11: // HOST_CAN_HAS_DEBUGGER: pexpert/arm/pe_init.c PE_i_can_has_debugger
            // returns debug_enabled, false on a production-fused device booted
            // without a debug boot-arg (kern.bootargs is empty here).
            out = {0};
            break;
        case 12: // xnu-10002.81.5 kern/host.c HOST_PREFERRED_USER_ARCH
            // iPhone uses the boot processor's slot_type and slot_subtype.
            out = {0x0100000c, 2}; // CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E
            break;
        case 7: case 8: // HOST_MACH_MSG_TRAP, HOST_SEMAPHORE_TRAPS: nothing to say
            break;
        case 4: // HOST_RESOURCE_SIZES
            m.begin(count < 5 ? KERN_FAILURE : KERN_INVALID_ARGUMENT);
            return true;
        case 10: case 13: case 14: case 15: case 16: // these exist, but for no application
            cpu.fault("host_info flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        default:
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        if (count < out.size()) {
            m.begin(KERN_FAILURE);
            m.push<uint32_t>(0);
            return true;
        }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(uint32_t(out.size()));
        for (int32_t v : out) m.push(v);
        return true;
    }

    // xnu-10002.81.5 IOUserClient.cpp is_io_registry_get_root_entry:
    // gRegistryRoot is a distinct object above all plane roots. Only the
    // identity is static; registry_entry_port keeps the port in the domain.
    static const DeviceTreeEntry registry_root{};
    if (port->kind == PortKind::MainDevice && id == 2827) {
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) m.begin(MIG_BAD_ARGUMENTS);
        else m.port_reply(copyout_send_right(registry_entry_port(*domain_, registry_root), 17));
        return true;
    }
    // IOUserClient.cpp is_io_registry_entry_create_iterator from that root
    // iterates the same plane as is_io_registry_create_iterator (IOKit 0x190891938).
    // is_io_registry_entry_get_child_iterator (2813) has no options: one level.
    const bool from_root = port->kind == PortKind::RegistryEntry && port->registry_entry == &registry_root;
    const bool root_children = from_root && id == 2813;
    if (from_root && id != 2833 && !root_children) {
        cpu.fault("unsupported registry root operation " + std::to_string(id), cpu.pc() - 4, 0);
        return false;
    }
    if ((port->kind == PortKind::MainDevice && id == 2806) || from_root) {
        // xnu-10002.81.5 device/device.defs io_registry_create_iterator.
        // 21D61 IOKit 0x190890398..0x1908903b0 puts options after the
        // four-byte-padded variable io_name_t (c_string[*:128]).
        const auto count = get<uint32_t>(req, 36);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) ||
            !count || count > 128 || req.size() != (root_children ? 40 : 44) + ((count + 3) & ~3u) ||
            !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string plane(reinterpret_cast<const char*>(req.data() + 40));
        const auto options = root_children ? 0 : get<uint32_t>(req, req.size() - 4);
        if (plane == "IOService" && !(options & ~3u)) {
            // From the registry root as below. Its child in this plane is the
            // platform's nub, and IODTPlatformExpert::processTopLevel makes
            // nubs of the device tree but for its excludeList. The drivers and
            // IOResources are left out: no entry of the walk stands for them.
            // libMobileGestalt looks for devices by the digest of their names
            // (0x1a118b1dc).
            auto iterator = std::make_shared<Port>();
            iterator->kind = PortKind::IOIterator;
            const auto& top = platform_root(*domain_, cpu.proc.opts.display.hardware_model[0]
                                                          ? cpu.proc.opts.display.hardware_model : "D84AP");
            auto walk = [&](auto& self, const DeviceTreeEntry& entry) -> void {
                iterator->io_registry_walk.push_back(&entry);
                if (options & 1)
                    for (const auto& child : entry.children) {
                        if (service_child(entry, *child)) self(self, *child);
                    }
            };
            if (!(options & 2)) walk(walk, top);
            m.port_reply(copyout_send_right(iterator, 17));
            return true;
        }
        if (plane != "IODeviceTree") {
            cpu.fault("io_registry_create_iterator unsupported plane " + plane +
                      " options " + std::to_string(options), cpu.pc() - 4, 0);
            return false;
        }
        if (domain_->device_tree) {
            // IORegistryIterator::iterateOver(plane, options) starts at the
            // registry root, whose one child in this plane is the device tree
            // root. Flat: that child; kIORegistryIterateRecursively (1):
            // getNextObjectRecursive, preorder; kIORegistryIterateParents (2):
            // the root has no parents.
            if (options & ~3u) {
                cpu.fault("io_registry_create_iterator options " + std::to_string(options), cpu.pc() - 4, 0);
                return false;
            }
            auto iterator = std::make_shared<Port>();
            iterator->kind = PortKind::IOIterator;
            if (!(options & 2)) {
                auto walk = [&](auto& self, const DeviceTreeEntry& entry) -> void {
                    iterator->io_registry_walk.push_back(&entry);
                    if (options & 1)
                        for (const auto& child : entry.children) self(self, *child);
                };
                walk(walk, domain_->device_tree->root());
            }
            m.port_reply(copyout_send_right(iterator, 17));
            return true;
        }
        // No firmware device tree was imported at boot. IORegistryIterator::
        // iterateOver rejects a null plane before processing options.
        // IOUserClient.cpp is_io_registry_create_iterator maps NULL to BadArgument.
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] absent plane %s options=%u\n", plane.c_str(), options);
        m.begin(int32_t(0xe00002c2u));
        return true;
    }
    if (port->kind == PortKind::MainDevice && id == 2809) {
        // xnu-10002.81.5 device/device.defs io_registry_entry_from_path:
        // io_string_t is c_string[*:512]. 21D61 IOKit 0x190825444..0x190825478
        // places the offset/count at 32/36 and the padded path at 40.
        const auto count = get<uint32_t>(req, 36);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) ||
            !count || count > 512 || req.size() != 40 + ((count + 3) & ~3u) ||
            !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string path(reinterpret_cast<const char*>(req.data() + 40));
        constexpr std::string_view resources = "IOService:/IOResources/";
        if (path.starts_with(resources)) {
            const auto child = path.substr(resources.size());
            // xnu-10002.81.5 IOService::setPlatform attaches IOResources to
            // the service root. IORegistryEntry::fromPath returns NULL when a
            // component has no child. is_io_registry_entry_from_path returns
            // KERN_SUCCESS and the corresponding (possibly null) send right.
            if (!child.empty() && child.find_first_of("/@:") == std::string::npos) {
                auto match = resource_child(*domain_, child);
                if (cpu.proc.opts.trace_kernel)
                    std::fprintf(stderr, "[registry] %s %s\n", match ? "found" : "absent", path.c_str());
                m.port_reply(match ? copyout_send_right(match, 17) : 0);
                return true;
            }
        }
        if (path == "IOService:/") {
            // xnu-10002.81.5 IORegistryEntry::fromPath: a leading '/' starts at
            // gRegistryRoot->getChildEntry(plane). In IOService that is the
            // first child, gRootNub: StartIOKit attaches it (IOService::attach
            // with no provider) before setPlatform attaches IOResources.
            const auto& root = platform_root(*domain_, cpu.proc.opts.display.hardware_model[0]
                                                           ? cpu.proc.opts.display.hardware_model : "D84AP");
            if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] found %s (%s)\n", path.c_str(), root.global_name.c_str());
            m.port_reply(copyout_send_right(registry_entry_port(*domain_, root), 17));
            return true;
        }
        if (path.starts_with("IOPower:")) {
            // IOService::initialize makes the power plane before any driver
            // starts, so the plane exists; this IOService tree has no power
            // root domain attached in it (as for kern.willshutdown), and
            // IORegistryEntry::fromPath returns NULL for a missing child.
            // IORegisterForSystemPower asks for :/IOPowerConnection/IOPMrootDomain
            // and returns IO_OBJECT_NULL to its caller without it.
            if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] absent %s\n", path.c_str());
            m.port_reply(0);
            return true;
        }
        if (!path.starts_with("IODeviceTree:")) {
            cpu.fault("io_registry_entry_from_path unsupported plane for " + path, cpu.pc() - 4, 0);
            return false;
        }
        // IODeviceTreeSupport.cpp creates this plane when importing an Apple
        // device tree. Without one IORegistryEntry::fromPath returns NULL for
        // the missing plane; is_io_registry_entry_from_path returns success
        // with a null right for anything it does not find.
        const std::string board = cpu.proc.opts.display.hardware_model[0] ? cpu.proc.opts.display.hardware_model : "D84AP";
        const auto* product = !domain_->device_tree && (path == "IODeviceTree:/product" || path == "IODeviceTree:/product/audio")
                                  ? graphics_product(*domain_, board) : nullptr;
        const auto* found = domain_->device_tree ? domain_->device_tree->from_path(std::string_view(path).substr(13))
                            : path == "IODeviceTree:/product" ? product
                            : product && !product->children.empty() ? product->children.front().get()
                            : path == "IODeviceTree:/chosen" ? virtual_chosen(*domain_, board)
                                : nullptr;
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] %s %s\n", found ? "found" : "absent", path.c_str());
        m.port_reply(found ? copyout_send_right(registry_entry_port(*domain_, *found), 17) : 0);
        return true;
    }
    const bool service = port->kind == PortKind::IOAccelerator || port->kind == PortKind::IOMedia || port->kind == PortKind::KeyStore ||
                         port->kind == PortKind::IOAudio2Device || port->kind == PortKind::MobileFramebuffer ||
                         port->kind == PortKind::CaptureDriver || port->kind == PortKind::VideoToolboxDriver || port->kind == PortKind::IOSurfaceRoot;
    if ((service || port->kind == PortKind::RegistryEntry) && id == 2871) {
        // device.defs io_registry_entry_get_registry_entry_id (IOUserClient.cpp:3593).
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto number = registry_entry_id(*domain_, port);
        m.begin(KERN_SUCCESS);
        m.push<uint64_t>(number);
        return true;
    }
    if (port->kind == PortKind::IOAccelerator && id == 2888) {
        // io_registry_entry_get_properties_bin_buf, laid out as below: the properties that this driver publishes.
        if (req.size() != 48 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        CfValue table = CfValue::dictionary();
        for (const char* key : {"MetalPluginName", "MetalPluginClassName", "IOGLESMetalBundleName"})
            table.set(key, CfValue::text(accelerator_property(key)));
        std::vector<uint8_t> serialized;
        encode_osserialize_binary(table, serialized);
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] IOAcceleratorES properties\n");
        return bin_buf_reply(serialized, get<uint64_t>(req, 32), get<uint64_t>(req, 40));
    }
    const bool platform_nub = port->kind == PortKind::RegistryEntry && !port->registry_entry->parent;
    if (port->kind == PortKind::RegistryEntry && (id == 2810 || id == 2843 || id == 2854 || id == 2800)) {
        // device.defs io_registry_entry_get_name / _get_name_in_plane. The
        // reply io_name_t (21D61 IOKit 0x190810908): offset at 36, count
        // with the NUL at 40 (at most 128), the text at 44 padded to four.
        const auto& entry = *port->registry_entry;
        // xnu-10002.81.5 device.defs io_object_get_class also returns
        // io_name_t. IOUserClient.cpp::is_io_object_get_class copies the
        // metaclass name, independent of getName() and the board model.
        // IODeviceTreeSupport.cpp::MakeReferenceTable (line 436) allocates
        // an IOService for each raw node. The root alone is replaced by
        // the platform nub here. Matched drivers have separate service ports.
        std::string name = id == 2800 ? (platform_nub ? "IOPlatformExpertDevice" : "IOService") : entry.global_name;
        // xnu-10002.81.5 osfmk/device/device.defs slot 43. The 21D61
        // IORegistryEntryGetNameInPlane stub sends 0xb1b and expects 0xb7f.
        if (id == 2843 || id == 2854) {
            const auto count = get<uint32_t>(req, 36);
            if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) || !count || count > 128 ||
                req.size() != 40 + ((count + 3) & ~3u) || !std::memchr(req.data() + 40, 0, count)) {
                m.begin(MIG_BAD_ARGUMENTS);
                return true;
            }
            // getName(plane): the plane's name for the entry; an empty plane
            // is getName(). Only the device tree root differs, in its plane.
            const std::string plane(reinterpret_cast<const char*>(req.data() + 40));
            // IOUserClient.cpp is_io_registry_entry_get_name_in_plane
            // passes NULL for an unknown plane. IORegistryEntry::getName
            // falls back to gIONameKey when there is no plane override.
            if (id == 2854) {
                // xnu-10002.81.5 IOUserClient.cpp:3567. MakeReferenceTable
                // sets a global location (unit-string or reg), with no
                // per-plane override. Missing is distinct from empty.
                if (!entry.location) {
                    m.begin(int32_t(0xe00002f0u)); // kIOReturnNotFound
                    return true;
                }
                name = entry.location->c_str();
            } else if (plane == "IODeviceTree") name = entry.name;
        } else if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (name.size() > 127) name.resize(127); // strncpy into io_name_t
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(0);
        m.push(uint32_t(name.size() + 1));
        const auto at = m.reply.size();
        m.reply.resize(at + ((name.size() + 1 + 3) & ~size_t(3)));
        std::memcpy(m.reply.data() + at, name.data(), name.size());
        return true;
    }
    if (port->kind == PortKind::IOIterator && (id == 2802 || id == 2803 || id == 2834)) {
        // device/device.defs io_iterator_next/reset; IOUserClient.cpp
        // is_io_iterator_next returns kIOReturnNoDevice when copyNextObject is null.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else if (id == 2834) {
            // xnu-10002.81.5 device/device.defs io_iterator_is_valid,
            // IOUserClient.cpp is_io_iterator_is_valid: iter->isValid().
            // These iterators walk fixed snapshots. Exhaustion is not invalidation.
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(1);
        } else if (id == 2803) {
            // IOServiceUserNotification::reset does not refill its set.
            if (!port->io_iterator_notification) port->io_iterator_next = 0;
            port->io_registry_next = 0;
            m.begin(KERN_SUCCESS);
        } else if (port->io_registry_next < port->io_registry_walk.size()) {
            const auto* next = port->io_registry_walk[port->io_registry_next++];
            m.port_reply(copyout_send_right(registry_entry_port(*domain_, *next), 17));
        } else if (port->io_iterator_next < port->io_iterator_matches.size()) {
            m.port_reply(copyout_send_right(port->io_iterator_matches[port->io_iterator_next++], 17));
        } else m.begin(int32_t(0xe00002c0u));
        return true;
    }
    if (port->kind == PortKind::MainDevice && (id == 2880 || id == 2881)) {
        // xnu-10002.81.5 device/device.defs io_service_get_matching_service_bin,
        // device_types.h io_struct_inband_t. 21D61 IOKit 0x190819bc0..0x190819bdc
        // copies the payload to +36 and puts the byte count at +32.
        const auto count = get<uint32_t>(req, 32);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || count > 4096 || req.size() != 36 + ((count + 3) & ~3u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        // IOUserClient.cpp::internal_io_service_get_matching_service invokes
        // OSUnserializeXML (also accepts the binary encoding), then requires an
        // OSDictionary. Support the single class predicate from IOServiceMatching.
        constexpr int32_t bad_argument = int32_t(0xe00002c2u), not_found = int32_t(0xe00002f0u); // IOReturn.h
        std::string fields[2], why;
        const auto parsed = class_matching(req, 36, 36 + count, fields, why);
        if (parsed == Matching::bad) { m.begin(bad_argument); return true; }
        const auto matches = parsed == Matching::unsupported || parsed == Matching::none
                                 ? std::vector<std::shared_ptr<Port>>{} : matching_services(*domain_, fields[0], fields[1]);
        // IOService::copyMatchingService: the first of them.
        const auto match = matches.empty() ? nullptr : matches.front();
        if (parsed == Matching::unsupported || (parsed == Matching::partial && match)) {
            cpu.fault("io_service_get_matching_service_bin unsupported " + why, cpu.pc() - 4, 0);
            return false;
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] %s %s %s\n", match ? "found" : "absent",
                         parsed == Matching::none ? why.c_str() : fields[0].c_str(), fields[1].c_str());
        if (id == 2881) {
            // IOUserClient.cpp::internal_io_service_get_matching_services
            // wraps IOService::getMatchingServices in a new IOUserIterator.
            auto iterator = std::make_shared<Port>();
            iterator->kind = PortKind::IOIterator;
            iterator->io_iterator_matches = matches;
            m.port_reply(copyout_send_right(iterator, 17 /* MACH_MSG_TYPE_PORT_SEND */));
        } else if (match) m.port_reply(copyout_send_right(match, 17));
        else m.begin(not_found);
        return true;
    }
    if ((port->kind == PortKind::IOAccelerator || port->kind == PortKind::RegistryEntry || port->kind == PortKind::IOMedia ||
         port->kind == PortKind::CaptureDriver) && id == 2889) {
        // xnu-10002.81.5 device/device.defs io_registry_entry_get_property_bin_buf.
        // 21D61 IOKit 0x19081057c: plane offset/count at 32/36 and padded text
        // at 40, then the property name the same way, options (u32), buf and
        // bufsize (u64, 4-byte packed); 0x44 bytes plus both padded strings.
        const auto plane_count = get<uint32_t>(req, 36);
        const size_t name_at = 40 + ((size_t(plane_count) + 3) & ~size_t(3));
        const auto name_count = get<uint32_t>(req, name_at + 4);
        const size_t tail = name_at + 8 + ((size_t(name_count) + 3) & ~size_t(3));
        if ((get<uint32_t>(req, 0) & 0x80000000u) || !plane_count || plane_count > 128 || !name_count ||
            name_count > 128 || req.size() != tail + 20 || get<uint32_t>(req, 32) || get<uint32_t>(req, name_at) ||
            !std::memchr(req.data() + 40, 0, plane_count) || !std::memchr(req.data() + name_at + 8, 0, name_count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string plane(reinterpret_cast<const char*>(req.data() + 40));
        const std::string key(reinterpret_cast<const char*>(req.data() + name_at + 8));
        const auto options = get<uint32_t>(req, tail);
        const auto buffer = get<uint64_t>(req, tail + 4);
        const auto capacity = get<uint64_t>(req, tail + 12);
        std::vector<uint8_t> serialized;
        if (port->kind == PortKind::CaptureDriver) {
            // IOUserClient.cpp is_io_registry_entry_get_property_bin_buf.
            // No firmware on this service. CMCapture 0x1a7f124b8 checks
            // FirmwareLoaded before reusing cached source descriptions.
            if (options) {
                cpu.fault("camera property search " + key + " with options " + std::to_string(options), cpu.pc() - 4, 0);
                return false;
            }
            if (key == "IOClass") {
                encode_osserialize_binary(CfValue::text("AppleH13CamIn"), serialized);
                return bin_buf_reply(serialized, buffer, capacity);
            }
            m.begin(int32_t(0xe00002f0u)); // kIOReturnNotFound
            return true;
        }
        if (port->kind == PortKind::IOMedia) {
            // OSSerializeBinary.cpp: an OSNumber is its width in bits and
            // eight bytes, a true OSBoolean the type with 1.
            const auto words = [&](std::initializer_list<uint32_t> all) {
                serialized.resize(all.size() * 4);
                std::memcpy(serialized.data(), all.begin(), serialized.size());
            };
            if (key == "Size") {
                const auto size = cpu.proc.files.disk_size();
                if (size) words({0xd3, 0x84000040u, uint32_t(*size), uint32_t(*size >> 32)});
            } else if (key == "BSD Name") words({0xd3, 0x89000005u, 0x6b736964u, 0x30u}); // "disk0"
            else if (key == "BSD Unit") words({0xd3, 0x84000020u, 0, 0});
            else if (key == "Whole") words({0xd3, 0x8b000001u});
            else if (key == "Content") {
                // The Content Mask of the scheme attached to it, here
                // IOGUIDPartitionScheme's; the phone answers PartitionType
                // with it too (its com.apple.MobileGestalt.plist).
                constexpr std::string_view scheme = "GUID_partition_scheme";
                words({0xd3, 0x89000000u | uint32_t(scheme.size())});
                serialized.insert(serialized.end(), scheme.begin(), scheme.end());
                serialized.resize((serialized.size() + 3) & ~size_t(3));
            }
            if (serialized.empty()) {
                cpu.fault("IOMedia disk0 property " + key + " is not modeled", cpu.pc() - 4, 0);
                return false;
            }
            return bin_buf_reply(serialized, buffer, capacity);
        }
        if (port->kind == PortKind::RegistryEntry) {
            if (!port->registry_entry->parent && private_platform_key(key)) { m.begin(int32_t(0xe00002e2u)); return true; }
            const auto gap = platform_gap(*port->registry_entry, key);
            if (!gap.empty()) { cpu.fault(gap, cpu.pc() - 4, 0); return false; }
        }
        if (port->kind == PortKind::RegistryEntry && key == "IORegistryEntryPropertyKeys") {
            // gIORegistryEntryPropertyKeysKey: the keys, whatever the options.
            serialized = serialize_registry_keys(*port->registry_entry);
        } else if (port->kind == PortKind::RegistryEntry && !port->registry_entry->parent && key == "IOPlatformUUID") {
            // An OSString: serialized below as the accelerator's strings are.
            if (cpu.proc.opts.device_udid.empty()) {
                cpu.fault("IOPlatformUUID without a virtual device identity", cpu.pc() - 4, 0);
                return false;
            }
        } else if (port->kind == PortKind::RegistryEntry) {
            std::string unsupported;
            const auto chip = iboot_value(cpu, *port->registry_entry, key);
            if (chip.refused) { m.begin(int32_t(0xe00002e2u)); return true; } // kIOReturnNotPermitted
            const auto* property = chip.property ? &*chip.property
                : registry_property(*port->registry_entry, plane, key, options, unsupported);
            if (!unsupported.empty()) {
                cpu.fault("IODeviceTree entry " + port->registry_entry->name + ": " + unsupported, cpu.pc() - 4, 0);
                return false;
            }
            if (cpu.proc.opts.trace_kernel)
                std::fprintf(stderr, "[registry] %s property %s plane '%s' options %u: %s\n",
                             port->registry_entry->name.c_str(), key.c_str(), plane.c_str(), options,
                             property ? "found" : "absent");
            if (!property) {
                m.begin(int32_t(0xe00002f0u)); // kIOReturnNotFound
                return true;
            }
            serialized = serialize_registry_value(*property);
        }
        // The properties the driver publishes (see accelerator()). IOUserClient.cpp
        // is_io_registry_entry_get_property_bin_buf serializes a found value with
        // OSSerializeBinary: signature 0xd3, then one string object (type 9,
        // length without NUL, end bit) padded to four bytes.
        std::string value = accelerator_property(key);
        if (port->kind == PortKind::RegistryEntry) value = key == "IOPlatformUUID" && serialized.empty()
            ? platform_uuid(cpu.proc.opts.device_udid) : std::string();
        if (cpu.proc.opts.trace_kernel && serialized.empty())
            std::fprintf(stderr, "[registry] IOAcceleratorES property %s plane '%s' options %u: %s\n", key.c_str(),
                         plane.c_str(), options, value.empty() ? "absent" : value.c_str());
        if (serialized.empty() && value.empty()) {
            // IORegistryEntry::getProperty(key, plane, options) also searches
            // parents/children with kIORegistryIterateRecursively; this service
            // models no other registry entries to search.
            if (options) {
                cpu.fault("IOAcceleratorES property search " + key + " with options " + std::to_string(options),
                          cpu.pc() - 4, 0);
                return false;
            }
            m.begin(int32_t(0xe00002f0u)); // IOReturn.h kIOReturnNotFound
            return true;
        }
        if (serialized.empty()) {
            serialized.resize(8 + ((value.size() + 3) & ~size_t(3)));
            const uint32_t header[2] = {0xd3, 0x80000000u | 0x09000000u | uint32_t(value.size())};
            std::memcpy(serialized.data(), header, sizeof header);
            std::memcpy(serialized.data() + 8, value.data(), value.size());
        }
        return bin_buf_reply(serialized, buffer, capacity);
    }
    if (port->kind == PortKind::RegistryEntry && id == 2812) {
        // device.defs io_registry_entry_get_property_bytes (IOKit's
        // IORegistryEntryGetProperty): the property name, a variable io_name_t
        // (offset and count at 32/36, text at 40), then the caller's buffer
        // size, which the MIG server takes up to io_struct_inband_t's 4096.
        // IOUserClient.cpp: the entry's own property (no search), absent is
        // kIOReturnNoResources. OSData gives its bytes and an OSString its
        // text with the NUL (OSBoolean and OSNumber do not occur in this
        // plane's tables); a buffer too small is kIOReturnIPCError. The
        // reply is the count and the bytes padded to four.
        const auto count = get<uint32_t>(req, 36);
        const size_t tail = 40 + ((size_t(count) + 3) & ~size_t(3));
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) || !count || count > 128 ||
            req.size() != tail + 4 || !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string key(reinterpret_cast<const char*>(req.data() + 40));
        if (key == "IORegistryEntryPropertyKeys") {
            cpu.fault("io_registry_entry_get_property_bytes of the property keys", cpu.pc() - 4, 0);
            return false;
        }
        const auto capacity = std::min<uint32_t>(get<uint32_t>(req, tail), 4096);
        if (!port->registry_entry->parent && private_platform_key(key)) { m.begin(int32_t(0xe00002e2u)); return true; }
        if (const auto gap = platform_gap(*port->registry_entry, key); !gap.empty()) {
            cpu.fault(gap, cpu.pc() - 4, 0);
            return false;
        }
        if (!port->registry_entry->parent && key == "IOPlatformUUID") {
            const auto text = platform_uuid(cpu.proc.opts.device_udid); // OSString: the text with its NUL
            if (text.empty()) { cpu.fault("IOPlatformUUID without a virtual device identity", cpu.pc() - 4, 0); return false; }
            if (capacity < text.size() + 1) { m.begin(int32_t(0xe00002bfu)); return true; }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(uint32_t(text.size() + 1));
            m.reply.insert(m.reply.end(), text.begin(), text.end());
            m.reply.resize(m.reply.size() + 1 + ((4 - (text.size() + 1) % 4) % 4), 0);
            return true;
        }
        const auto chip = iboot_value(cpu, *port->registry_entry, key);
        if (chip.refused) { m.begin(int32_t(0xe00002e2u)); return true; } // kIOReturnNotPermitted
        const auto* property = chip.property ? &*chip.property : port->registry_entry->property(key);
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] %s property bytes %s: %s\n", port->registry_entry->name.c_str(), key.c_str(),
                         property ? "found" : "absent");
        if (!property) { m.begin(int32_t(0xe00002beu)); return true; } // kIOReturnNoResources
        const size_t length = property->value.size() + (property->symbol ? 1 : 0);
        if (capacity < length) { m.begin(int32_t(0xe00002bfu)); return true; } // kIOReturnIPCError
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(uint32_t(length));
        m.reply.insert(m.reply.end(), property->value.begin(), property->value.end());
        m.reply.resize(m.reply.size() + (property->symbol ? 1 : 0) + ((4 - length % 4) % 4), 0);
        return true;
    }
    if (port->kind == PortKind::MobileFramebuffer && id == 2814) {
        // device.defs io_registry_entry_get_parent_iterator, laid out as
        // get_child_iterator below. In the IOService plane the driver's one
        // parent is its provider: the AppleARMIODevice nub, which is the
        // device tree's entry itself (IOService::init(from, gIODTPlane)
        // takes the entry's place and its property table).
        const auto count = get<uint32_t>(req, 36);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) || !count || count > 128 ||
            req.size() != 40 + ((count + 3) & ~3u) || !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string plane(reinterpret_cast<const char*>(req.data() + 40));
        if (plane != "IOService") {
            cpu.fault("AppleCLCD2 io_registry_entry_get_parent_iterator in plane " + plane, cpu.pc() - 4, 0);
            return false;
        }
        auto iterator = std::make_shared<Port>();
        iterator->kind = PortKind::IOIterator;
        iterator->io_registry_walk.push_back(port->registry_entry);
        m.port_reply(copyout_send_right(iterator, 17));
        return true;
    }
    if (port->kind == PortKind::RegistryEntry && id == 2813) {
        // device.defs io_registry_entry_get_child_iterator: the plane, a
        // variable io_name_t (offset and count at 32/36, text at 40).
        // IOUserClient.cpp: IORegistryEntry::getChildIterator gives the
        // entry's children in that plane in the order they were attached
        // (IODeviceTreeAlloc: the tree's order), an empty iterator for an
        // entry without any. Follow the same nubs as io_registry_create_iterator.
        const auto count = get<uint32_t>(req, 36);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) || !count || count > 128 ||
            req.size() != 40 + ((count + 3) & ~3u) || !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string plane(reinterpret_cast<const char*>(req.data() + 40));
        if (plane != "IOService" && (plane != "IODeviceTree" || port->registry_entry->virtual_platform)) {
            cpu.fault("io_registry_entry_get_child_iterator of " + port->registry_entry->global_name + " in plane " + plane,
                      cpu.pc() - 4, 0);
            return false;
        }
        auto iterator = std::make_shared<Port>();
        iterator->kind = PortKind::IOIterator;
        for (const auto& child : port->registry_entry->children)
            if (plane != "IOService" || service_child(*port->registry_entry, *child))
                iterator->io_registry_walk.push_back(child.get());
        m.port_reply(copyout_send_right(iterator, 17));
        return true;
    }
    if (port->kind == PortKind::RegistryEntry && id == 2888) {        // device.defs io_registry_entry_get_properties_bin_buf: buf and
        // bufsize (u64) after the NDR record. IOUserClient.cpp serializes the
        // property table (IORegistryEntry::serializeProperties) the same way.
        if (req.size() != 48 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (port->registry_entry->virtual_platform) {
            cpu.fault(platform_gap(*port->registry_entry, "table (all properties)"), cpu.pc() - 4, 0);
            return false;
        }
        if (port->registry_entry->partial) {
            cpu.fault("the property table of /" + port->registry_entry->name + " without a device tree", cpu.pc() - 4, 0);
            return false;
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] %s properties\n", port->registry_entry->name.c_str());
        return bin_buf_reply(serialize_registry_table(*port->registry_entry), get<uint64_t>(req, 32),
                             get<uint64_t>(req, 40));
    }
    if (port->kind == PortKind::MainDevice && id == 2884) {
        // xnu-10002.81.5 device/device.defs io_service_add_notification_bin_64.
        // 21D61 IOKit 0x1908259f4..0x190825bd8: wake port descriptor at 28,
        // io_name_t offset/count at 48/52 and text at 56, then the padded
        // io_struct_inband_t (count first) and io_async_ref64_t (count, <= 8).
        constexpr int32_t bad_argument = int32_t(0xe00002c2u);
        const auto name_count = get<uint32_t>(req, 52);
        if (!(get<uint32_t>(req, 0) & 0x80000000u) || req.size() < 64 || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39] || get<uint32_t>(req, 48) || !name_count || name_count > 128 ||
            req.size() < 64 + ((name_count + 3) & ~3u) || !std::memchr(req.data() + 56, 0, name_count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const size_t matching_at = 56 + ((name_count + 3) & ~3u);
        const auto matching_count = get<uint32_t>(req, matching_at);
        const size_t refs_at = matching_at + 4 + ((size_t(matching_count) + 3) & ~size_t(3));
        if (matching_count > 4096 || refs_at + 4 > req.size() || get<uint32_t>(req, refs_at) > 8 ||
            req.size() != refs_at + 4 + 8 * size_t(get<uint32_t>(req, refs_at))) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        // The notification object holds the send right made from wake_port.
        const auto wake_name = get<uint32_t>(req, 28);
        const auto* wake_entry = entry(wake_name);
        auto wake = wake_entry ? wake_entry->port : nullptr;
        if (wake) port_deallocate(task_port_, wake_name);
        // IOUserClient.cpp internal_io_service_add_notification: the
        // dictionary must unserialize before the type is classified.
        std::string fields[2], why;
        const auto parsed = class_matching(req, matching_at + 4, matching_at + 4 + matching_count, fields, why);
        if (parsed == Matching::bad) { m.begin(bad_argument); return true; }
        if (parsed == Matching::unsupported ||
            (parsed == Matching::partial && !matching_services(*domain_, fields[0], fields[1]).empty())) {
            if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] notification %s\n", why.c_str());
            cpu.fault("io_service_add_notification_bin_64 unsupported " + why, cpu.pc() - 4, 0);
            return false;
        }
        const std::string type(reinterpret_cast<const char*>(req.data() + 56));
        const bool arrival = type == "IOServicePublish" || type == "IOServiceFirstPublish" ||
                             type == "IOServiceMatched" || type == "IOServiceFirstMatch";
        if (!arrival && type != "IOServiceTerminate") {
            cpu.fault("io_service_add_notification_bin_64 unsupported type " + type, cpu.pc() - 4, 0);
            return false;
        }
        // IOService::addMatchingNotification hands registered/matched services
        // that already exist to IOServiceUserNotification::handler. The
        // notification is not armed until the client drains its set, so this
        // initial batch sends no ping. The registry here is fixed at boot: no
        // service publishes or terminates later, so wake_port is never sent to.
        auto notification = std::make_shared<Port>();
        notification->kind = PortKind::IOIterator;
        notification->io_notification_wake = wake;
        notification->io_iterator_notification = true;
        if (arrival && parsed != Matching::none)
            notification->io_iterator_matches = matching_services(*domain_, fields[0], fields[1]);
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] notification %s %s %s: %s\n", type.c_str(),
                         parsed == Matching::none ? why.c_str() : fields[0].c_str(), fields[1].c_str(),
                         notification->io_iterator_matches.empty() ? "no existing match" : "existing match");
        m.port_reply(copyout_send_right(notification, 17));
        return true;
    }
#if defined(_WIN32)
    if ((port->kind == PortKind::RegistryEntry || port->kind == PortKind::IOAudio2Device ||
         port->kind == PortKind::MobileFramebuffer) && id == 2801) {
        // device.defs io_object_conforms_to. 21D61 IOKit 0x190824d70: the
        // class name's offset and count at 32/36 and its padded text at 40;
        // the reply is the result and a boolean.
        const auto count = get<uint32_t>(req, 36);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) || !count || count > 128 ||
            req.size() != 40 + ((size_t(count) + 3) & ~size_t(3)) || !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        // OSMetaClassBase::metaCast by name over the class chain.
        const std::string name(reinterpret_cast<const char*>(req.data() + 40));
        bool conforms = false;
        // IOPlatformExpert.h:428, IOService.h:400, IORegistryEntry.h:83.
        if (port->kind == PortKind::RegistryEntry)
            conforms = (platform_nub && name == "IOPlatformExpertDevice") || name == "IOService" ||
                       name == "IORegistryEntry" || name == "OSObject";
        else if (port->kind == PortKind::IOAudio2Device)
            for (const char* base : {"IOAudio2Device", "IOService", "IORegistryEntry", "OSObject"}) conforms |= name == base;
        else
            for (const char* base : {"AppleCLCD2", "UnifiedPipeline2", "IOMobileFramebufferAP", "IOMobileFramebufferService",
                                     "IOMobileFramebuffer", "IOService", "IORegistryEntry", "OSObject"})
                conforms |= name == base;
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(conforms);
        return true;
    }
    if (port->kind == PortKind::MobileFramebuffer && id == 2889) {
        // io_registry_entry_get_property_bin_buf, laid out as below. On these
        // devices the display pipe runs in the DCP coprocessor and most of the
        // service's properties come back from its firmware (not among the
        // references; GainMapVersion, for one, is not a string of the kernel
        // cache). The query interface is independently observable with
        // IORegistryEntryCreateCFProperty on disp0 and dispext0 (21D61).
        // Panel_ID and the IOFunctionParent keys are selectors only.
        //   external        dispext0 only, true (AppleCLCD2 start
        //                   0xfffffff02902aa74..aadc copies it from the node).
        //   GainMapVersion  disp0 only, 0.
        //   IOMFBDisplayRefresh  the device's values. Intervals are 32.32
        //                   fixed-point seconds (35794257 is 1/120 s), the
        //                   MachTime forms 24 MHz ticks; disp0 also has the
        //                   always-on display (AOD...) set, whose maximum
        //                   interval reads 343597: one second and a little,
        //                   wrapped at 32 bits. The kernel's own builder
        //                   (IOMobileFramebufferLegacy::setDisplayRefresh-
        //                   Properties 0xfffffff029bb5b04) makes 64-bit
        //                   OSNumbers; these are serialized with the smallest
        //                   width that holds them, as for every number here.
        // Reading the whole table (2888) still stops. The supported key
        // sets describe a fixed display state, not runtime mutations.
        const auto plane_count = get<uint32_t>(req, 36);
        const size_t name_at = 40 + ((size_t(plane_count) + 3) & ~size_t(3));
        const auto name_count = name_at + 8 <= req.size() ? get<uint32_t>(req, name_at + 4) : 0;
        const size_t tail = name_at + 8 + ((size_t(name_count) + 3) & ~size_t(3));
        if ((get<uint32_t>(req, 0) & 0x80000000u) || !plane_count || plane_count > 128 || !name_count ||
            name_count > 128 || req.size() != tail + 20 || get<uint32_t>(req, 32) || get<uint32_t>(req, name_at) ||
            !std::memchr(req.data() + 40, 0, plane_count) || !std::memchr(req.data() + name_at + 8, 0, name_count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string key(reinterpret_cast<const char*>(req.data() + name_at + 8));
        const auto options = get<uint32_t>(req, tail);
        const bool external = port->registry_entry->property("external") != nullptr;
        std::optional<CfValue> value;
        if (key == "external" && external) value = CfValue::flag(true);
        else if (key == "GainMapVersion" && !external) value = CfValue::number(0);
        // 21D61 plane alignment and stride use the same numeric
        // dictionaries on disp0 and dispext0. CoreVideo asks for these
        // separately when aligning a multi-plane display pixel buffer.
        else if (key == "DisplayPipePlaneBaseAlignment") {
            value = CfValue::dictionary();
            value->set("DefaultStride", CfValue::number(0));
            value->set("LinearX_Alignment", CfValue::number(64));
            value->set("LinearY_Alignment", CfValue::number(1));
            value->set("PlaneBaseAlignmentLinear", CfValue::number(64));
        } else if (key == "DisplayPipeStrideRequirements") {
            value = CfValue::dictionary();
            value->set("StrideLinearHorizontal", CfValue::number(64));
            value->set("StrideLinearVertical", CfValue::number(1));
        }
        else if (key == "IOMFBDisplayRefresh") {
            auto refresh = CfValue::dictionary();
            auto put = [&](const char* name, int64_t number) { refresh.set(name, CfValue::number(number)); };
            if (!external) {
                put("AODdisplayMaxRefreshInterval", 343597);
                put("AODdisplayMaxRefreshIntervalMachTime", 24005280);
                put("AODdisplayMinRefreshInterval", 71588514);
                put("AODdisplayMinRefreshIntervalMachTime", 400088);
                put("AODdisplayRefreshStep", 4167000);
                put("AODdisplayRefreshStepMachTime", 100022);
                put("displayMaxRefreshInterval", 429531089);
                put("displayMaxRefreshIntervalMachTime", 2400528);
                put("displayMinRefreshInterval", 35794257);
                put("displayMinRefreshIntervalMachTime", 200044);
                put("displayRefreshStep", 4167000);
                put("displayRefreshStepMachTime", 100022);
            } else {
                put("displayMaxRefreshInterval", 178956970);
                put("displayMaxRefreshIntervalMachTime", 999984);
                put("displayMinRefreshInterval", 71582788);
                put("displayMinRefreshIntervalMachTime", 399984);
                put("displayRefreshStep", 0);
                put("displayRefreshStepMachTime", 0);
            }
            value = std::move(refresh);
        }
        // A known but unimplemented selector must fault, while an unknown
        // selector must follow the registry's missing-property path. Keep only
        // this distinction here. Handled keys are defined by the branches above.
        static constexpr std::string_view common[] = {
            "ACSSSupported", "ADCLLoadAll", "ADP is generic pipe", "ALSSSupported", "AODFixedRR",
            "AODWaitForWalkdown", "AOTEnable", "AOTEnableOffTimestamp", "APTDefaultGrayValue", "APTDevice",
            "APTEnableCA", "APTEnableCDFD", "APTEnableConfigExpired", "APTEnableDefaultGray", "APTEnableEvents",
            "APTEnableLogs", "APTEnablePRC", "APTEventsMask", "APTFixedRR", "APTLimitRefreshRate", "APTPDCEnable",
            "APTPDCEnablePM", "APTPanicOnChargeOOB", "APTPanicOnChargeParity", "APTPanicOnStuckPolarity",
            "APTResetCA", "AmbientBrightness", "BacklightMatching", "BlendOutputCSCMethod",
            "BlendPixelCaptureLocation", "CFBundleIdentifier", "CFBundleIdentifierKernel", "CMDegammaMethod",
            "CMPixelCaptureLocation", "ChargeValuesPublish", "ChargeValuesReset", "DebugUInt32",
            "DisableDisplayOptimize", "DisableTempComp", "FFR_table_index", "FrameInfoForRepeats",
            "GP0PixelCaptureLocation", "GP1PixelCaptureLocation", "GPBandwidth", "IOClass", "IOMFB Debug Info",
            "IOMFBBICSType", "IOMFBBrightnessCompensationEnable", "IOMFBBrightnessLevel", "IOMFBBrightnessLevelIDAC",
            "IOMFBBrightnessLevelMA", "IOMFBDigitalDimmingLevel", "IOMFBMaxSrcPixels", "IOMFBNumLayers",
            "IOMFBScalingLimits", "IOMFBStatsTapPoint", "IOMFBSupports2DBL", "IOMFBSupportsGPLite",
            "IOMFBSupportsXFlip", "IOMFBSupportsYFlip", "IOMFBTemperatureCompensationEnable",
            "IOMFB_KTRACE_API_VERSION", "IOMatchCategory", "IOMatchedAtBoot", "IONameMatch", "IONameMatched",
            "IOPersonalityPublisher", "IOPowerManagement", "IOProbeScore", "IOProviderClass", "IdleCachingMethod",
            "IdleState", "M3TimingParameters", "NormalModeActive", "NormalModeEnable", "PCCEnableLogs",
            "PDCSaveLongFrames", "PDCSaveRepeatUnstablePCC", "PDCSettleCount", "PanelLayout", "Panel_ID",
            "PixelCaptureBlockMask", "PixelCaptureConfig", "ProxScanPlan", "ProxScanPosition", "QMSVRREnableConfig",
            "QoSDebug", "RuntimeProperty::frameInfoTraceEnable", "RuntimeProperty::registerTraceEnable",
            "SPLCSupported", "SupportsAOTPowerSaving", "SystemConsoleMode", "TemperatureStructVersion2D",
            "W40a_Blending_OK", "bics_mode", "brightnessCorrection", "brightnessCorrectionB", "clockRatio",
            "color-accuracy-index", "darkBoot", "defaultTemperatureCorrectionValue", "enable2DTemperatureCorrection",
            "enableDefaultTemperatureCorrection", "enableDither", "enableGPAlphaDiv", "enableGPDeringing",
            "enableLinearToPanel", "enablePixelCapture", "maxAverageBpp", "maxPeakBpp", "set0DTempSensorValue",
            "uniformity2D",
        };
        static constexpr std::string_view panel_only[] = {
            "ACSSColorChannelCount", "ACSSConfigVersion", "ACSSRegionCount", "ACSSSensorChannelCount",
            "ACSSSumsPrecision", "ACSSTapPoint", "ALSSChannelCount", "ALSSRGBCoeffsPrecision", "ALSSSumsPrecision",
            "ALSSWindowCount", "AOTEnableOnTimestamp", "APTPDCBrightness", "APTPDCEnableRepeat", "APTPDCTemperature",
            "BICSPixelCaptureLocation", "BLNitsCap", "Brightness_Scale", "CCPixelCaptureLocation",
            "CECorrectionFactor", "CalCLutPixelCaptureLocation", "ColorElements", "DispPerfState",
            "DisplayAttributes", "DisplayClock", "FFR_raw_high_index", "FFR_raw_index", "IOFunctionParent000000B6",
            "IOGeneralInterest", "IOMFBContrastEnhancerStrength", "IOMFBHGODLocation", "IOMFBTestBacklightDimValue",
            "InitialPanelTemperature", "MaxVideoSrcDownscalingWidth", "PCC0DBLCEnable", "PCC0DBLCTrinityEnable",
            "PCC2DEnable", "PCCCabalEnable", "PCCEnable", "PCCStabilityThreshold", "PCCStabilityThresholdAOT",
            "PDCAlwaysOnNits", "PDCContentSwitchCount", "PDCCutoffLux", "PDCDataVersion", "PDCEntryTime",
            "PDCExitCount", "PDCExitTime", "PRCBinningDebugEnable", "PixelClock", "PreferredTimingElements",
            "RTPLCBLNitsCap", "RTPLCBLNitsScaler", "RTPLCEnable", "RTPLCEnableFD", "RTPLCEnableFDBicMult",
            "RTPLCEnableFixedKnee", "RTPLCEnableNitsCap", "RTPLCEnablePredThreshCross", "RTPLCEnableRT",
            "RTPLCNitsThresh", "RTPLCPixelCaptureLocation", "TimingElements", "VideoClock",
            "WPCPixelCaptureLocation", "ammoliteStrength", "dcvrr-a", "dcvrr-b", "dcvrr-c", "dcvrr-d",
            "dcvrr-version-control", "disableDBSR", "displayOnContinuousTimestamp", "displayOnTimestamp",
            "ean-mode-caching", "enableABGDynamicMap", "enableABGMode", "enableAmbientLightSensorStatistics",
            "enableBICMode", "enableBICUpdates", "enableDBMMode", "enableDarkEnhancer", "enableGamutMapper",
            "enableHighGrayOD", "enableLatLeakComp", "enableSBIM", "enableSubPixelLayoutCompensation",
            "forceEnableACSS", "forcePixelBacklightModulation", "hgodCutoff", "overdriveCompCutoff",
            "requestPixelBacklightModulation", "twilightStrength",
        };
        static constexpr std::string_view external_only[] = {
            "IOFunctionParent000000C0",
        };
        const auto contains = [&](const auto& keys) {
            return std::binary_search(std::begin(keys), std::end(keys), std::string_view(key));
        };
        if (!value && (contains(common) || (external ? contains(external_only) : contains(panel_only)))) {
            cpu.fault("AppleCLCD2 property " + key + " (published on the device; its value is not modelled)", cpu.pc() - 4, 0);
            return false;
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] AppleCLCD2 %s property %s options %u: %s\n", port->registry_entry->name.c_str(),
                         key.c_str(), options, value ? "found" : "absent");
        if (!value) {
            if (options) {
                cpu.fault("AppleCLCD2 property search " + key + " with options " + std::to_string(options), cpu.pc() - 4, 0);
                return false;
            }
            m.begin(int32_t(0xe00002f0u)); // kIOReturnNotFound
            return true;
        }
        std::vector<uint8_t> serialized;
        encode_osserialize_binary(*value, serialized);
        return bin_buf_reply(serialized, get<uint64_t>(req, tail + 4), get<uint64_t>(req, tail + 12));
    }
    if (port->kind == PortKind::IOAudio2Device && (id == 2888 || id == 2889)) {
        // io_registry_entry_get_properties_bin_buf and
        // io_registry_entry_get_property_bin_buf, laid out as for the
        // IODeviceTree entries above. The table is the device's own
        // (IOAudio2Device::properties); values are serialized as the kernel
        // serializes OSDictionary, OSArray, OSString, OSNumber and OSBoolean.
        const CfValue table = port->io_audio->properties();
        std::vector<uint8_t> serialized;
        if (id == 2888) {
            if (req.size() != 48 || (get<uint32_t>(req, 0) & 0x80000000u)) {
                m.begin(MIG_BAD_ARGUMENTS);
                return true;
            }
            if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] IOAudio2Device properties\n");
            encode_osserialize_binary(table, serialized);
            return bin_buf_reply(serialized, get<uint64_t>(req, 32), get<uint64_t>(req, 40));
        }
        const auto plane_count = get<uint32_t>(req, 36);
        const size_t name_at = 40 + ((size_t(plane_count) + 3) & ~size_t(3));
        const auto name_count = get<uint32_t>(req, name_at + 4);
        const size_t tail = name_at + 8 + ((size_t(name_count) + 3) & ~size_t(3));
        if ((get<uint32_t>(req, 0) & 0x80000000u) || !plane_count || plane_count > 128 || !name_count ||
            name_count > 128 || req.size() != tail + 20 || get<uint32_t>(req, 32) || get<uint32_t>(req, name_at) ||
            !std::memchr(req.data() + 40, 0, plane_count) || !std::memchr(req.data() + name_at + 8, 0, name_count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string key(reinterpret_cast<const char*>(req.data() + name_at + 8));
        const auto options = get<uint32_t>(req, tail);
        const auto* value = table.find(key);
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] IOAudio2Device property %s options %u: %s\n", key.c_str(), options,
                         value ? "found" : "absent");
        if (!value) {
            // A recursive search would go on to the device's parents or
            // children in a plane; none of them is modelled.
            if (options) {
                cpu.fault("IOAudio2Device property search " + key + " with options " + std::to_string(options),
                          cpu.pc() - 4, 0);
                return false;
            }
            m.begin(int32_t(0xe00002f0u)); // kIOReturnNotFound
            return true;
        }
        encode_osserialize_binary(*value, serialized);
        return bin_buf_reply(serialized, get<uint64_t>(req, tail + 4), get<uint64_t>(req, tail + 12));
    }
    if ((port->kind == PortKind::IOAudio2Device || port->kind == PortKind::KeyStore) && id == 2869) {
        // device.defs io_service_add_interest_notification_64, laid out as
        // io_service_add_notification_bin_64 above without the matching
        // data: wake port descriptor at 28, the interest type's offset and
        // count at 48/52 and its text at 56, then the io_async_ref64_t count
        // and words. HALS_IOA2Manager::IOServiceMatchingHandler (21D61
        // CoreAudio 0x1b90d05d8) asks for IOGeneralInterest, which delivers
        // IOService::messageClients messages (termination, and the driver's
        // own). This device stays and sends none, so the wake port is never
        // sent to; the reply is the IOServiceMessageUserNotification object.
        // The clients of AppleKeyStore wait for the device to be locked or
        // unlocked: without a passcode it never is (key_store.cpp).
        const auto name_count = get<uint32_t>(req, 52);
        const size_t refs_at = 56 + ((size_t(name_count) + 3) & ~size_t(3));
        if (!(get<uint32_t>(req, 0) & 0x80000000u) || req.size() < 64 || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39] || get<uint32_t>(req, 48) || !name_count || name_count > 128 ||
            refs_at + 4 > req.size() || !std::memchr(req.data() + 56, 0, name_count) ||
            get<uint32_t>(req, refs_at) > 8 || req.size() != refs_at + 4 + 8 * size_t(get<uint32_t>(req, refs_at))) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto wake_name = get<uint32_t>(req, 28);
        const auto* wake_entry = entry(wake_name);
        auto wake = wake_entry ? wake_entry->port : nullptr;
        if (wake) port_deallocate(task_port_, wake_name);
        const std::string type(reinterpret_cast<const char*>(req.data() + 56));
        if (type != "IOGeneralInterest") {
            cpu.fault(std::string(object_name(port->kind)) + " interest notification " + type, cpu.pc() - 4, 0);
            return false;
        }
        auto notification = std::make_shared<Port>();
        notification->kind = PortKind::IOIterator;
        notification->io_notification_wake = wake;
        notification->io_iterator_notification = true;
        m.port_reply(copyout_send_right(notification, 17));
        return true;
    }
    if (port->kind == PortKind::IOAudio2Device && id == 2828) {
        // device.defs io_registry_entry_set_properties: the serialized
        // properties as out-of-line data (descriptor at 28: address, flags
        // and size), NDR at 44 and the byte count at 52. IOUserClient.cpp
        // is_io_registry_entry_set_properties: the routine succeeds once the
        // data is copied in, and the outcome of OSUnserializeXML and
        // IORegistryEntry::setProperties is the reply's result word.
        // IOKit's IORegistryEntrySetCFProperties sends the binary form.
        if (req.size() != 56 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 || req[39] != 1 ||
            get<uint32_t>(req, 40) != get<uint32_t>(req, 52)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto address = get<uint64_t>(req, 28);
        const auto count = get<uint32_t>(req, 52);
        if (count > 4096u * 1024) { m.begin(int32_t(0xe00002e9u)); return true; } // kIOReturnMessageTooLarge
        std::vector<uint8_t> data(count);
        if (!cpu.proc.mem.read(address, data.data(), data.size())) { m.begin(1 /* KERN_INVALID_ADDRESS */); return true; }
        if (req[36]) { // deallocate: the sender's pages go with the message
            cpu.fault("io_registry_entry_set_properties with deallocated out-of-line data", cpu.pc() - 4, 0);
            return false;
        }
        CfValue properties;
        std::string error;
        int32_t result = 0;
        if (!decode_osserialize_binary(data.data(), data.size(), properties, error)) {
            // OSUnserializeXML also takes XML text, which IOKit does not send here.
            if (data.size() < 4 || data[0] != 0xd3) {
                cpu.fault("io_registry_entry_set_properties with XML properties", cpu.pc() - 4, 0);
                return false;
            }
            result = int32_t(0xe00002c2u); // kIOReturnBadArgument
        } else if (properties.type != CfValue::Type::Dictionary) result = int32_t(0xe00002c2u);
        else
            for (const auto& [key, value] : properties.entries)
                if (key.type != CfValue::Type::String || !port->io_audio->set_property(key.string, value)) {
                    cpu.fault("IOAudio2Device " + port->io_audio->uid() + " set property " + key.describe() + " = " +
                              value.describe(), cpu.pc() - 4, 0);
                    return false;
                }
        m.begin(KERN_SUCCESS);
        m.push<int32_t>(result);
        return true;
    }
    if (port->kind == PortKind::MobileFramebuffer && id == 2862) {
        // io_service_open_extended, laid out as for IOCoreSurfaceRoot below.
        // AppleCLCD2 inherits IOMobileFramebufferAP::newUserClient (21D61
        // kernel 0xfffffff029b45354, its vtable slot 0x468): it allocates an
        // IOMobileFramebufferUserClient whatever the type, then init
        // (0xfffffff029b86b74), attach and start (0xfffffff029b86d4c); a
        // failure of one is kIOReturnInternalError. init only records the
        // task and which of the names in its entitlement
        // com.apple.private.iomfb.set-block-client-profile it holds; none of
        // the three refuses a task. (The MAC check of
        // is_io_service_open_extended is not modelled for any service here.)
        if (req.size() != 80 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 2 || req[38] != 17 || req[39] || req[51] != 1 ||
            get<uint32_t>(req, 52) != get<uint32_t>(req, 76)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task);
        if (task != task_port_) { m.begin(int32_t(0xe00002c2u)); return true; }
        if (get<uint32_t>(req, 52)) { m.begin(int32_t(0xe00002c7u)); return true; }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[iomfb] %s opened with type %u\n", port->registry_entry->name.c_str(),
                         get<uint32_t>(req, 64));
        auto connection = std::make_shared<Port>();
        connection->kind = PortKind::MobileFramebufferConnection;
        connection->io_owner_pid = cpu.proc.pid;
        connection->registry_entry = port->registry_entry;
        connection->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, connection});
        m.push<uint64_t>(uint64_t(1) << 32);
        m.push<int32_t>(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::KeyStore && id == 2862) {
        // io_service_open_extended, laid out as for IOCoreSurfaceRoot below. AppleKeyStore opens type 0.
        if (req.size() != 80 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 2 || req[38] != 17 || req[39] || req[51] != 1 ||
            get<uint32_t>(req, 52) != get<uint32_t>(req, 76)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task);
        if (task != task_port_) { m.begin(int32_t(0xe00002c2u)); return true; }
        if (get<uint32_t>(req, 52) || get<uint32_t>(req, 64)) { m.begin(int32_t(0xe00002c7u)); return true; }
        auto connection = std::make_shared<Port>();
        connection->kind = PortKind::KeyStoreConnection;
        connection->io_owner_pid = cpu.proc.pid;
        connection->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, connection});
        m.push<uint64_t>(uint64_t(1) << 32);
        m.push<int32_t>(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::KeyStoreConnection && id == 2816) {
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else {
            port->io_connection_closed = true;
            port->io_client_open = false;
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::KeyStoreConnection && id == 2865) {
        // io_connect_method, parsed as for the VideoToolbox client below.
        if (req.size() < 84 || get<uint32_t>(req, 0) & 0x80000000u || get<uint32_t>(req, 36) > 16) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const uint32_t count = get<uint32_t>(req, 36);
        size_t at = 40 + 8 * size_t(count);
        const uint32_t inband = at + 4 <= req.size() ? get<uint32_t>(req, at) : UINT32_MAX;
        if (inband > 4096 || at + 4 + ((size_t(inband) + 3) & ~size_t(3)) + 40 != req.size()) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        at += 4 + ((size_t(inband) + 3) & ~size_t(3));
        std::vector<uint64_t> scalars(count);
        for (uint32_t i = 0; i < count; ++i) scalars[i] = get<uint64_t>(req, 40 + 8 * size_t(i));
        const auto done = key_store_call(port->io_client_open, get<uint32_t>(req, 32), scalars, get<uint32_t>(req, at + 20),
                                         get<uint32_t>(req, at + 16));
        m.begin(int32_t(done.result));
        if (done.result) return true;
        m.push<uint32_t>(uint32_t(done.bytes.size()));
        for (size_t i = 0; i < ((done.bytes.size() + 3) & ~size_t(3)); i += 4) {
            uint32_t word = 0;
            std::memcpy(&word, done.bytes.data() + i, std::min<size_t>(4, done.bytes.size() - i));
            m.push<uint32_t>(word);
        }
        m.push<uint32_t>(uint32_t(done.scalars.size()));
        for (const auto value : done.scalars) m.push<uint64_t>(value);
        m.push<uint64_t>(0);
        return true;
    }
    if (port->kind == PortKind::MobileFramebufferConnection && id == 2816) {
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else {
            port->io_connection_closed = true;
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::MobileFramebufferConnection && id == 2865) {
        // io_connect_method, parsed as for the VideoToolbox client below.
        // IOMobileFramebufferUserClient::externalMethod (21D61 kernel
        // 0xfffffff029b89818) has 87 selectors in the table at
        // 0xfffffff027ccd2d0. One is implemented; each other stops with its
        // shape until what the driver does for it has been read.
        if (req.size() < 84 || get<uint32_t>(req, 0) & 0x80000000u || get<uint32_t>(req, 36) > 16) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto selector = get<uint32_t>(req, 32);
        const uint32_t scalars = get<uint32_t>(req, 36);
        size_t at = 40 + 8 * size_t(scalars);
        const uint32_t inband = at + 4 <= req.size() ? get<uint32_t>(req, at) : UINT32_MAX;
        if (inband > 4096 || at + 4 + ((size_t(inband) + 3) & ~size_t(3)) + 40 != req.size()) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        at += 4 + ((size_t(inband) + 3) & ~size_t(3));
        if (selector == 8 && !scalars && !inband && !get<uint32_t>(req, at + 16) && !port->registry_entry->property("external") &&
            !port->io_connection_closed) {
            // kern_GetDisplaySize (21D61 IOMobileFramebuffer 0x1b89b0948):
            // the panel's width and height in pixels, as it is mounted.
            const auto& display = cpu.proc.opts.display;
            const uint64_t width = uint64_t(display.width_points) * display.scale, height = uint64_t(display.height_points) * display.scale;
            if (get<uint32_t>(req, at + 20) != 2) { m.begin(int32_t(0xe00002c2u)); return true; } // table: two scalar outputs
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0);
            m.push<uint32_t>(2);
            m.push<uint64_t>(std::min(width, height));
            m.push<uint64_t>(std::max(width, height));
            m.push<uint64_t>(0);
            return true;
        }
        cpu.fault("IOMobileFramebufferUserClient (" + port->registry_entry->name + ") selector " +
                      std::to_string(selector) + " with " + std::to_string(scalars) + " scalars, " + std::to_string(inband) +
                      " bytes, " + std::to_string(get<uint32_t>(req, at + 20)) + " scalar and " +
                      std::to_string(get<uint32_t>(req, at + 16)) + " byte outputs",
                  cpu.pc() - 4, 0);
        return false;
    }
    if (port->kind == PortKind::IOAudio2Device && id == 2862) {        // io_service_open_extended, laid out as for IOCoreSurfaceRoot below.
        if (req.size() != 80 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 2 || req[38] != 17 || req[39] || req[51] != 1 ||
            get<uint32_t>(req, 52) != get<uint32_t>(req, 76)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task);
        if (task != task_port_) { m.begin(int32_t(0xe00002c2u)); return true; }
        if (get<uint32_t>(req, 52)) { m.begin(int32_t(0xe00002c7u)); return true; }
        // HALS_IOA2Device::_OpenConnection (21D61 CoreAudio 0x1b8e5d704) opens type 0.
        if (const auto type = get<uint32_t>(req, 64)) {
            cpu.fault("IOAudio2Device connection type " + std::to_string(type), cpu.pc() - 4, 0);
            return false;
        }
        // The stream of the microphone is for the audio service, which keeps it from an App that may not listen.
        // Any other process gets it there, with the format and the permission of its session.
        if (port->io_audio->microphone() && !cpu.proc.audio_hal) {
            m.begin(int32_t(0xe00002c1u)); // IOReturn.h kIOReturnNotPrivileged
            return true;
        }
        if (const auto kr = port->io_audio->open(cpu.proc.pid, cpu.proc.opts.mute_audio, cpu.proc.opts.trace_kernel)) {
            m.begin(kr);
            return true;
        }
        auto connection = std::make_shared<Port>();
        connection->kind = PortKind::IOAudio2Connection;
        connection->io_owner_pid = cpu.proc.pid;
        connection->io_audio = port->io_audio;
        connection->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, connection});
        m.push<uint64_t>(uint64_t(1) << 32);
        m.push<int32_t>(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::IOAudio2Connection && id == 2816) {
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else {
            if (!port->io_connection_closed) port->io_audio->close(cpu.proc.mem);
            port->io_connection_closed = true;
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::IOAudio2Connection && id == 2867) {
        // io_connect_set_notification_port_64, laid out as for the
        // VideoToolbox client below. The HAL registers its port for the
        // device's IOAudio2Notification messages (configuration changes);
        // this device never changes its configuration, so none is sent.
        if (req.size() != 60 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto name = get<uint32_t>(req, 28);
        const auto* wake_entry = entry(name);
        auto wake = wake_entry ? wake_entry->port : nullptr;
        if (wake) port_deallocate(task_port_, name);
        if (port->io_connection_closed) { m.begin(int32_t(0xe00002cdu)); return true; }
        if (get<uint32_t>(req, 48) != 0) {
            cpu.fault("IOAudio2Device notification port type " + std::to_string(get<uint32_t>(req, 48)), cpu.pc() - 4, 0);
            return false;
        }
        port->io_notification_wake = std::move(wake);
        m.begin(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::IOAudio2Connection && id == 2863) {
        // device.defs io_connect_map_memory_into_task. 21D61 IOKit
        // 0x1908939b4: the task's port descriptor at 24 (name at 28; a copied
        // send right, which arrives as MACH_MSG_TYPE_PORT_SEND), NDR at
        // 40, memory type at 48, address and size (u64, 4-byte packed) at 52
        // and 60, flags at 68; the reply is the result, address and size.
        if (req.size() != 72 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task);
        if (task != task_port_) {
            cpu.fault("IOAudio2Device mapping into another task", cpu.pc() - 4, 0);
            return false;
        }
        if (port->io_connection_closed) { m.begin(int32_t(0xe00002cdu)); return true; }
        uint64_t address = 0, size = 0;
        std::string unsupported;
        const auto kr = port->io_audio->map_memory(cpu.proc.mem, get<uint32_t>(req, 48), get<uint32_t>(req, 68),
                                                   address, size, unsupported);
        if (!unsupported.empty()) { cpu.fault(unsupported, cpu.pc() - 4, 0); return false; }
        m.begin(kr);
        if (!kr) {
            m.push<uint64_t>(address);
            m.push<uint64_t>(size);
        }
        return true;
    }
    if (port->kind == PortKind::IOAudio2Connection && id == 2864) {
        // device.defs io_connect_unmap_memory_from_task. 21D61 IOKit: the
        // task's port descriptor at 24 (name at 28), NDR at 40, the memory
        // type at 48 and the address (u64, 4-byte packed) at 52.
        if (req.size() != 60 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task);
        if (task != task_port_) {
            cpu.fault("IOAudio2Device unmapping from another task", cpu.pc() - 4, 0);
            return false;
        }
        if (port->io_connection_closed) { m.begin(int32_t(0xe00002cdu)); return true; }
        std::string unsupported;
        const auto kr = port->io_audio->unmap_memory(cpu.proc.mem, get<uint32_t>(req, 48), get<uint64_t>(req, 52), unsupported);
        if (!unsupported.empty()) { cpu.fault(unsupported, cpu.pc() - 4, 0); return false; }
        m.begin(kr);
        return true;
    }
    if (port->kind == PortKind::IOAudio2Connection && id == 2865) {
        // io_connect_method, parsed as for the VideoToolbox client below.
        if (req.size() < 84 || get<uint32_t>(req, 0) & 0x80000000u || get<uint32_t>(req, 36) > 16) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto selector = get<uint32_t>(req, 32);
        const uint32_t scalars = get<uint32_t>(req, 36);
        size_t at = 40 + 8 * size_t(scalars);
        const uint32_t inband = at + 4 <= req.size() ? get<uint32_t>(req, at) : UINT32_MAX;
        if (inband > 4096 || at + 4 + ((size_t(inband) + 3) & ~size_t(3)) + 40 != req.size()) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        at += 4 + ((size_t(inband) + 3) & ~size_t(3));
        const uint64_t ool_in = get<uint64_t>(req, at), ool_in_size = get<uint64_t>(req, at + 8);
        const uint32_t inband_out = get<uint32_t>(req, at + 16), scalar_out = get<uint32_t>(req, at + 20);
        const uint64_t ool_out = get<uint64_t>(req, at + 24), ool_out_size = get<uint64_t>(req, at + 32);
        auto scalar = [&](uint32_t i) { return get<uint64_t>(req, 40 + 8 * size_t(i)); };
        if (port->io_connection_closed) { m.begin(int32_t(0xe00002cdu)); return true; }
        auto shape = [&](uint32_t in) {
            return scalars == in && !inband && !scalar_out && !inband_out && !ool_in && !ool_in_size && !ool_out &&
                   !ool_out_size;
        };
        // The HAL's calls (ioaudio2.h). Which argument counts the driver's
        // dispatch table accepts for them is not known beyond what the HAL
        // sends, so any other shape stops here rather than guess an error.
        std::string unsupported;
        int32_t kr = 0;
        if (selector == 0 && shape(0)) kr = port->io_audio->start(unsupported);
        else if (selector == 1 && shape(0)) kr = port->io_audio->stop();
        else if (selector == 6 && shape(2)) kr = port->io_audio->set_stream_active(scalar(0), scalar(1), unsupported);
        else if (selector == 3 && !scalars && inband == 32 && !scalar_out && !inband_out && !ool_in && !ool_in_size &&
                 !ool_out && !ool_out_size)
            kr = port->io_audio->perform_config_change(req.data() + 44, unsupported);
        else unsupported = "IOAudio2DeviceUserClient selector " + std::to_string(selector) + " with " +
                           std::to_string(scalars) + " scalars, " + std::to_string(inband) + " bytes, " +
                           std::to_string(scalar_out) + " scalar and " + std::to_string(inband_out) + " byte outputs";
        if (!unsupported.empty()) { cpu.fault(unsupported, cpu.pc() - 4, 0); return false; }
        m.begin(kr);
        if (!kr) {
            m.push<uint32_t>(0);
            m.push<uint32_t>(0);
            m.push<uint64_t>(0);
        }
        return true;
    }
    if (port->kind == PortKind::VideoToolboxDriver && id == 2862) {        // io_service_open_extended, laid out as for IOCoreSurfaceRoot below.
        if (req.size() != 80 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 2 || req[38] != 17 || req[39] || req[51] != 1 ||
            get<uint32_t>(req, 52) != get<uint32_t>(req, 76)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task);
        if (task != task_port_) { m.begin(int32_t(0xe00002c2u)); return true; }
        if (get<uint32_t>(req, 52)) { m.begin(int32_t(0xe00002c7u)); return true; }
        if (const auto type = get<uint32_t>(req, 64)) {
            cpu.fault("AppleVideoToolboxParavirtualizationDriver connection type " + std::to_string(type),
                      cpu.pc() - 4, 0);
            return false;
        }
        auto connection = std::make_shared<Port>();
        connection->kind = PortKind::VideoToolboxConnection;
        connection->io_owner_pid = cpu.proc.pid;
        VideoToolboxConnection::Host host;
        IpcDomain* domain = domain_.get();
        host.domain_mutex = &domain->mutex;
        host.keep_domain = domain_;
        host.trace = cpu.proc.opts.trace_kernel;
        const std::weak_ptr<Port> self = connection;
        // xnu-10002.81.5 IOSharedDataQueue::sendDataAvailableNotification:
        // a header-only message (COPY_SEND, id 0) sent with a zero timeout,
        // so it is dropped while the port's queue is full (IODataQueue
        // allocates its notification port with a queue limit of 1).
        host.notify = [domain, self] {
            const auto client = self.lock();
            const auto target = client ? client->io_notification_wake : nullptr;
            if (!target || !target->active || target->queue.size() >= target->queue_limit) return;
            const uint32_t header[] = {17u << 8, 24, 0, 0, 0, 0};
            MachMessage message;
            message.bytes.resize(sizeof header);
            std::memcpy(message.bytes.data(), header, sizeof header);
            queue_message(*target, std::move(message));
            if (auto* owner = target->receiver; owner && !owner->process_.exiting && !owner->notify_event_queues(EventSource::Mach))
                owner->process_.record_fault(Fault{"VideoToolbox data queue notification could not schedule receiver"});
            domain->changed.notify_all();
        };
        host.surface = [domain](uint32_t id) -> std::shared_ptr<SurfaceObject> {
            for (const auto& weak : domain->surface_objects)
                if (auto object = weak.lock(); object && object->id == id) return object;
            return {};
        };
        const uint32_t pid = cpu.proc.pid;
        host.stop = [domain, pid](const std::string& why) {
            if (const auto task = domain->live_tasks.find(pid); task != domain->live_tasks.end())
                task->second->record_fault(Fault{why});
        };
        connection->video_toolbox = std::make_shared<VideoToolboxConnection>(std::move(host));
        connection->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, connection});
        m.push<uint64_t>(uint64_t(1) << 32);
        m.push<int32_t>(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::VideoToolboxConnection && id == 2816) {
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else {
            if (port->video_toolbox) port->video_toolbox->close();
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::VideoToolboxConnection && id == 2867) {
        // device.defs io_connect_set_notification_port_64. 21D61 IOKit
        // 0x190893cc8: port descriptor at 24 (name at 28), NDR at 40,
        // notification type at 48, reference (u64) at 52; 60 bytes.
        if (req.size() != 60 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto name = get<uint32_t>(req, 28);
        const auto* wake_entry = entry(name);
        auto wake = wake_entry ? wake_entry->port : nullptr;
        if (wake) port_deallocate(task_port_, name);
        // IOSharedDataQueue::setNotificationPort; type 0 is the guest's only
        // queue (VideoToolboxParavirtualizationSupport 0x21e116780).
        if (get<uint32_t>(req, 48) != 0 || !port->video_toolbox) {
            m.begin(int32_t(0xe00002c2u));
            return true;
        }
        port->io_notification_wake = std::move(wake);
        m.begin(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::VideoToolboxConnection && id == 2865) {
        // io_connect_method: selector at 32, scalar count and scalars from
        // 36, inband count and bytes, OOL input, then output counts and OOL
        // output (see the IOSurface user client below).
        if (req.size() < 84 || get<uint32_t>(req, 0) & 0x80000000u || get<uint32_t>(req, 36) > 16) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto selector = get<uint32_t>(req, 32);
        const uint32_t scalars = get<uint32_t>(req, 36);
        size_t at = 40 + 8 * size_t(scalars);
        const uint32_t inband = at + 4 <= req.size() ? get<uint32_t>(req, at) : UINT32_MAX;
        if (inband > 4096 || at + 4 + ((size_t(inband) + 3) & ~size_t(3)) + 40 != req.size()) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const size_t inband_at = at + 4;
        at = inband_at + ((size_t(inband) + 3) & ~size_t(3));
        const uint64_t ool_in = get<uint64_t>(req, at), ool_in_size = get<uint64_t>(req, at + 8);
        const uint32_t inband_out = get<uint32_t>(req, at + 16), scalar_out = get<uint32_t>(req, at + 20);
        const uint64_t ool_out = get<uint64_t>(req, at + 24), ool_out_size = get<uint64_t>(req, at + 32);
        auto scalar = [&](uint32_t i) { return get<uint64_t>(req, 40 + 8 * size_t(i)); };
        constexpr int32_t bad_argument = int32_t(0xe00002c2u);
        auto& vt = port->video_toolbox;
        if (!vt || !port->active) { m.begin(int32_t(0xe00002cdu)); return true; } // kIOReturnNotOpen
        // The guest library's calls (see vt_paravirt.h); IOUserClient2022
        // dispatch rejects other argument counts with kIOReturnBadArgument.
        auto shape = [&](uint32_t in, uint32_t in_bytes, uint32_t out) {
            return scalars == in && inband == in_bytes && scalar_out == out && !inband_out && !ool_in &&
                   !ool_in_size && !ool_out && !ool_out_size;
        };
        auto reply = [&](int32_t kr, std::initializer_list<uint64_t> values) {
            m.begin(kr);
            if (kr) return;
            m.push<uint32_t>(0);
            m.push<uint32_t>(uint32_t(values.size()));
            for (uint64_t v : values) m.push<uint64_t>(v);
            m.push<uint64_t>(0);
        };
        switch (selector) {
        case 0: {
            if (!shape(1, 0, 3)) { m.begin(bad_argument); return true; }
            std::array<uint64_t, 3> out{};
            const int32_t kr = vt->map_buffers(cpu.proc.mem, scalar(0), out);
            reply(kr, {out[0], out[1], out[2]});
            return true;
        }
        case 1: case 2: {
            if (!shape(0, 16, 0)) { m.begin(bad_argument); return true; }
            reply(vt->register_guest(req.data() + inband_at, selector == 1), {});
            return true;
        }
        case 3: {
            if (!shape(6, 0, 1)) { m.begin(bad_argument); return true; }
            std::array<uint32_t, 5> surfaces{};
            for (uint32_t i = 0; i < 5; ++i) surfaces[i] = uint32_t(scalar(i + 1));
            uint64_t status = 0;
            std::string unsupported;
            const int32_t kr = vt->send(scalar(0), surfaces, status, unsupported);
            if (!unsupported.empty()) {
                cpu.fault(unsupported, cpu.pc() - 4, 0);
                return false;
            }
            reply(kr, {status});
            return true;
        }
        case 4:
            if (!shape(0, 0, 0)) { m.begin(bad_argument); return true; }
            vt->drained();
            reply(0, {});
            return true;
        default:
            cpu.fault("AppleVideoToolboxParavirtualizationDriver selector " + std::to_string(selector) +
                      " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
    }
    if (port->kind == PortKind::IOSurfaceRoot && id == 2862) {
        // xnu-10002.81.5 device/device.defs io_service_open_extended and
        // IOUserClient.cpp is_io_service_open_extended. 21D61 IOKit
        // 0x190825650..0x19082568c packs task, OOL properties, NDR, type,
        // caller NDR and property count. The success reply ends in NDR/result.
        if (req.size() != 80 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 2 || req[38] != 17 || req[39] || req[51] != 1 ||
            get<uint32_t>(req, 52) != get<uint32_t>(req, 76)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task); // consume copyin reference
        if (task != task_port_) { m.begin(int32_t(0xe00002c2u)); return true; }
        if (get<uint32_t>(req, 52)) { m.begin(int32_t(0xe00002c7u)); return true; }
        const auto type = get<uint32_t>(req, 64);
        if (type) {
            cpu.fault("IOCoreSurfaceRoot unsupported connection type " + std::to_string(type), cpu.pc()-4, 0);
            return false;
        }
        auto connection = std::make_shared<Port>();
        connection->kind = PortKind::IOSurfaceConnection;
        connection->io_owner_pid = cpu.proc.pid;
        std::erase_if(domain_->surface_connections, [](const auto& p) { return p.expired(); });
        domain_->surface_connections.emplace_back(connection);
        // The reply, not an as-yet nonexistent guest name, owns the send
        // right until copyout. Abandoned replies close the new connection.
        connection->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, connection});
        m.push<uint64_t>(uint64_t(1) << 32); // little-endian NDR_record
        m.push<int32_t>(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::IOSurfaceConnection && id == 2816) {
        // IOUserClient.cpp is_io_service_close only closes once.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else if (port->io_owner_pid != cpu.proc.pid) {
            cpu.fault("IOSurface connection close from another task", cpu.pc()-4, 0); return false;
        } else {
            if (!close_surface_connection(cpu.proc.mem, *port)) {
                cpu.fault("IOSurface connection close of modified guest mapping", cpu.pc()-4, 0);
                return false;
            }
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::IOSurfaceConnection && id == 2866) {
        // xnu device.defs io_connect_async_method, IOUserClient.cpp
        // is_io_connect_async_method. 21D61 IOKit 0x19081a120..0x19081a298.
        if (req.size() < 104 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 17 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto name = get<uint32_t>(req, 28);
        const auto* wake_entry = entry(name);
        auto wake = wake_entry ? wake_entry->port : nullptr;
        if (wake) port_deallocate(task_port_, name); // hold port object independently of its guest name
        const auto refs = get<uint32_t>(req, 48);
        if (refs > 8 || req.size() < 104 + 8 * refs) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto selector = get<uint32_t>(req, 52 + 8 * refs);
        if (selector != 40 || port->io_connection_closed) {
            cpu.fault("IOSurface async selector " + std::to_string(selector) +
                (port->io_connection_closed ? " on closed connection" : " is unimplemented"), cpu.pc()-4, 0);
            return false;
        }
        // IOSurface 0x1a9bfc97c..9bc supplies [reserved, callback, refcon].
        // The kext stores all three (0xfffffff029ceae38..ae4c) and rejects
        // duplicate refcon (0xfffffff029d11ef4..1f40).
        if (!wake || refs != 3 || req.size() != 128 ||
            std::any_of(req.begin()+80, req.end(), [](uint8_t v) { return v != 0; }) ||
            !port->io_surface_listeners.emplace(get<uint64_t>(req, 68),
                Port::IOSurfaceListener{wake, get<uint64_t>(req, 60)}).second) {
            m.begin(int32_t(0xe00002c2u)); return true;
        }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
        return true;
    }
    if (port->kind == PortKind::IOSurfaceConnection && id == 2865) {
        // io_connect_method, device.defs. 21D61 IOKit client 0x1908067fc
        // through 0x19080691c. Selector 13 has no inputs or scalar outputs.
        if (req.size() < 84 || get<uint32_t>(req, 0) & 0x80000000u) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto selector = get<uint32_t>(req, 32);
        if (selector >= 46 && selector <= 48 && !port->io_connection_closed) {
            // 21D61 IOSurfaceRootUserClient 0xfffffff027d0c328 + 40 * selector.
            // Create returns a Mach name and the independent system-wide ID.
            // Ensure and flush take a send right, not an ID.
            const bool create = selector == 46;
            const size_t pos = create ? 40 : 48;
            const auto count = get<uint32_t>(req, pos);
            const size_t tail = pos + 4 + ((size_t(count) + 3) & ~size_t(3));
            constexpr auto invalid = int32_t(0xe00002c2u);
            if (req.size() != tail + 40 || get<uint32_t>(req, 36) != (create ? 0u : 1u) ||
                get<uint32_t>(req, tail + 16) || get<uint32_t>(req, tail + 20) != (create ? 2u : 0u) ||
                get<uint64_t>(req, tail + 24) || get<uint64_t>(req, tail + 32)) {
                m.begin(invalid); return true;
            }
            const auto address = get<uint64_t>(req, tail), length = get<uint64_t>(req, tail + 8);
            std::vector<uint8_t> buffer;
            const uint8_t* data = req.data() + pos + 4;
            if (address || length) {
                if (!address || count || !length || length > (1u << 20)) { m.begin(invalid); return true; }
                buffer.resize(size_t(length));
                if (!cpu.proc.mem.read(address, buffer.data(), buffer.size())) { m.begin(int32_t(0xe00002c8u)); return true; }
                data = buffer.data();
            }
            CfValue properties;
            std::string error;
            if (!decode_osserialize_binary(data, length ? buffer.size() : count, properties, error) ||
                properties.type != CfValue::Type::Dictionary) { m.begin(invalid); return true; }
            if (create) {
                if (!domain_->next_surface_pool) { m.begin(invalid); return true; }
                auto right = std::make_shared<Port>();
                right->kind = PortKind::IOSurfaceMemoryPool;
                auto pool = right->surface_pool = std::make_shared<SurfacePool>();
                pool->id = domain_->next_surface_pool++;
                pool->owner = cpu.proc.unique_id;
                // 0xfffffff029d15160..154cc: both flags default on, initial
                // reservations are best effort, the entitlement is optional.
                if (auto v = properties.find("IOSurfaceMemoryPoolZerofillEnabled"); v && v->type == CfValue::Type::Bool)
                    pool->zero_fill = v->boolean;
                if (auto v = properties.find("IOSurfaceMemoryPoolCacheModeSwitchEnabled"); v && v->type == CfValue::Type::Bool)
                    pool->switch_mode = v->boolean;
                if (auto v = properties.find("IOSurfaceMemoryPoolEntitlement"); v && v->type == CfValue::Type::String)
                    pool->entitlement = v->string;
                ensure_surface_pool(*domain_, *pool, properties);
                domain_->surface_pools.emplace(pool->id, pool);
                const auto name = copyout_send_right(right, 17);
                m.begin(KERN_SUCCESS);
                m.push<uint32_t>(0); m.push<uint32_t>(2);
                m.push<uint64_t>(name); m.push<uint64_t>(pool->id); m.push<uint64_t>(0);
            } else {
                // 0xfffffff029d10408, 0xfffffff029d10594: import the task's
                // IOKit object, then dynamic-cast it to IOSurfaceMemoryPool.
                auto source = entry(get<uint32_t>(req, 40));
                if (!source || !source->send_refs || !source->port || !source->port->active ||
                    !source->port->surface_pool) { m.begin(invalid); return true; }
                auto& pool = *source->port->surface_pool;
                if (selector == 48) pool.free.clear(); // 0xfffffff029d18224
                else if (!ensure_surface_pool(*domain_, pool, properties)) { m.begin(invalid); return true; }
                m.begin(KERN_SUCCESS);
                m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            }
            return true;
        }
        if (selector == 35 && !port->io_connection_closed) {
            // 21D61 IOSurfaceClientCreateMachPortWithOptions / user-client
            // 0xfffffff029d0c518: two u64 scalars, truncated to u32.
            if (req.size() != 100 || get<uint32_t>(req,36) != 2 ||
                get<uint32_t>(req,56) || get<uint64_t>(req,60) || get<uint64_t>(req,68) ||
                get<uint32_t>(req,76) || get<uint32_t>(req,80) != 1 ||
                get<uint64_t>(req,84) || get<uint64_t>(req,92)) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto found = port->surfaces.find(get<uint32_t>(req,40));
            if (found == port->surfaces.end()) { m.begin(int32_t(0xe00002c2u)); return true; }
            const uint32_t options = get<uint32_t>(req,48);
            // Bit 0 selects the wired wrapper (0xfffffff029d076cc ->
            // 0xfffffff029d193f0): its init (0xfffffff029d194bc) runs the
            // ordinary one with bit 1 added, so it holds no use count, then
            // prepare()s the surface's memory descriptor and counts the wiring
            // in the surface (+0x458) until the wrapper is freed. Surface
            // memory here is committed host memory that never pages out, so
            // preparing it always succeeds and leaves nothing else to observe.
            const bool wired = options & 1;
            // Each factory allocates a new IOSurfaceSendRight wrapper; type
            // IKOT_IOKIT_IDENT=27 (IOUserClient.cpp copyPortNameForObjectInTask).
            // The wrapper holds the object, not this connection or source VA.
            auto exported = std::make_shared<Port>();
            exported->kind = PortKind::IOSurfaceSendRight;
            exported->surface_send_right = std::make_shared<SurfaceSendRight>();
            auto& wrapper = *exported->surface_send_right;
            wrapper.surface = found->second.object;
            wrapper.holds_use = !(options & 2) && !wired;
            if (wrapper.holds_use) change_surface_use(*wrapper.surface, 0, true);
            const uint32_t name = copyout_send_right(exported, 17);
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(1); m.push<uint64_t>(name); m.push<uint64_t>(0);
            return true;
        }
        if (selector >= 36 && selector <= 39 && !port->io_connection_closed) {
            // IOSurfaceSharedEvent (shared_event.cpp): scalars only, the
            // counts of the external-method table (libIOSurface 0x1a9bfaacc,
            // 0x1a9c01a98, 0x1a9c01e5c; the wrappers 0xfffffff029d0c564..c604).
            static constexpr uint32_t inputs[]{1, 2, 1, 5}, outputs[]{2, 0, 4, 0};
            const uint32_t in = inputs[selector - 36], out = outputs[selector - 36];
            const size_t tail = 40 + 8 * size_t(in);
            if (req.size() != tail + 44 || get<uint32_t>(req,36) != in || get<uint32_t>(req,tail) ||
                get<uint64_t>(req,tail+4) || get<uint64_t>(req,tail+12) || get<uint32_t>(req,tail+20) ||
                get<uint32_t>(req,tail+24) != out || get<uint64_t>(req,tail+28) || get<uint64_t>(req,tail+36)) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto scalar = [&](size_t k) { return get<uint64_t>(req, 40 + 8 * k); };
            const auto name = uint32_t(scalar(0));
            std::array<uint64_t, 4> result{};
            uint32_t kr = 0;
            if (selector == 36) {
                uint32_t made = 0;
                kr = create_shared_event(*port, scalar(0), made, result[1]);
                result[0] = made;
            } else if (selector == 37) kr = set_shared_event(cpu, name, scalar(1));
            else if (selector == 38) kr = query_shared_event(*port, name, result);
            else kr = notify_shared_event(cpu, *port, name, scalar(1), scalar(2), scalar(3), scalar(4));
            m.begin(int32_t(kr));
            if (!kr) {
                m.push<uint32_t>(0); m.push<uint32_t>(out);
                for (uint32_t k = 0; k < out; ++k) m.push<uint64_t>(result[k]);
                m.push<uint64_t>(0);
            }
            return true;
        }
        if (selector == 34 && !port->io_connection_closed) {
            // 21D61 0xfffffff029d0de24: one port-name scalar, 0xa68 output.
            // copyObjectForPortNameInTask borrows a SEND of IKOT_IOKIT_IDENT.
            if (req.size() != 92 || get<uint32_t>(req,36) != 1 ||
                get<uint32_t>(req,48) || get<uint64_t>(req,52) || get<uint64_t>(req,60) ||
                get<uint32_t>(req,68) != surface_reply_size || get<uint32_t>(req,72) ||
                get<uint64_t>(req,76) || get<uint64_t>(req,84)) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto* source = entry(get<uint32_t>(req,40));
            if (!source || !source->send_refs || !source->port || !source->port->active ||
                source->port->kind != PortKind::IOSurfaceSendRight) {
                m.begin(int32_t(0xe00002bfu)); return true;
            }
            const auto& wrapper = source->port->surface_send_right;
            if (!wrapper || !wrapper->surface) { m.begin(int32_t(0xe00002c2u)); return true; }
            std::array<uint8_t, surface_reply_size> output{};
            const auto kr = import_surface(cpu, *port, wrapper->surface, output);
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(uint32_t(output.size()));
                m.reply.insert(m.reply.end(), output.begin(), output.end());
                m.push<uint32_t>(0); m.push<uint64_t>(0);
            }
            return true;
        }
        if ((selector == 21 || selector == 44) && !port->io_connection_closed) {
            // 21D61 IOSurfaceRootUserClient (0xfffffff029d0bf0c): four
            // uint64 scalars consumed as 32-bit values, no structure or outputs.
            constexpr int32_t bad_argument = int32_t(0xe00002c2u);
            if (req.size() != 116 || get<uint32_t>(req, 36) != 4 ||
                std::any_of(req.begin() + 72, req.end(), [](uint8_t v) { return v != 0; })) {
                m.begin(bad_argument); return true;
            }
            const auto name = get<uint32_t>(req, 48);
            const auto* target = entry(name);
            Process* owner_task = nullptr;
            if (selector == 44) {
                // 21D61 IOSurfaceRootUserClient 0xfffffff029d0c668 calls
                // task_id_token_port_name_to_task before looking up the
                // surface. kern/task_ident.c resolves proc_ident without
                // 3458's task-port flavor/MAC conversion and retains no name.
                // The driver maps every failed conversion to BadArgument.
                if (name && name != UINT32_MAX && target && target->send_refs && target->port &&
                    target->port->active && target->port->kind == PortKind::TaskIdentityToken &&
                    target->port->task_identity) {
                    const auto& identity = *target->port->task_identity;
                    const auto found = domain_->live_tasks.find(identity.pid);
                    if (found != domain_->live_tasks.end() && !found->second->exiting &&
                        found->second->unique_id == identity.unique_id &&
                        found->second->pid_version == identity.pid_version) owner_task = found->second;
                }
            } else if (target && target->send_refs && target->port && target->port->active &&
                       target->port->kind == PortKind::Task) {
                const auto found = domain_->live_tasks.find(uint32_t(target->port->object));
                if (found != domain_->live_tasks.end()) {
                    const auto* control = found->second->kernel.entry(found->second->kernel.task_port_);
                    if (control && control->port == target->port) owner_task = found->second;
                }
            }
            auto surface = port->surfaces.find(get<uint32_t>(req, 40));
            if (!owner_task || surface == port->surfaces.end() || surface->second.released) {
                m.begin(bad_argument); return true;
            }
            const uint32_t owner = owner_task->pid, flags = get<uint32_t>(req, 64);
            const int tag = get<int32_t>(req, 56);
            // XNU IOMemoryDescriptor::memoryReferenceSetOwnership forwards
            // vm_user.c mach_memory_entry_ownership's privilege and tag errors.
            if (owner != uint32_t(cpu.proc.pid) || (flags & 3) || tag == 2) {
                const auto& sig = cpu.proc.executable_signature;
                const auto allowed = sig ? signed_boolean_entitlement(*sig, "com.apple.private.memory.ownership_transfer")
                                         : std::optional<bool>(false);
                if (!allowed) { cpu.fault("IOSurface ownership entitlement decoding", cpu.pc()-4, 0); return false; }
                if (!*allowed) { m.begin(8); return true; } // KERN_NO_ACCESS
            }
            if (tag < -1 || tag > 5 || (flags & ~3u)) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            surface->second.object->ledger_owner = owner;
            surface->second.object->ledger_owner_identity = TaskIdentity{owner_task->unique_id, owner, owner_task->pid_version};
            if (tag != -1) surface->second.object->ledger_tag = tag;
            surface->second.object->no_footprint = (flags & 3) != 0;
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if (selector == 0 && !port->io_connection_closed) {
            std::array<uint8_t, surface_reply_size> surface{};
            std::string missing;
            const auto kr = create_surface(cpu, *port, *domain_, req, surface, missing);
            if (!missing.empty()) { cpu.fault(missing, cpu.pc()-4, 0); return false; }
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(uint32_t(surface.size()));
                m.reply.insert(m.reply.end(), surface.begin(), surface.end());
                m.push<uint32_t>(0);
                m.push<uint64_t>(0);
            }
            return true;
        }
        if (selector == 27 && !port->io_connection_closed) {
            // 21D61 IOSurfaceRootUserClient external-method table, record 27:
            // exactly 0x88 inline input bytes, no scalars or output.
            constexpr size_t input = 44, length = 0x88, tail = input + length;
            if (req.size() != tail + 40 || get<uint32_t>(req,36) || get<uint32_t>(req,40) != length ||
                std::any_of(req.begin()+tail, req.end(), [](uint8_t b) { return b != 0; })) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto found = port->surfaces.find(get<uint32_t>(req,input+0x80));
            if (found == port->surfaces.end() || found->second.released) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            // IOSurface.kext 0xfffffff029d0f7d0 forwards the mask at +0x78.
            // 0xfffffff029cfb9e8 updates these 16 fields in shared state.
            // The encoded input length at +0x70 is not used by the driver.
            static constexpr struct { uint8_t offset, size; } fields[] = {
                {0,32}, {32,16}, {48,8}, {56,1}, {57,1}, {58,1}, {59,1}, {60,1},
                {61,1}, {62,1}, {63,1}, {64,24}, {88,4}, {92,8}, {100,1}, {104,8}
            };
            const auto mask = get<uint64_t>(req,input+0x78);
            auto* state = found->second.object->storage->state;
            for (unsigned bit = 0; bit < std::size(fields); ++bit) {
                if (!(mask & (uint64_t{1} << bit))) continue;
                const auto [offset, size] = fields[bit];
                std::memcpy(state+0x30+offset, req.data()+input+offset, size);
                if (bit == 5) {
                    const uint32_t mirrored = req[input+offset];
                    std::memcpy(state+0x24, &mirrored, sizeof mirrored);
                }
            }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if ((selector == 9 || selector == 11) && !port->io_connection_closed) {
            std::string missing;
            uint32_t generation = 0;
            const auto kr = change_surface_value(cpu, *port, req, generation, missing);
            if (!missing.empty()) { cpu.fault(missing, cpu.pc()-4, 0); return false; }
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(4); m.push<uint32_t>(generation);
                m.push<uint32_t>(0); m.push<uint64_t>(0);
            }
            return true;
        }
        if (selector == 10 && !port->io_connection_closed) {
            std::string missing;
            std::vector<uint8_t> inband;
            uint64_t out_size = 0;
            const auto kr = copy_surface_values(cpu,*port,req,inband,out_size,missing);
            if (!missing.empty()) { cpu.fault(missing,cpu.pc()-4,0); return false; }
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(uint32_t(inband.size()));
                m.reply.insert(m.reply.end(),inband.begin(),inband.end());
                m.push<uint32_t>(0); m.push<uint64_t>(out_size);
            }
            return true;
        }
        if (selector == 20 && !port->io_connection_closed) {
            // IOSurfaceClientSetPurgeable (21D61 0x1a9bfc9f0), driver
            // 0xfffffff029d0bec0: two input scalars, one output scalar.
            // IOSurfaceTypes.h states 0/1/2/3: nonvolatile/volatile/empty/query.
            if (req.size() != 100 || get<uint32_t>(req,36) != 2 ||
                get<uint32_t>(req,56) || get<uint64_t>(req,60) || get<uint64_t>(req,68) ||
                get<uint32_t>(req,76) || get<uint32_t>(req,80) != 1 ||
                get<uint64_t>(req,84) || get<uint64_t>(req,92) ||
                get<uint64_t>(req,40) > UINT32_MAX || get<uint64_t>(req,48) > 3) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            auto it = port->surfaces.find(uint32_t(get<uint64_t>(req,40)));
            if (it == port->surfaces.end() || it->second.released) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            auto& surface = it->second;
            const auto previous = surface.object->purgeable;
            const auto state = uint32_t(get<uint64_t>(req,48));
            if (state != 3) {
                if (state == 2) {
                    // Discard pixels, never the shared control page.
                    std::vector<uint8_t> zeros(size_t(surface.pixel_size));
                    if (!cpu.proc.mem.write(surface.address,zeros.data(),zeros.size())) {
                        m.begin(int32_t(0xe00002c2u)); return true;
                    }
                    // Split-state surfaces have WC pixel storage. Complete
                    // those stores before publishing the purgeable state.
                    if (surface.state_mapped_size) _mm_sfence();
                }
                surface.object->purgeable = state;
            }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(1); m.push<uint64_t>(previous); m.push<uint64_t>(0);
            return true;
        }
        if (selector == 5 && !port->io_connection_closed) {
            // 21D61 IOSurfaceRootUserClient record 5 (0xfffffff029d0b85c ->
            // 0xfffffff029d0e050): two scalars, truncated to u32, no output.
            // 0xfffffff029cfab68 stores the YCbCr matrix at +0xbc and +0x1be
            // and in the shared state (+0x24 as u32, +0x6a as a byte, the
            // field selector 27 bit 5 also writes); it always succeeds.
            if (req.size() != 100 || get<uint32_t>(req,36) != 2 ||
                get<uint32_t>(req,56) || get<uint64_t>(req,60) || get<uint64_t>(req,68) ||
                get<uint32_t>(req,76) || get<uint32_t>(req,80) ||
                get<uint64_t>(req,84) || get<uint64_t>(req,92)) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto found = port->surfaces.find(get<uint32_t>(req,40));
            if (found == port->surfaces.end() || found->second.released) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const uint32_t matrix = get<uint32_t>(req,48);
            found->second.object->ycbcr_matrix = matrix;
            auto* state = found->second.object->storage->state;
            std::memcpy(state+0x24, &matrix, sizeof matrix);
            state[0x6a] = uint8_t(matrix);
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if (selector == 41 && !port->io_connection_closed) {
            // 21D61 IOSurface.kext 0xfffffff029d0c624..c630 calls the removal
            // routine: compare listener refcon at +0x48, remove the matching
            // entry (0xfffffff029d100d4..10124), otherwise kIOReturnBadArgument.
            if (req.size() != 92 || get<uint32_t>(req, 36) != 1 ||
                std::any_of(req.begin()+48, req.end(), [](uint8_t v) { return v != 0; }) ||
                !port->io_surface_listeners.erase(get<uint64_t>(req, 40))) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if (selector == 43 && !port->io_connection_closed) {
            // IOSurfaceClientInitDetachModeCode / SetDetachModeCode (21D61
            // 0x1a9c00978, 0x1a9c00a54): surface ID, mask, value, time.
            // IOSurface.kext 0xfffffff029d0c650 -> 0xfffffff029d1204c ->
            // 0xfffffff029d00040: a time other than 0 goes to +0x10 of the
            // surface's second shared block (+0x390), the masked bits of the
            // value to +0x28. The first block keeps the tiled flag at +0x14.
            constexpr size_t input = 40, tail = input + 4*8;
            if (req.size() != tail + 44 || get<uint32_t>(req,36) != 4 ||
                std::any_of(req.begin()+tail, req.end(), [](uint8_t b) { return b != 0; })) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto found = port->surfaces.find(get<uint32_t>(req,input));
            if (found == port->surfaces.end() || found->second.released) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto mask = get<uint64_t>(req,input+8), value = get<uint64_t>(req,input+16), time = get<uint64_t>(req,input+24);
            auto* times = found->second.object->storage->times;
            if (time) std::memcpy(times+0x10, &time, sizeof time);
            uint64_t code;
            std::memcpy(&code, times+0x28, sizeof code);
            code = (code & ~mask) | (value & mask);
            std::memcpy(times+0x28, &code, sizeof code);
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if (selector != 13 || port->io_connection_closed) {
            cpu.fault("IOSurface user client selector " + std::to_string(selector) +
                (port->io_connection_closed ? " on closed connection" : " is unimplemented"), cpu.pc()-4, 0);
            return false;
        }
        // IOUserClient2022::dispatchExternalMethod checks the exact sizes.
        if (req.size() != 84 || get<uint32_t>(req, 36) || get<uint32_t>(req, 40) ||
            get<uint64_t>(req, 44) || get<uint64_t>(req, 52) || get<uint32_t>(req, 60) != 24 ||
            get<uint32_t>(req, 64) || get<uint64_t>(req, 68) || get<uint64_t>(req, 76)) {
            m.begin(int32_t(0xe00002c2u)); // kIOReturnBadArgument
            return true;
        }
        // 21D61 IOSurface.kext 0xfffffff029d0bd64..bd9c: five limits,
        // entitlement flag (+20), spare byte, version (+22).
        const auto& sig = cpu.proc.executable_signature;
        bool privileged = false;
        for (const char* key : {"com.apple.private.iosurfaceinfo", "com.apple.private.IOSurface.protected-access"}) {
            auto enabled = sig ? signed_boolean_entitlement(*sig, key) : std::optional<bool>(false);
            if (!enabled) { cpu.fault(std::string("IOSurface cannot decode entitlement ") + key, cpu.pc()-4, 0); return false; }
            privileged |= *enabled;
        }
        // The root combines alignment masks with OR, limits with MIN
        // (0xfffffff029d07e68..7ea4). Use D3D12 texture copy footprints for
        // this virtual graphics provider. The row limit is the driver's
        // initial signed 32-bit maximum (0xfffffff029d05a1c).
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(24);
        m.push<uint32_t>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        m.push<uint32_t>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
        m.push<uint32_t>(INT32_MAX); // bytes per row
        m.push<uint32_t>(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION); // width
        m.push<uint32_t>(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION); // height
        m.push<uint32_t>((1u << 16) | uint32_t(privileged));
        m.push<uint32_t>(0); // scalar_outputCnt
        m.push<uint64_t>(0); // ool_output_size
        return true;
    }
#endif
    if (port->kind == PortKind::MainDevice && id == 2877) {
        // xnu-10002.81.5 device/device.defs io_server_version (no inputs),
        // IOUserClient.cpp is_io_server_version and device/device_types.h.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else {
            m.begin(KERN_SUCCESS);
            m.push<uint64_t>(20210810);
        }
        return true;
    }
    if (port->kind == PortKind::Host && id == 205) {
        // xnu-10002.81.5 mach/mach_host.defs host_get_io_main, kern/host.c
        // host_get_special_port, and device/device_init.c device_service_create:
        // a send right to one permanent IKOT_MAIN_DEVICE per boot.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (!domain_->main_device) {
            domain_->main_device = std::make_shared<Port>();
            domain_->main_device->kind = PortKind::MainDevice;
        }
        m.port_reply(copyout_send_right(domain_->main_device, 17 /* MACH_MSG_TYPE_PORT_SEND */));
        return true;
    }

    if (port->kind == PortKind::Host && id == 206) {  // host_get_clock_service(host, clock_id, &clock_serv)
        const int32_t clock_id = get<int32_t>(req, 32);
        if (clock_id != 0 && clock_id != 1) {  // SYSTEM_CLOCK, CALENDAR_CLOCK
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        m.port_reply(clock_port(uint32_t(clock_id)));
        return true;
    }

    if (port->kind == PortKind::Host && id == 412) {
        // xnu-10002.81.5 mach/host_priv.defs host_get_special_port_from_user
        // takes host_priv_t. ipc_host.c convert_port_to_host_priv accepts
        // IKOT_HOST_PRIV; a task that is not the superuser has IKOT_HOST.
        // host.c rejects HOST_PRIV_NULL with KERN_INVALID_ARGUMENT before
        // inspecting the selector.
        const bool valid = req.size() == 40 && !(get<uint32_t>(req, 0) & 0x80000000u);
        const int32_t which = valid ? get<int32_t>(req, 36) : 0;
        // host_get_special_port_from_user: HOST_SECURITY_PORT (0) and ids
        // outside 0...HOST_MAX_SPECIAL_PORT (33) are invalid; no task here is
        // a driver (task_is_driver).
        if (!valid || port->object != kHostPrivObject || which <= 0 || which > 33) {
            m.begin(valid ? KERN_INVALID_ARGUMENT : MIG_BAD_ARGUMENTS);
            return true;
        }
        // host_get_special_port: realhost's host and host_priv ports, and
        // main_device_port for HOST_IO_MAIN_PORT.
        if (which == 1 || which == 2) {
            m.port_reply(copyout_send_right(host_port_for(which == 2), 17 /* MACH_MSG_TYPE_PORT_SEND */));
            return true;
        }
        if (which == 3) {
            if (!domain_->main_device) {
                domain_->main_device = std::make_shared<Port>();
                domain_->main_device->kind = PortKind::MainDevice;
            }
            m.port_reply(copyout_send_right(domain_->main_device, 17));
            return true;
        }
        // The other ports are registered by user space (launchd's
        // HostSpecialPort jobs, daemons through host_set_special_port); that
        // registry is not kept here.
        cpu.fault("host_get_special_port " + std::to_string(which) + " (registered by user space) is not implemented",
                  cpu.pc() - 4, 0);
        return false;
    }

    if (port->kind == PortKind::Host && id == 228) {
        // xnu-10002.81.5 mach/mach_host.defs host_set_multiuser_config_flags
        // (host_priv_t, uint32_t) and kern/host.c: HOST_PRIV_NULL (a host port
        // that is not host_priv, convert_port_to_host_priv) is
        // KERN_INVALID_ARGUMENT; otherwise commpage_update_multiuser_config
        // stores the value as given in _COMM_PAGE_MULTIUSER_CONFIG (+0x108),
        // where libsyscall's host_get_multiuser_config_flags and
        // host_check_multiuser_mode read it.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (port->object != kHostPrivObject) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        const uint32_t config = get<uint32_t>(req, 32);
        if (!domain_->commpages)
            domain_->commpages = std::make_shared<CommPages>(ipa_device_is_m2_ipad(&cpu.proc.opts.display));
        domain_->commpages->set_multiuser_config(config);
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[host] multiuser config 0x%x by pid %u\n", config, cpu.proc.pid);
        m.begin(KERN_SUCCESS);
        return true;
    }

    if (port->kind == PortKind::Clock && id == 1000) {  // clock_get_time(clock, &mach_timespec_t{u32 sec, i32 nsec})
        int64_t ns;
        if (port->object == 0) {
            ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        } else {
            ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(uint32_t(ns / 1000000000));
        m.push<int32_t>(int32_t(ns % 1000000000));
        return true;
    }

    if (port->kind == PortKind::Task && id == 3418) {  // semaphore_create(task, &semaphore, policy, value)
        // xnu-10002.81.5 mach/task.defs, kern/sync_sema.c semaphore_create,
        // mach/sync_policy.h SYNC_POLICY_USER_MASK and kern/waitq.c waitq_init.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto policy = get<uint32_t>(req, 32);
        const int32_t value = get<int32_t>(req, 36);
        if (value < 0 || (policy & ~6u)) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        const auto owner = domain_->live_tasks.find(uint32_t(port->object));
        if (owner == domain_->live_tasks.end() || owner->second->exiting) {
            m.begin(16 /* KERN_INVALID_TASK */); return true;
        }
        auto& task = *owner->second;
        auto* control = task.kernel.entry(task.kernel.task_port_);
        if (!control || control->port != port) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto s = std::make_shared<Port>();
        s->kind = PortKind::Semaphore;
        s->sem_count = value;
        s->sem_lifo = (policy & 2) != 0;
        s->sem_owner = TaskIdentity{task.unique_id, task.pid, task.pid_version};
        auto& owned = task.kernel.owned_semaphores_;
        std::erase_if(owned, [](const auto& weak) { auto old = weak.lock(); return !old || !old->sem_owner; });
        owned.push_back(s);
        // convert_semaphore_to_port donates a send-group reference to the
        // MIG reply; an unreceived reply must not leave a hidden space name.
        s->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, std::move(s)});
        return true;
    }

    if (port->kind == PortKind::Task && id == 3419) {  // semaphore_destroy(task, semaphore) - semaphore sent as port descriptor
        // xnu-10002.81.5 mach/task.defs semaphore_consume_ref_t, kern/sync_sema.c
        // semaphore_destroy_internal: consume one moved send ref and wake waiters with THREAD_RESTART.
        if (req.size() != 40 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[39] != 0 || req[38] != 17) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const uint32_t name = get<uint32_t>(req, 28);
        PortEntry* e = entry(name);
        const auto semaphore = e && e->port && e->port->kind == PortKind::Semaphore ? e->port : nullptr;
        const auto owner = domain_->live_tasks.find(uint32_t(port->object));
        auto* task = owner == domain_->live_tasks.end() ? nullptr : owner->second;
        auto* control = task ? task->kernel.entry(task->kernel.task_port_) : nullptr;
        const bool valid_task = control && control->port == port;
        m.begin(semaphore && valid_task ? KERN_SUCCESS : KERN_INVALID_ARGUMENT);
        // sync_sema.c semaphore_destroy only deactivates when task is the
        // owner. A different valid task still consumes the passed ref.
        if (semaphore && valid_task && semaphore->sem_owner &&
            semaphore->sem_owner->unique_id == task->unique_id) {
            deactivate_semaphore(*semaphore);
        }
        if (name && name != UINT32_MAX) port_deallocate(task_port_, name);
        return true;
    }

    // xnu-10002.81.5 osfmk/mach/memory_entry.defs routine 4902 and vm/vm_user.c
    // mach_memory_entry_ownership_from_user / mach_memory_entry_ownership.
    if (port->kind == PortKind::MemoryEntry && id == 4902) {
        // owner: mach_port_t sent COPY_SEND, received as MOVE_SEND.
        if (req.size() != 56 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39] != 0) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto name = get<uint32_t>(req, 28);
        const int tag = get<int32_t>(req, 48);
        const auto flags = get<uint32_t>(req, 52);
        // A task identity token or a task control port names the owner; any
        // other right converts to TASK_NULL, which leaves the owner unchanged.
        Process* owner_task = nullptr;
        if (const auto* target = entry(name); name && name != UINT32_MAX && target && target->send_refs &&
                                              target->port && target->port->active) {
            if (target->port->kind == PortKind::TaskIdentityToken && target->port->task_identity) {
                const auto& identity = *target->port->task_identity;
                const auto found = domain_->live_tasks.find(identity.pid);
                if (found != domain_->live_tasks.end() && !found->second->exiting &&
                    found->second->unique_id == identity.unique_id &&
                    found->second->pid_version == identity.pid_version) owner_task = found->second;
            } else if (target->port->kind == PortKind::Task) {
                const auto found = domain_->live_tasks.find(uint32_t(target->port->object));
                if (found != domain_->live_tasks.end()) {
                    const auto* control = found->second->kernel.entry(found->second->kernel.task_port_);
                    if (control && control->port == target->port) owner_task = found->second;
                }
            }
        }
        // The right is consumed on success and destroyed with the request on failure.
        if (name && name != UINT32_MAX) port_deallocate(task_port_, name);
        if ((owner_task && owner_task != &cpu.proc) || (flags & 3) || tag == 2 /* VM_LEDGER_TAG_NETWORK */) {
            const auto& sig = cpu.proc.executable_signature;
            const auto allowed = sig ? signed_boolean_entitlement(*sig, "com.apple.private.memory.ownership_transfer")
                                     : std::optional<bool>(false);
            if (!allowed) { cpu.fault("memory ownership entitlement decoding", cpu.pc() - 4, 0); return false; }
            if (!*allowed) { m.begin(8 /* KERN_NO_ACCESS */); return true; }
        }
        if ((flags & ~3u) || (tag != -1 && (tag < 0 || tag > 5))) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        const auto& backing = port->memory_backing;
        // is_fully_owned: every object has an owner. Only purgeable objects
        // get one when created (vm_map_enter, vm_purgeable_nonvolatile_enqueue).
        if (!backing || backing->pieces.empty() ||
            std::any_of(backing->pieces.begin(), backing->pieces.end(), [](const auto& piece) { return !piece.purgeable; })) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        // The entry must cover each whole object (is_object: entry offset and
        // size; is_copy: each copy entry). Objects before a failing one keep
        // their change, as in the copy loop.
        int32_t kr = KERN_SUCCESS;
        for (const auto& piece : backing->pieces) {
            const auto covered = backing->single_object ? backing->size : piece.size;
            if (piece.offset != 0 || covered != piece.purgeable->size) { kr = KERN_INVALID_ARGUMENT; break; }
            if (tag != -1) piece.purgeable->ledger_tag = tag;
            // vm_object_ownership_change sets the flag on every call.
            // VM_LEDGER_FLAG_NO_FOOTPRINT_FOR_DEBUG was converted to
            // VM_LEDGER_FLAG_NO_FOOTPRINT once the entitlement is known.
            piece.purgeable->no_footprint = (flags & 3) != 0;
            // An owner of TASK_NULL leaves the owner. WebKit's GPU process
            // hands the memory it makes for a page to that page's process.
            if (owner_task && !owner_task->mem.take_purgeable_ownership(piece.purgeable)) {
                kr = 6; // KERN_RESOURCE_SHORTAGE
                break;
            }
            if (backing->single_object) break;
        }
        m.begin(kr);
        return true;
    }
    {
        // The request words help to identify the layout of the missing routine.
        std::string words;
        for (size_t at = 0; at + 4 <= req.size() && at < 512; at += 4) {
            char b[12];
            std::snprintf(b, sizeof b, " %08x", get<uint32_t>(req, at));
            words += b;
        }
        std::fprintf(stderr, "[mig] unimplemented %u request:%s\n", unsigned(id), words.c_str());
    }
    cpu.fault(std::string("unimplemented MIG routine ") + std::to_string(id) + " on " + object_name(port->kind) +
                  " port (request " + std::to_string(req.size()) + " bytes)",
              cpu.pc() - 4, 0);
    (void)KERN_INVALID_ARGUMENT;
    (void)MIG_BAD_ARGUMENTS;
    return false;
}

}  // namespace ipa
