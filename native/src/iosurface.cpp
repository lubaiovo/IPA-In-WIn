#include "iosurface.h"
#include "cf_plist.h"
#include "code_signature.h"
#include "cpu.h"
#include "guest_process.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <emmintrin.h>
#endif

namespace ipa {
namespace {
constexpr uint32_t bad_argument = 0xe00002c2, no_memory = 0xe00002bd;
struct SurfaceMappingRollback {
    GuestMemory& memory;
    SurfaceMemory& mapping;
    bool committed = false;
    ~SurfaceMappingRollback() { if (!committed) unmap_surface_memory(memory, mapping); }
};
template<typename T> T read_value(std::span<const uint8_t> bytes, size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof value);
    return value;
}
struct Property {
    uint32_t type = 0; uint64_t number = 0; std::string text;
    std::vector<std::pair<std::string, Property>> entries; // dictionary (1)
    std::vector<Property> items;                            // array (2)
};
using Properties = std::map<std::string, Property>;

// 21D61 IOSurfaceClientSetValue serializes an OSArray [value, key].
// See xnu libkern/OSSerializeBinary.h and OSSerializeBinary.cpp: each new
// object occupies one table slot (even a collection, before its children).
// A reference occupies none. The end bit belongs to the last *immediate*
// child, which can itself introduce another collection.
struct AttachmentReader {
    std::span<const uint8_t> bytes;
    std::string& missing;
    size_t at = 8;
    std::vector<size_t> objects{4}; // outer array at index zero
    std::vector<size_t> references;
    std::vector<size_t> open_collections{4};

    bool object(bool last, unsigned depth, size_t& resolved) {
        if (depth >= 64 || bytes.size()-at < 4) return false;
        const size_t start = at;
        const auto tag = read_value<uint32_t>(bytes,at);
        at += 4;
        if (bool(tag >> 31) != last) return false;
        const auto kind = (tag >> 24) & 0x7f, count = tag & 0xffffff;
        if (kind == 12) {
            if (count >= objects.size()) return false;
            resolved = objects[count];
            if (std::find(open_collections.begin(),open_collections.end(),resolved) != open_collections.end()) return false;
            references.push_back(start-8);
            return true;
        }
        resolved = start;
        objects.push_back(start);
        if (kind >= 1 && kind <= 3) {
            const size_t children = kind == 1 ? 2*count : count;
            if (children > (bytes.size()-at)/4) return false;
            open_collections.push_back(start);
            for (size_t i = 0; i < children; ++i) {
                size_t child;
                if (!object(i+1 == children,depth+1,child)) return false;
                if (kind == 1 && !(i & 1) && !is_string(child)) return false;
            }
            open_collections.pop_back();
            return true;
        }
        size_t length = 0;
        switch (kind) {
        case 4:
            if (count != 8 && count != 16 && count != 31 && count != 32 && count != 63 && count != 64)
                return false;
            length = 8;
            break;
        case 8: case 9: case 10:
            length = (count+3) & ~3u;
            break;
        case 11: break;
        default:
            missing = "IOSurface attachment value type " + std::to_string(kind);
            return false;
        }
        if (length > bytes.size()-at || (kind == 8 && (!count || bytes[at+count-1]))) return false;
        at += length;
        return true;
    }

    bool is_string(size_t offset) const {
        const auto kind = (read_value<uint32_t>(bytes,offset) >> 24) & 0x7f;
        return kind == 8 || kind == 9;
    }
};

// xnu-10002.81.5 libkern/c++/OSSerializeBinary.cpp (OSUnserializeBinary):
// every new object, collections included, takes the next table index before
// its children; a reference (12) reuses an earlier one. The end bit marks the
// last child of the enclosing collection. Dictionaries alternate key/value.
struct PropertyReader {
    std::span<const uint8_t> bytes;
    std::string& missing;
    size_t at = 4;
    std::vector<std::shared_ptr<const Property>> objects;
    std::string key = "(root)";

    bool object(bool last, unsigned depth, Property& value) {
        if (depth > 16 || bytes.size()-at < 4) return false;
        const auto tag = read_value<uint32_t>(bytes, at);
        at += 4;
        if (bool(tag >> 31) != last) return false;
        const auto type = (tag >> 24) & 0x7f, length = tag & 0xffffff;
        value.type = type;
        if (type == 12) {
            if (length >= objects.size() || !objects[length]) return false;
            value = *objects[length];
            return true;
        }
        const size_t index = objects.size();
        objects.push_back(nullptr); // a collection is referable only once complete
        if (type == 1 || type == 2) {
            const size_t count = type == 1 ? size_t(length) * 2 : length;
            if (count > (bytes.size()-at)/4) return false;
            std::string name = key;
            for (size_t i = 0; i < count; ++i) {
                Property child;
                if (!object(i+1 == count, depth+1, child)) return false;
                if (type == 2) value.items.push_back(std::move(child));
                else if (!(i & 1)) {
                    if (child.type != 8 && child.type != 9) return false;
                    key = child.text;
                } else value.entries.emplace_back(key, std::move(child));
            }
            key = name;
        } else if (type == 4) {
            // xnu-10002.81.5 libkern/c++/OSSerializeBinary.cpp (kOSSerializeNumber)
            // and OSNumber.cpp: widths 31/63 both carry a double on the wire.
            // Surface dimensions use the unsigned numeric value, not its bits.
            if (bytes.size()-at < 8) return false;
            if (length == 31 || length == 63) {
                double n = read_value<double>(bytes, at);
                if (!(n >= 0 && n < 0x1p64)) return false;
                if (length == 31) n = static_cast<float>(n);
                if (n >= 0x1p64) return false; // rounding to float can cross the limit
                value.number = static_cast<uint64_t>(n);
            } else {
                if (length != 8 && length != 16 && length != 32 && length != 64) return false;
                value.number = read_value<uint64_t>(bytes, at) & (UINT64_MAX >> (64 - length));
            }
            at += 8;
        } else if (type == 8 || type == 9) {
            const auto padded = (length+3) & ~3u;
            if (padded > bytes.size()-at || (type == 8 && (!length || bytes[at+length-1]))) return false;
            value.text.assign(reinterpret_cast<const char*>(bytes.data()+at), length-unsigned(type == 8));
            at += padded;
        } else if (type == 11) value.number = length != 0;
        else {
            missing = "IOSurface property " + key + " with serialized type " + std::to_string(type);
            return false;
        }
        objects[index] = std::make_shared<const Property>(value);
        return true;
    }
};

bool read_properties(std::span<const uint8_t> bytes, Properties& properties, std::string& missing) {
    if (bytes.size() < 8 || read_value<uint32_t>(bytes, 0) != 0xd3) return false;
    if ((read_value<uint32_t>(bytes, 4) >> 24) != 0x81) return false;
    PropertyReader reader{bytes, missing};
    Property root;
    if (!reader.object(true, 0, root) || reader.at != bytes.size()) return false;
    for (auto& [key, value] : root.entries) properties[key] = std::move(value);
    return true;
}
}

// 21D61 IOSurfaceMemoryPool 0xfffffff029d171d4..176b8, 0xfffffff029d182cc..185bc.
// The request specifies target free bytes per cache mode, not an increment.
// The ten buckets range from one page to 512 pages. Pagefile-backed sections
// supply the commit guarantee without faulting all these pages into RAM.
bool ensure_surface_pool(const IpcDomain& domain, SurfacePool& pool, const CfValue& properties) {
    const auto sizes = properties.find("IOSurfaceMemoryPoolSize");
    if (!sizes || sizes->type != CfValue::Type::Array) return true;
    // Bound speculative reservations across all guest tasks. The driver
    // can still allocate a normal surface if a reservation cannot be made.
    constexpr uint64_t limit = 256ull << 20;
    uint64_t reserved = 0;
    auto count = [&](const SurfacePool& p) {
        for (const auto& block : p.free) reserved += block.pages->host_view_size;
    };
    count(pool);
    for (const auto& [id, weak] : domain.surface_pools)
        if (auto other = weak.lock(); other && other.get() != &pool) count(*other);
    try {
        for (const auto& item : sizes->items) {
            if (item.type != CfValue::Type::Dictionary) break;
            const auto* cache = item.find("IOSurfaceCacheMode");
            const auto* size = item.find("IOSurfaceAllocSize");
            if (!cache || !size || cache->type != CfValue::Type::Integer || size->type != CfValue::Type::Integer) continue;
            const auto mode = uint32_t(cache->integer) & 0xf00;
            const auto target = GuestMemory::page_ceil(uint64_t(size->integer));
            uint64_t available = 0;
            for (const auto& block : pool.free) if (block.mode == mode) available += block.bytes;
            for (int bucket = 9; bucket >= 0 && target > available; --bucket) {
                const auto bytes = GuestMemory::kPage << bucket;
                auto left = (target - available) >> (bucket ? 1 : 0);
                while (left > bytes) {
                    if (reserved >= limit || bytes > limit - reserved) return false;
                    auto pages = reserve_surface_pages(bytes);
                    if (!pages || pages->host_view_size > limit - reserved) return false;
                    reserved += pages->host_view_size;
                    pool.free.push_back({bytes, mode, std::move(pages)});
                    available += bytes;
                    left -= bytes;
                }
            }
        }
    } catch (const std::bad_alloc&) { return false; }
    return true;
}

uint32_t create_surface(Cpu& cpu, Port& port, IpcDomain& domain, const std::vector<uint8_t>& req,
                        std::array<uint8_t, surface_reply_size>& out, std::string& missing) {
    // 21D61 IOSurfaceRootUserClient dispatch table 0xfffffff027d0c328,
    // selector 0: one scalar, variable property dictionary, 0xa68 output.
    if (req.size() < 92 || read_value<uint32_t>(req, 36) != 1) return bad_argument;
    if (cpu.proc.pid != port.io_owner_pid) { missing = "IOSurface creation across tasks"; return 0; }
    const uint64_t parent = read_value<uint64_t>(req, 40);
    if (parent > UINT32_MAX) return bad_argument;
    if (parent) {
        if (!port.surfaces.contains(uint32_t(parent))) return bad_argument;
        missing = "IOSurface child allocation"; return 0;
    }
    const auto in_bytes = read_value<uint32_t>(req, 48);
    const size_t tail = 52 + ((size_t(in_bytes)+3) & ~size_t(3));
    if (tail + 40 != req.size()) return bad_argument;
    if (read_value<uint64_t>(req, tail) || read_value<uint64_t>(req, tail+8)) {
        missing = "out-of-line IOSurface creation properties"; return 0;
    }
    if (read_value<uint32_t>(req, tail+16) != out.size() || read_value<uint32_t>(req, tail+20) ||
        read_value<uint64_t>(req, tail+24) || read_value<uint64_t>(req, tail+32)) return bad_argument;
    Properties props;
    if (!read_properties(std::span(req).subspan(52, in_bytes), props, missing)) return bad_argument;
    const std::string_view numeric[] = {"IOSurfaceWidth", "IOSurfaceHeight", "IOSurfaceBytesPerElement",
        "IOSurfaceElementWidth", "IOSurfaceElementHeight", "IOSurfaceBytesPerRow", "IOSurfaceOffset",
        "IOSurfaceAllocSize", "IOSurfacePixelFormat"};
    bool allow_casting = true;
    bool preallocate_pages = false;
    uint32_t device_map_cache_attribute = 0, cache_mode = 0;
    std::optional<uint64_t> client_address;
    std::shared_ptr<SurfacePool> pool;
    std::string name;
    const Property* plane_info = nullptr;
    for (const auto& [key, val] : props) {
        if (std::find(std::begin(numeric), std::end(numeric), key) != std::end(numeric)) {
            if (val.type != 4 || val.number > UINT32_MAX) return bad_argument;
        } else if (key == "IOSurfacePlaneInfo") {
            // IOSurfaceRef.h kIOSurfacePlaneInfo: an array of plane dictionaries.
            // IOSurfaceClient keeps at most five 0x80-byte plane records.
            if (val.type != 2 || val.items.empty() || val.items.size() > 5) return bad_argument;
            plane_info = &val;
        } else if (key == "IOSurfaceName") {
            // IOSurfaceRef.h: optional debugging label supplied by the creator.
            if (val.type != 8 && val.type != 9) return bad_argument;
            name = val.text;
        } else if (key == "IOSurfacePixelSizeCastingAllowed") {
            if (val.type != 11) return bad_argument;
            allow_casting = val.number != 0;
        } else if (key == "IOSurfaceAllocateFromSuperbuffer") {
            // 21D61 IOSurface 0xfffffff029cf4988..4a04 reads an OSNumber
            // pool preference. 0xfffffff029cf50c0..5178 falls through to
            // ordinary allocation when the pool or its allocation is absent.
            if (val.type != 4) return bad_argument;
            const auto found = domain.surface_pools.find(val.number);
            if (found != domain.surface_pools.end()) pool = found->second.lock();
            // 0xfffffff029d0d5c4..600, 0xfffffff029d185c0: only the
            // creator or a task with the pool entitlement or iosurfaceinfo.
            if (pool && pool->owner != cpu.proc.unique_id) {
                const auto& sig = cpu.proc.executable_signature;
                const auto allowed = [&](const std::string& key) {
                    return sig && !key.empty() && signed_boolean_entitlement(*sig, key).value_or(false);
                };
                if (!allowed(pool->entitlement) && !allowed("com.apple.private.iosurfaceinfo")) return bad_argument;
            }
        } else if (key == "IOSurfaceProtectionOptions") {
            // 21D61 IOSurface 0xfffffff029cf2e24..2eb4: OSNumber,
            // range 0..15. Zero selects ordinary unprotected storage.
            if (val.type != 4 || val.number > 15) return bad_argument;
            if (val.number) {
                missing = "IOSurface protected allocation " + std::to_string(val.number);
                return 0;
            }
        } else if (key == "IOSurfacePreallocPages") {
            // 21D61 driver 0xfffffff029cef3b0..3f8 reads the OSBoolean
            // and passes the flag to the backing allocator at 0xfffffff029cf5108.
            preallocate_pages = val.type == 11 && val.number;
        } else if (key == "IOSurfaceMapCacheAttribute") {
            // 21D61 IOSurface 0xfffffff029cf4358..43a0 dynamically casts
            // this separate key to OSNumber and takes its unsigned32BitValue.
            // The getter at 0xfffffff029cf9140 is used by AppleAVE2,
            // AppleJPEGDriver and AppleM2ScalerCSCDriver for their IOMD
            // mapping caches. The CPU view uses IOSurfaceCacheMode.
            if (val.type == 4) device_map_cache_attribute = uint32_t(val.number);
        } else if (key == "IOSurfaceCacheMode") {
            // 21D61 IOSurface 0xfffffff029cf42dc..4334 masks the
            // OSNumber with kIOMapCacheMask (IOKit/IOMapTypes.h).
            // The mode is reported back; the host pages are ordinary RAM
            // for all of them (surface_memory.cpp).
            if (val.type != 4) return bad_argument;
            const auto mode = val.number & 0xf00;
            if (mode >= 0xa00) return bad_argument;
            // XNU 10002.81.5 iokit/IOKit/IOMapTypes.h: kIOMapCopybackInnerCache
            // (5 << 8). Quagga requests it for its CoreVideo scratch buffers.
            // Like copyback, use cached RAM on the coherent host. Preserve
            // the distinct mapping attribute in the IOSurface reply below.
            if (mode != 0 && mode != 0x300 && mode != 0x400 && mode != 0x500) {
                missing = "IOSurface cache mode " + std::to_string(mode);
                return 0;
            }
            cache_mode = uint32_t(mode);
        } else if (key == "IOSurfaceNonPurgeable") {
            // 21D61 IOSurface 0xfffffff029cef4fc..548 casts the value to
            // OSBoolean and stores its inverse at +0x380, zero when the key
            // is absent or of another type; 0xfffffff029cf50b0 allocates the
            // backing with kIOMemoryPurgeable when that byte is set. The
            // surfaces of this host are never purgeable.
            if (val.type == 11 && !val.number) {
                missing = "IOSurface purgeable allocation (IOSurfaceNonPurgeable false)";
                return 0;
            }
        } else if (key == "IOSurfacePurgeWhenNotInUse") {
            // 21D61 IOSurface 0xfffffff029cf44c8..4518 sets +0x25 when the
            // OSBoolean is true; 0xfffffff029cf9458 then clears the
            // contents-valid marks +0x22 and +0x28 each time the use count
            // returns to zero. They are set at 0xfffffff029cf6e20 and read
            // by the kernel getter 0xfffffff029cf84ec, for other drivers,
            // and by the purgeable-state method (0xfffffff029cf7948), which
            // does nothing to a surface that is not purgeable (+0x380 clear,
            // 0xfffffff029cf78b0). No surface of this host is purgeable and
            // no driver here asks for the mark, so nothing observes it.
        } else if (key == "IOSurfaceAddress") {
            // kIOSurfaceClientAddress: 21D61 IOSurface 0xfffffff029cf4168..421c
            // keeps the OSNumber as the start of the creator's own memory
            // (wrap_surface_memory). With IOSurfaceAddressRanges it fails.
            if (val.type != 4 || props.contains("IOSurfaceAddressRanges")) return bad_argument;
            client_address = val.number;
        } else if (key == "IOSurfaceAddressOffset") {
            // 0xfffffff029cf3fd4..4030: an OSNumber below the page size
            // ("fClientAlignedOffset >= page_size"); 0xfffffff029cef0f8 then
            // replaces it with the address's own offset in its page.
            if (val.type != 4 || val.number >= GuestMemory::kPage) return bad_argument;
        } else if (key == "IOSurfaceDirection") {
            // 0xfffffff029cf3fa4..3fb0: kIODirectionOut (2) or InOut (3).
            if (val.type != 4 || (val.number & ~uint64_t(1)) != 2) return bad_argument;
        } else if (key == "IOSurfaceAddressRanges") {
            missing = "IOSurface creation from client address ranges"; return 0;
        } else if (key == "IOSurfaceSubsampling") {
            // 21D61 IOSurface 0xfffffff029cef69c..6f0 stores the OSNumber at
            // +0x3c8 (3 by default, 0xfffffff029ceefa4). Nothing in the
            // driver or its user client reads it back: it is there for the
            // codec and scaler drivers, which this host does not have.
        } else if (key.starts_with("IOSurfacePlaneExtendedPixelsOn")) {
            // Extended (padding) pixels, read by the driver per plane below
            // and from this dictionary for a surface without plane info.
        } else if (key.starts_with("IOSurfacePlaneComponent")) {
            // The five component arrays of a surface without plane info,
            // parsed below. With IOSurfacePlaneInfo the driver reads them
            // from the plane dictionaries only (0xfffffff029cf0e84).
        } else { missing = "IOSurface creation property " + key; return 0; }
    }
    // 21D61 IOSurface 0xfffffff029cf5f44: kIOSurfacePlaneComponent*, five
    // arrays with one small number per component. A value that is not an
    // array is ignored and so is an element that is not a number; an empty
    // array, more than four elements, a length other than an earlier
    // array's or a number above 255 fails the creation. 0xfffffff029d01928
    // copies the result into a plane record: count at +0x1c, then four bytes
    // each of bit depth, bit offset, name, type and range from +0x20.
    auto parse_components = [](auto&& lookup, std::array<uint8_t, 0x80>& record) {
        static const char* const lists[] = {"IOSurfacePlaneComponentBitDepths", "IOSurfacePlaneComponentBitOffsets",
            "IOSurfacePlaneComponentNames", "IOSurfacePlaneComponentTypes", "IOSurfacePlaneComponentRanges"};
        size_t components = 0;
        for (size_t list = 0; list < std::size(lists); ++list) {
            const Property* value = lookup(lists[list]);
            if (!value || value->type != 2) continue;
            const auto& items = value->items;
            if (items.empty() || items.size() > 4 || (components && items.size() != components)) return false;
            components = items.size();
            for (size_t k = 0; k < items.size(); ++k) {
                if (items[k].type != 4) continue;
                if (items[k].number > UINT8_MAX) return false;
                record[0x20 + 4*list + k] = uint8_t(items[k].number);
            }
        }
        record[0x1c] = uint8_t(components);
        return true;
    };
    auto extended_pixels_fit = [](auto&& lookup) {
        for (const char* key : {"IOSurfacePlaneExtendedPixelsOnLeft", "IOSurfacePlaneExtendedPixelsOnRight",
                                "IOSurfacePlaneExtendedPixelsOnTop", "IOSurfacePlaneExtendedPixelsOnBottom"})
            if (const Property* value = lookup(key); value && value->type == 4 && value->number > UINT32_MAX) return false;
        return true;
    };
    auto number = [&](const char* key, uint64_t fallback = 0) {
        const auto it = props.find(key);
        return it == props.end() ? fallback : it->second.number;
    };
    const uint64_t w = number("IOSurfaceWidth"), h = number("IOSurfaceHeight");
    const uint64_t bpe = number("IOSurfaceBytesPerElement", 1);
    const uint64_t ew = number("IOSurfaceElementWidth", 1), eh = number("IOSurfaceElementHeight", 1);
    if (w > 16384 || h > 16384 || ew == 0 || ew > UINT8_MAX || eh == 0 || eh > UINT8_MAX ||
        bpe == 0 || bpe > UINT16_MAX) return bad_argument;
    const auto min_row = ((w+ew-1)/ew)*bpe;
    // A planar surface describes its storage per plane; the surface-wide row
    // pitch is whatever the creator gave (CoreVideo passes 0 for biplanar formats).
    const auto pitch = number("IOSurfaceBytesPerRow", plane_info ? 0 : (min_row+255)&~uint64_t(255));
    const auto offset = number("IOSurfaceOffset");
    uint64_t min_size = offset + pitch*((h+eh-1)/eh);
    // Plane records as IOSurfaceClient reads them (21D61 IOSurface.framework
    // IOSurfaceClientGet*OfPlane, client+0xd0 = description+0x68, 0x80 apart):
    // +0 width, +4 height, +0xc offset, +0x10 bytes per row, +0x14 size,
    // +0x18 bytes per element (16 bits), +0x1a/+0x1b element width/height,
    // +0x1c component count, then four bytes each of bit depth (+0x20),
    // bit offset (+0x24), name (+0x28), type (+0x2c) and range (+0x30).
    // +0x54 (compression) stays 0: IOSurfaceClientGetBaseAddressOfPlane
    // and GetBytesPerRowOfPlane return 0 for value 1.
    std::array<std::array<uint8_t, 0x80>, 5> planes{};
    const size_t plane_count = plane_info ? plane_info->items.size() : 0;
    for (size_t i = 0; i < plane_count; ++i) {
        const auto& plane = plane_info->items[i];
        if (plane.type != 1) return bad_argument;
        std::map<std::string, const Property*> fields;
        for (const auto& [key, val] : plane.entries) fields[key] = &val;
        auto field = [&](const char* key, uint64_t fallback, uint64_t limit, bool& present) -> std::optional<uint64_t> {
            const auto it = fields.find(key);
            present = it != fields.end();
            if (!present) return fallback;
            if (it->second->type != 4 || it->second->number > limit) return std::nullopt;
            return it->second->number;
        };
        bool present = false, has_pitch = false, has_offset = false, has_size = false;
        const auto pw = field("IOSurfacePlaneWidth", 0, 16384, present), ph = field("IOSurfacePlaneHeight", 0, 16384, present);
        const auto pbpe = field("IOSurfacePlaneBytesPerElement", 1, UINT16_MAX, present);
        const auto pew = field("IOSurfacePlaneElementWidth", 1, UINT8_MAX, present);
        const auto peh = field("IOSurfacePlaneElementHeight", 1, UINT8_MAX, present);
        const auto ppitch = field("IOSurfacePlaneBytesPerRow", 0, INT32_MAX, has_pitch);
        const auto poffset = field("IOSurfacePlaneOffset", 0, UINT32_MAX, has_offset);
        const auto psize = field("IOSurfacePlaneSize", 0, UINT32_MAX, has_size);
        if (!pw || !ph || !pbpe || !pew || !peh || !ppitch || !poffset || !psize || !*pbpe || !*pew || !*peh) return bad_argument;
        for (const auto& [key, val] : plane.entries) {
            static const std::string_view known[] = {"IOSurfacePlaneWidth", "IOSurfacePlaneHeight",
                "IOSurfacePlaneBytesPerElement", "IOSurfacePlaneElementWidth", "IOSurfacePlaneElementHeight",
                "IOSurfacePlaneBytesPerRow", "IOSurfacePlaneOffset", "IOSurfacePlaneSize", "IOSurfacePlaneBase", "IOSurfaceAddressFormat",
                "IOSurfacePlaneComponentBitDepths", "IOSurfacePlaneComponentBitOffsets", "IOSurfacePlaneComponentNames",
                "IOSurfacePlaneComponentTypes", "IOSurfacePlaneComponentRanges", "IOSurfacePlaneExtendedPixelsOnLeft",
                "IOSurfacePlaneExtendedPixelsOnRight", "IOSurfacePlaneExtendedPixelsOnTop", "IOSurfacePlaneExtendedPixelsOnBottom"};
            if (std::find(std::begin(known), std::end(known), key) == std::end(known)) {
                missing = "IOSurface plane property " + key; return 0;
            }
        }
        // 21D61 IOSurface 0xfffffff029cefba0..0xfffffff029cefffc: the four
        // extended-pixel counts of the plane, OSNumbers that must fit 32 bits
        // (a larger one fails the creation, "exeeds maximum value"); any other
        // type counts as 0. The driver keeps them in a per-plane record at
        // +0x3f8 for the codec and scaler drivers, which this host does not
        // have; the description the user client returns does not carry them.
        if (!extended_pixels_fit([&](const char* key) -> const Property* {
                const auto it = fields.find(key);
                return it == fields.end() ? nullptr : it->second;
            })) return bad_argument;
        // The driver's defaults for these are not modelled; CoreVideo supplies them.
        if (!has_pitch || !has_offset) {
            missing = std::string("IOSurface plane without ") + (has_pitch ? "IOSurfacePlaneOffset" : "IOSurfacePlaneBytesPerRow");
            return 0;
        }
        const uint64_t rows = (*ph + *peh - 1) / *peh, plane_min_row = ((*pw + *pew - 1) / *pew) * *pbpe;
        const uint64_t plane_size = has_size ? *psize : *ppitch * rows;
        // 21D61 IOSurface 0xfffffff029cf0be0..0df8: the plane record keeps a
        // base at +8 beside the offset at +0xc. IOSurfacePlaneBase is an
        // OSNumber that must fit 32 bits (other types are ignored); without
        // it the base is the offset. Each earlier plane must end (base +
        // size) at or before this base, the offset may not precede the base,
        // and base + size must fit 32 bits.
        uint64_t base = *poffset;
        if (const auto it = fields.find("IOSurfacePlaneBase"); it != fields.end() && it->second->type == 4) {
            if (it->second->number > UINT32_MAX) return bad_argument;
            base = it->second->number;
        }
        for (size_t earlier = 0; earlier < i; ++earlier) {
            uint32_t earlier_base, earlier_size;
            std::memcpy(&earlier_base, planes[earlier].data() + 8, 4);
            std::memcpy(&earlier_size, planes[earlier].data() + 0x14, 4);
            if (uint64_t(earlier_base) + earlier_size > base) return bad_argument;
        }
        if (*ppitch < plane_min_row || plane_size < *ppitch * rows || *poffset < base || base + plane_size > UINT32_MAX ||
            *poffset + *ppitch * rows > UINT32_MAX) return bad_argument;
        min_size = std::max({min_size, base + plane_size, *poffset + *ppitch * rows});
        auto& record = planes[i];
        auto set = [&](size_t pos, auto value) { std::memcpy(record.data()+pos, &value, sizeof value); };
        set(0, uint32_t(*pw)); set(4, uint32_t(*ph)); set(8, uint32_t(base)); set(0xc, uint32_t(*poffset)); set(0x10, uint32_t(*ppitch));
        set(0x14, uint32_t(plane_size)); set(0x18, uint16_t(*pbpe)); set(0x1a, uint8_t(*pew)); set(0x1b, uint8_t(*peh));
        // 21D61 com.apple.iokit.IOSurface 0xfffffff029cf0574..0658:
        // OSNumber's low byte (zero otherwise) in the driver's +0x29.
        // 0xfffffff029d01744 copies it to +0x1d in the client plane.
        if (const auto it = fields.find("IOSurfaceAddressFormat"); it != fields.end() && it->second->type == 4) {
            const auto format = uint8_t(it->second->number);
            if (format == 5) { // separate layout checks at 0xfffffff029cf0f74, 11fc, 1698 and 1e40
                missing = "IOSurface plane address format 5";
                return 0;
            }
            set(0x1d, format);
        }
        if (!parse_components([&](const char* key) -> const Property* {
                const auto it = fields.find(key);
                return it == fields.end() ? nullptr : it->second;
            }, record)) return bad_argument;
    }
    // Without plane info the driver reads the extended pixels of its single
    // record from the creation dictionary (0xfffffff029cef8a4..).
    if (!plane_info && !extended_pixels_fit([&](const char* key) -> const Property* {
            const auto it = props.find(key);
            return it == props.end() ? nullptr : &it->second;
        })) return bad_argument;
    // Without plane info the driver keeps one component record parsed from
    // the creation dictionary itself (0xfffffff029cef89c) and reports it in
    // the first plane record of the description (0xfffffff029d01878), whose
    // other fields stay zero and whose plane count stays 0.
    if (!plane_info && !parse_components([&](const char* key) -> const Property* {
            const auto it = props.find(key);
            return it == props.end() ? nullptr : &it->second;
        }, planes[0])) return bad_argument;
    const auto size = number("IOSurfaceAllocSize", min_size);
    if ((!plane_info && pitch < min_row) || pitch > INT32_MAX || !size || size > UINT32_MAX || size < min_size) return bad_argument;
    if (!domain.next_surface_id) return no_memory;
#ifdef _WIN32
    const auto data_size = GuestMemory::page_ceil(size);
    SurfaceMemory memory;
    if (client_address) {
        if (cache_mode == 0x400) { missing = "IOSurface write-combined client memory"; return 0; }
        std::shared_ptr<SurfaceStorage> storage;
        const int result = wrap_surface_memory(cpu.proc.mem, *client_address, size, storage, missing);
        if (!missing.empty()) return 0;
        if (result == 6) return no_memory;
        if (result) return bad_argument;
        if (!map_surface_memory(cpu.proc.mem, storage, memory)) return no_memory;
    } else if (!map_surface_memory(cpu.proc.mem, data_size, cache_mode == 0x400, memory, pool.get(), cache_mode)) return no_memory;
    SurfaceMappingRollback rollback{cpu.proc.mem, memory};
    try {
    if (preallocate_pages && !client_address) {
        // A committed pagefile section is demand-zero until first access.
        // Fault in each host page before returning this new surface.
        SYSTEM_INFO system_info{};
        GetSystemInfo(&system_info);
        volatile uint8_t* storage = cpu.proc.mem.ptr(memory.address);
        for (uint64_t at = 0; at < data_size; at += system_info.dwPageSize) storage[at] = 0;
        // Publish host WC stores before returning pointers and cached state.
        if (cache_mode == 0x400) _mm_sfence();
    }
    const auto id = domain.next_surface_id;
    const auto state = memory.state;
    // IOSurfaceClientAllowsPixelSizeCasting (21D61, 0x1a9c000c8) reads
    // byte 0x2c from the shared state. IOSurfaceRef.h defaults it to true.
    if (!cpu.proc.mem.store<uint8_t>(state+0x2c, allow_casting)) {
        return no_memory;
    }
    auto object = std::make_shared<SurfaceObject>();
    object->id = id;
    object->storage = memory.storage;
    object->name = std::move(name);
    object->device_map_cache_attribute = device_map_cache_attribute;
    if (cpu.proc.opts.trace_kernel && device_map_cache_attribute)
        std::fprintf(stderr, "[iosurface] id=%u device map cache attribute=%u\n", id, object->device_map_cache_attribute);
    if (cpu.proc.opts.trace_kernel) {
        const auto format = uint32_t(number("IOSurfacePixelFormat"));
        std::string keys;
        for (const auto& [key, value] : props) keys += (keys.empty() ? "" : ",") + key;
        std::fprintf(stderr, "[iosurface] id=%u format=%c%c%c%c %llux%llu bpe=%llu row=%llu planes=%zu size=%llu keys=%s\n", id,
                     char(format >> 24), char(format >> 16), char(format >> 8), char(format),
                     (unsigned long long)w, (unsigned long long)h, (unsigned long long)bpe, (unsigned long long)pitch,
                     plane_count, (unsigned long long)data_size, keys.c_str());
    }
    // Driver 0xfffffff029d0137c..14f0 zeroes the output, then reports
    // the mapping, ID and single-image geometry. 21D61 IOSurfaceClient
    // 0x1a9bf9cf0 copies these fields into its own object at +0x68.
    auto put = [&](size_t pos, auto value) { std::memcpy(out.data()+pos, &value, sizeof value); };
    // IOSurfaceClientGetDetachModeCode reads +0x28 via the third pointer.
    put(0, memory.address + memory.storage->client_offset); put(8, state); put(0x10, memory.times); put(0x18, id); put(0x1c, uint32_t(size));
    put(0x20, uint32_t(w)); put(0x24, uint32_t(h)); put(0x28, uint32_t(pitch));
    put(0x2c, uint32_t(offset)); put(0x30, uint32_t(number("IOSurfacePixelFormat")));
    put(0x34, uint32_t(size)); put(0x40, uint16_t(bpe)); put(0x42, uint8_t(ew)); put(0x43, uint8_t(eh));
    // 21D61 driver 0xfffffff029d01480..1490 exports the masked CPU cache
    // mode at +0x44; IOSurfaceGetCacheMode reads it through client+0xac.
    put(0x44, cache_mode);
    // 21D61 IOSurfaceClient 0x1a9bf9d08 reads the plane count at +0x38 and
    // copies 0x68 + count*0x80 bytes, so plane records follow at +0x68.
    put(0x38, uint32_t(plane_count));
    for (size_t i = 0; i < std::max<size_t>(plane_count, 1); ++i) std::memcpy(out.data()+0x68+i*0x80, planes[i].data(), 0x80);
    object->description = out;
    std::erase_if(domain.surface_objects, [](const auto& value) { return value.expired(); });
    domain.surface_objects.emplace_back(object);
    port.surfaces.emplace(id, Port::Surface{memory, object});
    ++domain.next_surface_id;
    rollback.committed = true;
    return 0;
    } catch (const std::bad_alloc&) { return no_memory; }
#else
    missing = "host IOSurface shared sections"; return 0;
#endif
}

uint32_t change_surface_value(Cpu& cpu, Port& port, const std::vector<uint8_t>& req,
                           uint32_t& generation, std::string& missing) {
    // IOSurfaceClientSetValue 0x1a9bfadb0 and 21D61 kext
    // 0xfffffff029d0e680: input ID + padding, serialized [value, key].
    if (cpu.proc.pid != port.io_owner_pid) { missing = "IOSurface attachments across tasks"; return 0; }
    if (req.size() < 84 || read_value<uint32_t>(req,36)) return bad_argument;
    const size_t len = read_value<uint32_t>(req,40);
    const size_t tail = 44 + ((len+3) & ~size_t(3));
    if (tail+40 != req.size()) return bad_argument;
    if (len > 4096 || read_value<uint32_t>(req,tail+16) != 4 || read_value<uint32_t>(req,tail+20) ||
        read_value<uint64_t>(req,tail+24) || read_value<uint64_t>(req,tail+32)) return bad_argument;
    // device.defs and IOUserClient.cpp::is_io_connect_method switch from the
    // 4096-byte inband array to an input memory descriptor for larger data.
    const uint64_t address = read_value<uint64_t>(req,tail), length = read_value<uint64_t>(req,tail+8);
    std::span<const uint8_t> input = std::span(req).subspan(44,len);
    std::vector<uint8_t> external;
    if (address || length) {
        if (!address || len || length <= 4096 || length > UINT32_MAX ||
            !cpu.proc.mem.check(address,length,kProtRead)) return bad_argument;
        external.resize(size_t(length));
        if (!cpu.proc.mem.read(address,external.data(),external.size())) return bad_argument;
        input = external;
    }
    if (input.size() < 9) return bad_argument;
    const auto it = port.surfaces.find(read_value<uint32_t>(input,0));
    if (it == port.surfaces.end() || it->second.released) return bad_argument;
    auto& surface = it->second;
    const auto blob = input.subspan(8);
    if (read_value<uint32_t>(req,32) == 11) {
        // 21D61 IOSurfaceRootUserClient 0xfffffff029d0eac4: empty C string
        // clears the dictionary. A keyed removal requires a final NUL. The
        // driver increments the generation even when the key is absent and
        // preserves CreationProperties on a keyed removal (0xfffffff029cfb280).
        auto old = surface.object->attachments.end();
        uint32_t size = surface.object->attachments_size;
        if (!blob.front()) {
            size = 8;
        } else {
            if (blob.back()) return bad_argument;
            const std::string key(reinterpret_cast<const char*>(blob.data()));
            if (key != "CreationProperties") old = surface.object->attachments.find(key);
            if (old != surface.object->attachments.end())
                size -= uint32_t(4 + ((key.size()+4) & ~size_t(3)) + old->second.bytes.size());
        }
        generation = (surface.object->attachment_generation | 1u) + 2;
        if (!cpu.proc.mem.store(surface.state+0x28, size == 8 ? 0u : size) ||
            !cpu.proc.mem.store(surface.state+0x20, generation)) {
            missing = "IOSurface attachment status mapping"; return 0;
        }
        if (!blob.front()) surface.object->attachments.clear();
        else if (old != surface.object->attachments.end()) surface.object->attachments.erase(old);
        surface.object->attachment_generation = generation;
        surface.object->attachments_size = size;
        return 0;
    }
    if (input.size() < 20) return bad_argument;
    if (read_value<uint32_t>(blob,0) != 0xd3 || read_value<uint32_t>(blob,4) != 0x82000002) return bad_argument;
    AttachmentReader reader{blob,missing};
    size_t value_at, key_at;
    if (!reader.object(false,1,value_at) || value_at != 8) return bad_argument;
    const size_t value_end = reader.at;
    SurfaceObject::Attachment attachment{{}, std::move(reader.references), reader.objects.size()-1};
    if (!reader.object(true,1,key_at) || reader.at != blob.size() || !reader.is_string(key_at))
        return bad_argument;
    const auto tag = read_value<uint32_t>(blob,key_at);
    const size_t key_size = (tag & 0xffffff) - unsigned(((tag >> 24) & 0x7f) == 8);
    std::string key(reinterpret_cast<const char*>(blob.data()+key_at+4), key_size);
    attachment.bytes.assign(blob.begin()+value_at, blob.begin()+value_end);
    const auto old = surface.object->attachments.find(key);
    const size_t encoded_size = surface.object->attachments_size + attachment.bytes.size() +
        (old == surface.object->attachments.end() ? 4 + ((key.size()+1+3) & ~size_t(3)) : 0) -
        (old == surface.object->attachments.end() ? 0 : old->second.bytes.size());
    if (key_size >= 0xffffff || encoded_size > UINT32_MAX-8 ||
        (old == surface.object->attachments.end() && surface.object->attachments.size() == 0xffffff)) return no_memory;
    // 0xfffffff029cfad5c..ad68 updates the shared property's generation
    // for every set. Retain the serialized value itself, including its type.
    generation = (surface.object->attachment_generation | 1u) + 2;
    // IOSurfaceClientCopyValue 0x1a9bfa0ac skips fetching when the size
    // hint at +0x28 is zero, and compares the generation at +0x20.
    if (!cpu.proc.mem.store<uint32_t>(surface.state+0x28,uint32_t(encoded_size)) ||
        !cpu.proc.mem.store(surface.state+0x20, generation)) { missing = "IOSurface attachment status mapping"; return 0; }
    surface.object->attachments.insert_or_assign(std::move(key),std::move(attachment));
    surface.object->attachments_size = uint32_t(encoded_size);
    surface.object->attachment_generation = generation;
    return 0;
}

uint32_t copy_surface_values(Cpu& cpu, Port& port, const std::vector<uint8_t>& req,
                             std::vector<uint8_t>& inband, uint64_t& out_size, std::string& missing) {
    // Client at 0x1a9bfa198 passes an ID, padding and an empty key. Driver
    // 0xfffffff029d0e81c returns generation at +4 and OSSerialize at +8.
    if (cpu.proc.pid != port.io_owner_pid) { missing = "IOSurface attachments across tasks"; return 0; }
    if (req.size() < 84 || read_value<uint32_t>(req,36)) return bad_argument;
    const size_t len = read_value<uint32_t>(req,40), tail = 44 + ((len+3) & ~size_t(3));
    if (len < 9 || tail+40 != req.size() || read_value<uint64_t>(req,tail) ||
        read_value<uint64_t>(req,tail+8) || read_value<uint32_t>(req,tail+20)) return bad_argument;
    if (req[52]) { missing = "IOSurface keyed attachment driver query"; return 0; }
    const auto it = port.surfaces.find(read_value<uint32_t>(req,44));
    if (it == port.surfaces.end() || it->second.released) return bad_argument;
    const auto& surface = it->second;
    const uint64_t address = read_value<uint64_t>(req,tail+24);
    const auto inline_capacity = read_value<uint32_t>(req,tail+16);
    const auto external_capacity = read_value<uint64_t>(req,tail+32);
    if (inline_capacity > 4096 || (address && inline_capacity) || bool(address) != bool(external_capacity)) return bad_argument;
    if (surface.object->attachments.empty()) return 0;
    const size_t bytes = 8 + size_t(surface.object->attachments_size);
    if (bytes > (address ? external_capacity : inline_capacity)) return 0xe00002db; // kIOReturnNoSpace
    inband.resize(bytes);
    auto word = [&](size_t at, uint32_t value) { std::memcpy(inband.data()+at,&value,4); };
    word(4,surface.object->attachment_generation);
    word(8,0xd3);
    word(12,0x81000000 | uint32_t(surface.object->attachments.size()));
    size_t at = 16, next_object = 1;
    for (const auto& [key,value] : surface.object->attachments) {
        word(at,0x08000000 | uint32_t(key.size()+1));
        at += 4;
        std::memcpy(inband.data()+at,key.data(),key.size());
        at += (key.size()+1+3) & ~size_t(3);
        ++next_object; // key symbol
        std::memcpy(inband.data()+at,value.bytes.data(),value.bytes.size());
        if (at+value.bytes.size() == bytes) word(at,read_value<uint32_t>(value.bytes,0) | 0x80000000);
        for (const size_t offset : value.references) {
            const auto ref = read_value<uint32_t>(value.bytes,offset);
            const size_t index = (ref & 0xffffff) + next_object-1;
            if (index > 0xffffff) return no_memory;
            word(at+offset,(ref & 0xff000000) | uint32_t(index));
        }
        at += value.bytes.size();
        next_object += value.object_count;
    }
    if (address) {
        if (!cpu.proc.mem.write(address,inband.data(),bytes)) return bad_argument;
        out_size = bytes;
        inband.clear();
    }
    return 0;
}

void change_surface_use(SurfaceObject& surface, unsigned category, bool add) {
    // 21D61 IOSurface 0xfffffff029cf92c8/93a4 use the two 32-bit
    // counters in the shared state, independently of the holder count.
    auto* count = reinterpret_cast<uint32_t*>(surface.storage->state + 0x18 + 4 * category);
    std::atomic_ref<uint32_t> value(*count);
    if (add) value.fetch_add(1, std::memory_order_acq_rel);
    else value.fetch_sub(1, std::memory_order_acq_rel);
}

SurfaceSendRight::~SurfaceSendRight() {
    if (holds_use) change_surface_use(*surface, 0, false);
}

Port::Surface::~Surface() {
    if (object)
        for (unsigned category = 0; category < 2; ++category)
            if (uses[category]) change_surface_use(*object, category, false);
}

Port::Surface& Port::Surface::operator=(Surface&& other) noexcept {
    if (this == &other) return *this;
    Surface previous(std::move(other));
    std::swap(static_cast<SurfaceMemory&>(*this), static_cast<SurfaceMemory&>(previous));
    object.swap(previous.object);
    std::swap(readers, previous.readers); std::swap(writers, previous.writers);
    std::swap(released, previous.released); std::swap(uses, previous.uses);
    return *this;
}

namespace {
bool release_surface_binding(GuestMemory& memory, Port::Surface& surface) {
    if (!unmap_surface_memory(memory, surface)) return false;
    for (unsigned category = 0; category < 2; ++category) {
        if (surface.uses[category]) change_surface_use(*surface.object, category, false);
        surface.uses[category] = 0;
    }
    return true;
}
}

bool close_surface_connection(GuestMemory& memory, Port& port) {
    bool ok = true;
    for (auto it = port.surfaces.begin(); it != port.surfaces.end();) {
        if (release_surface_binding(memory, it->second)) it = port.surfaces.erase(it);
        else { ok = false; ++it; }
    }
    for (auto it = port.retired_surfaces.begin(); it != port.retired_surfaces.end();) {
        auto& pending = it->second;
        std::erase_if(pending, [&](auto& surface) {
            if (release_surface_binding(memory, surface)) return true;
            ok = false;
            return false;
        });
        if (pending.empty()) it = port.retired_surfaces.erase(it);
        else ++it;
    }
    std::erase_if(port.shared_event_pages, [&](const auto& page) {
        if (unmap_shared_region(memory, page.second)) return true;
        ok = false;
        return false;
    });
    if (ok) {
        port.io_surface_listeners.clear();
        port.io_connection_closed = true;
    }
    return ok;
}

uint32_t import_surface(Cpu& cpu, Port& port, const std::shared_ptr<SurfaceObject>& object,
                        std::array<uint8_t, surface_reply_size>& out) {
    // 21D61 IOSurfaceRootUserClient 0xfffffff029d0de24: return an existing
    // client marker, otherwise create a new task-local view of the same object.
    out = object->description;
    auto put = [&](size_t at, auto value) { std::memcpy(out.data()+at, &value, sizeof value); };
    if (port.surfaces.contains(object->id)) {
        put(0, UINT64_MAX);
        return 0;
    }
    SurfaceMemory memory;
    if (!map_surface_memory(cpu.proc.mem, object->storage, memory)) return no_memory;
    SurfaceMappingRollback rollback{cpu.proc.mem, memory};
    try { port.surfaces.emplace(object->id, Port::Surface{memory, object}); }
    catch (const std::bad_alloc&) { return no_memory; }
    put(0, memory.address + memory.storage->client_offset); put(8, memory.state); put(0x10, memory.times);
    rollback.committed = true;
    return 0;
}

bool surface_ledger(const IpcDomain& domain, uint32_t pid, SurfaceLedger& result) {
    // Each mapping contributes its mapped bytes, but ownership and physical
    // residency belong to the single IOSurface object even after client exit.
    for (const auto& reference : domain.surface_connections) {
        const auto port = reference.lock();
        if (!port || port->io_connection_closed || port->io_owner_pid != pid) continue;
        for (const auto& [id, surface] : port->surfaces)
            if (surface.object->ledger_owner) result.mapped_pixel_bytes += surface.pixel_size;
        for (const auto& [id, pending] : port->retired_surfaces)
            for (const auto& surface : pending)
                if (surface.object->ledger_owner) result.mapped_pixel_bytes += surface.pixel_size;
    }
    for (const auto& reference : domain.surface_objects) {
        const auto surface = reference.lock();
        if (!surface || surface->ledger_owner != pid) continue;
        if (surface->ledger_owner_identity) {
            const auto owner = domain.live_tasks.find(pid);
            const auto& identity = *surface->ledger_owner_identity;
            if (owner == domain.live_tasks.end() || owner->second->exiting ||
                owner->second->unique_id != identity.unique_id ||
                owner->second->pid_version != identity.pid_version) continue;
        }
        uint64_t resident = 0, wired = 0;
        if (!GuestMemory::shared_object_residency(surface->storage->pixel_object, surface->storage->object_offset,
                surface->storage->pixel_size, resident, wired)) return false;
        const auto nonvolatile = surface->purgeable ? wired : resident;
        const bool counted = surface->ledger_tag == 0 || (!surface->no_footprint && surface->ledger_tag != 2);
        if (counted) result.footprint_bytes += nonvolatile;
        const auto primary = counted || surface->ledger_tag == 2 ? nonvolatile : 0;
        result.nonvolatile[surface->ledger_tag] += primary;
        result.other[surface->ledger_tag] += resident - primary;
    }
    return true;
}

uint32_t surface_trap(Cpu& cpu, Port& port, IpcLock& lock, std::string& missing) {
    if (port.io_owner_pid != cpu.proc.pid) { missing = "IOSurface trap across tasks"; return 0; }
    const auto index = cpu.x(1);
    if (index > 5) {
        missing = "IOSurface user client trap " + std::to_string(index); return 0;
    }
    if (port.io_connection_closed || cpu.x(2) > UINT32_MAX) return bad_argument;
    const auto id = uint32_t(cpu.x(2));
    if (index == 5) {
        // kext 0xfffffff029d0d7c0 drops the retired reference from the
        // connection's pending-release list after userspace disposes wrappers.
        auto pending = port.retired_surfaces.find(id);
        if (pending == port.retired_surfaces.end() || pending->second.empty()) return bad_argument;
        if (!release_surface_binding(cpu.proc.mem, pending->second.front())) {
            missing = "IOSurface release of modified guest mapping"; return 0;
        }
        pending->second.pop_front();
        if (pending->second.empty()) port.retired_surfaces.erase(pending);
        return 0;
    }
    auto it = port.surfaces.find(id);
    if (it == port.surfaces.end()) return bad_argument;
    const auto options = cpu.x(3);
    // 21D61 IOSurface trap 0xfffffff029d0ef70..efc0: bit 2 orders a
    // read (1) or write (2) against earlier surface accesses, then ends
    // that transaction before the ordinary lock. For a blocking read the
    // only conflicting producer here is the pending Metal writer. Its
    // shared readback below waits for the fence and publishes its pixels.
    // Do not extend this to writers (would also need pending GPU reads)
    // or combine it with AvoidSync. Unlock tests only bit 0 (29cf7400).
    constexpr uint64_t ordered_read = 4 | 1;
    if ((index == 2 || index == 3) && (options & ~3ull) && options != ordered_read) {
        missing = "IOSurface lock options " + std::to_string(options);
        return 0;
    }
    if (index == 2) {
        // 21D61 IOSurface 0xfffffff029cf6eb0..6ecc: AvoidSync + outstanding
        // writer -> kIOReturnCannotLock. Otherwise synchronize outside the
        // lock (6f2c -> 70b0, 7218..7278) before exposing the pixels.
        auto pixels = it->second.storage->pixel_object;
        std::shared_ptr<SurfaceReadback> writer;
        {
            std::lock_guard guard(pixels->mutex);
            writer = pixels->surface_readback;
        }
        if (writer) {
            if (options & 2) return 0xe00002cc;
            if (cpu.proc.opts.trace_kernel)
                std::fprintf(stderr, "[iosurface] pid=%u lock id=%u waiting for Metal readback\n", cpu.proc.pid, id);
            lock.unlock();
            try {
#ifdef _WIN32
                GpuCall call(cpu.proc);
#endif
                writer->finish(*pixels);
            }
#ifdef _WIN32
            catch (const GpuCancelled&) { lock.lock(); return bad_argument; }
#endif
            catch (const std::exception& e) { missing = std::string("IOSurfaceLock GPU readback: ") + e.what(); }
            lock.lock();
            if (!missing.empty()) return 0;
            it = port.surfaces.find(id);
            if (port.io_connection_closed || it == port.surfaces.end() || it->second.storage->pixel_object != pixels)
                return bad_argument;
        }
    }
    auto& surface = it->second;
    if (index == 0 || index == 1) {
        // 21D61 0xfffffff029d0ec70/ed98: two saturating per-client
        // counts. Only first use / last unuse update the surface's shared
        // 32-bit counts at state+0x18, observed by IOSurfaceIsInUse.
        const uint32_t kind = uint32_t(cpu.x(3));
        if (kind > 1) return bad_argument;
        auto& count = surface.uses[kind];
        const auto old = count;
        if (index == 0) { if (count != UINT32_MAX) ++count; }
        else if (count) --count;
        if (bool(old) != bool(count)) change_surface_use(*surface.object, kind, count != 0);
        return 0;
    }
    if (index == 4) { // kext 0xfffffff029d0d934 moves the active ref to the release list.
        try { port.retired_surfaces[id].push_back(std::move(surface)); }
        catch (const std::bad_alloc&) { return no_memory; }
        port.retired_surfaces[id].back().released = true;
        port.surfaces.erase(it);
        return 0;
    }
    // 21D61 kext 0xfffffff029cf6e84 and 0xfffffff029cf73d4 maintain
    // separate reader/writer depths. A write lock advances the seed; write
    // unlock increments the second shared counter. Both copy out the seed.
    const bool ro = options & 1;
    uint32_t& depth = ro ? surface.readers : surface.writers;
    if (index == 2) {
        ++depth;
        if (!ro) ++surface.object->seed;
    } else {
        if (!depth) return bad_argument;
        --depth;
        if (!ro) ++surface.object->write_unlocks;
    }
    if (!cpu.proc.mem.store(surface.state+12, surface.object->seed) ||
        !cpu.proc.mem.store(surface.state+16, surface.object->write_unlocks)) {
        missing = "IOSurface shared status mapping unavailable"; return 0;
    }
    return cpu.proc.mem.store(cpu.x(4), surface.object->seed) ? 0 : 14; // kext uses BSD copyout()
}
}
