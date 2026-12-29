#pragma once
// The IODeviceTree plane: the registry entries xnu builds from the device tree
// that iBoot hands to the kernel (iokit/Kernel/IODeviceTreeSupport.cpp
// IODeviceTreeAlloc). The runner loads 21D61's D84AP tree, the decompressed
// payload of usr/standalone/firmware/devicetree.img4 (pinned by its digest).
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ipa {

struct DeviceTreeEntry {
    struct Property {
        std::string key;
        std::vector<uint8_t> value;
        bool symbol = false; // an OSSymbol (IONWInterrupts); every other value is OSData
    };
    std::string name;        // getName(gIODTPlane)
    std::string global_name; // getName(): the root takes its first compatible string
    std::optional<std::string> location;
    std::vector<Property> properties;
    uint64_t id = 0; // registry entry ID
    // The IOService root nub of a device whose tree this runner does not have:
    // its name only, every property unknown (see platform_gap in mig.cpp).
    bool virtual_platform = false;
    // A node of such a device of which only some properties are known.
    bool partial = false;
    const DeviceTreeEntry* parent = nullptr;
    std::vector<std::unique_ptr<DeviceTreeEntry>> children;
    const Property* property(std::string_view key) const;
};

class DeviceTree {
public:
    // The flattened tree (pexpert/device_tree.h). Properties iBoot fills from
    // syscfg (bit 31 of the length: a template naming the source) have no
    // value here and are left out, as a property that iBoot could not fill.
    static std::shared_ptr<const DeviceTree> load(const std::filesystem::path& file, std::string& error);
    const DeviceTreeEntry& root() const { return *root_; }
    // IORegistryEntry::fromPath in this plane for the text after "IODeviceTree:".
    const DeviceTreeEntry* from_path(std::string_view path) const;
    size_t template_properties = 0;

private:
    std::unique_ptr<DeviceTreeEntry> root_;
};

}
