#include "surface_memory.h"
#include "guest_memory.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <limits>
#include <memory>

namespace ipa {
namespace {

bool round_section(uint64_t size, uint64_t& rounded) {
    constexpr uint64_t mask = GuestMemory::kSectionGranularity - 1;
    if (size > std::numeric_limits<uint64_t>::max() - mask) return false;
    rounded = (size + mask) & ~mask;
    return rounded != 0;
}

// The pages are cached also when the surface asks for write-combined ones: that
// mode only spares a device the cache traffic, and cached memory here gives the
// same bytes in a stronger order. The guest blends into these pixels and the
// compositor copies them out for every frame; x86 reads write-combined memory
// so slowly that a web page of 1170x2532 took 50 ms a frame.
std::shared_ptr<SharedAnonymousObject> create_storage(uint64_t size, bool native_view) {
    std::shared_ptr<void> section(CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_COMMIT, DWORD(size >> 32), DWORD(size), nullptr), CloseHandle);
    if (!section) return {};
    std::shared_ptr<void> view;
    if (native_view) {
        view = std::shared_ptr<void>(MapViewOfFile(section.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(size)),
                                    [](void* p) { if (p) UnmapViewOfFile(p); });
        if (!view) return {};
    }
    return GuestMemory::shared_anonymous_object(std::move(section), std::move(view), native_view ? size : 0);
}

bool create_times(SurfaceStorage& storage) {
    storage.times_object = create_storage(GuestMemory::kSectionGranularity, true);
    if (!storage.times_object) return false;
    storage.times = static_cast<uint8_t*>(storage.times_object->host_view.get());
    return true;
}

bool matches_view(const GuestMemory& memory, uint64_t address, uint64_t size,
                  const std::shared_ptr<SharedAnonymousObject>& object = {}) {
    const auto region = memory.region_at(address);
    return region && region->start == address && region->size == size &&
           (!object || region->anonymous_object == object);
}

} // namespace

std::shared_ptr<SharedAnonymousObject> reserve_surface_pages(uint64_t size) {
    uint64_t rounded;
    return round_section(size, rounded) ? create_storage(rounded, true) : nullptr;
}

bool map_surface_memory(GuestMemory& memory, uint64_t pixel_size, bool write_combine,
                        SurfaceMemory& output, SurfacePool* pool, uint32_t mode) {
    constexpr uint64_t capacity = GuestMemory::kSectionEnd - GuestMemory::kSectionBase;
    if (!pixel_size || pixel_size % GuestMemory::kPage) return false;

    uint64_t mapped_size = 0;
    const uint64_t state_size = write_combine ? GuestMemory::kSectionGranularity : 0;
    constexpr uint64_t client_size = GuestMemory::kSectionGranularity;
    if (write_combine) {
        if (!round_section(pixel_size, mapped_size) || mapped_size > capacity - state_size - client_size)
            return false;
    } else {
        if (pixel_size > std::numeric_limits<uint64_t>::max() - GuestMemory::kPage ||
            !round_section(pixel_size + GuestMemory::kPage, mapped_size) || mapped_size > capacity - client_size)
            return false;
    }

    try {
        auto storage = std::make_shared<SurfaceStorage>();
        storage->mapped_size = mapped_size;
        storage->state_mapped_size = state_size;
        storage->pixel_size = pixel_size;
        storage->write_combine = write_combine;
        // A Windows mapping needs one contiguous section. Consume a fresh
        // fitting block, transferring its lifetime to the surface. Never
        // recycle pages which may still be aliased by an exported memory entry.
        if (pool) {
            auto best = pool->free.end();
            for (auto it = pool->free.begin(); it != pool->free.end(); ++it) {
                if (it->bytes < pixel_size || it->pages->host_view_size < mapped_size) continue;
                if (it->mode != mode && !pool->switch_mode) continue;
                if (best == pool->free.end() || it->bytes < best->bytes) best = it;
            }
            if (best != pool->free.end()) {
                storage->pixel_object = std::move(best->pages);
                pool->free.erase(best);
            }
        }
        if (!storage->pixel_object) storage->pixel_object = create_storage(mapped_size, true);
        if (!storage->pixel_object) return false;
        storage->pixels = static_cast<uint8_t*>(storage->pixel_object->host_view.get());
        if (write_combine) {
            storage->state_object = create_storage(state_size, true);
            if (!storage->state_object) return false;
            storage->state = static_cast<uint8_t*>(storage->state_object->host_view.get());
        } else {
            storage->state_object = storage->pixel_object;
            storage->state = storage->pixels + pixel_size;
        }
        if (!create_times(*storage)) return false;
        return map_surface_memory(memory, storage, output);
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool map_surface_memory(GuestMemory& memory, const std::shared_ptr<SurfaceStorage>& storage,
                        SurfaceMemory& output) {
    constexpr uint64_t granularity = GuestMemory::kSectionGranularity;
    const bool client = storage && storage->client_memory;
    if (!storage || !storage->times_object || !storage->times) return false;
    if (client) {
        // The creator's pages: a mapping of the whole entry, page-sized.
        if (!storage->pixel_object || !storage->state_object || !storage->state || storage->pixels ||
            storage->write_combine || storage->state_mapped_size != granularity ||
            storage->pixel_object == storage->state_object || !storage->pixel_size ||
            storage->pixel_size % GuestMemory::kPage || storage->mapped_size != storage->pixel_size ||
            storage->mapped_size != storage->client_memory->size) return false;
    } else if (!storage || !storage->pixel_object || !storage->state_object || !storage->pixels || !storage->state ||
        !storage->pixel_size || storage->pixel_size % GuestMemory::kPage ||
        !storage->mapped_size || storage->mapped_size % granularity ||
        storage->pixel_size > storage->mapped_size) return false;
    if (client) {
    } else if (storage->write_combine) {
        if (storage->state_mapped_size != granularity || storage->pixel_object == storage->state_object) return false;
    } else if (storage->state_mapped_size || storage->pixel_object != storage->state_object ||
               storage->mapped_size - storage->pixel_size < GuestMemory::kPage ||
               storage->state != storage->pixels + storage->pixel_size) return false;
    // The state (CPU synchronization counters) of a write-combined surface is
    // not part of its pixel mapping, as on a device.
    SurfaceMemory result;
    result.mapped_size = storage->mapped_size;
    result.state_mapped_size = storage->state_mapped_size;
    result.pixel_size = storage->pixel_size;
    result.times_mapped_size = granularity;
    result.storage = storage;
    try {
        if (client) {
            uint64_t target = 0;
            std::string unsupported;
            if (memory.map_memory_entry(target, storage->mapped_size, storage->client_memory, 0,
                    kProtRead | kProtWrite, kProtRead | kProtWrite, false, unsupported, true) || !unsupported.empty())
                return false;
            result.address = target;
        } else {
            const auto pixels = memory.map_section(storage->pixel_object->section.get(), storage->mapped_size,
                "iosurface", storage->pixel_object);
            if (!pixels) return false;
            result.address = *pixels;
        }
        auto release_pixels = [&] {
            if (client) memory.unmap(result.address, result.mapped_size);
            else memory.unmap_section(result.address, result.mapped_size);
        };
        result.state = result.address + result.pixel_size;
        if (result.state_mapped_size) {
            const auto state = memory.map_section(storage->state_object->section.get(), result.state_mapped_size,
                "iosurface:state", storage->state_object);
            if (!state) {
                release_pixels();
                return false;
            }
            result.state = *state;
        }
        const auto times = memory.map_section(storage->times_object->section.get(), granularity,
            "iosurface:times", storage->times_object);
        if (!times) {
            if (result.state_mapped_size) memory.unmap_section(result.state, result.state_mapped_size);
            release_pixels();
            return false;
        }
        result.times = *times;
        output = std::move(result);
        return true;
    } catch (const std::bad_alloc&) {
        if (result.times) memory.unmap_section(result.times, result.times_mapped_size);
        if (result.state_mapped_size && result.state && result.state != result.address + result.pixel_size)
            memory.unmap_section(result.state, result.state_mapped_size);
        if (result.address) {
            if (client) memory.unmap(result.address, result.mapped_size);
            else memory.unmap_section(result.address, result.mapped_size);
        }
        return false;
    }
}

bool unmap_surface_memory(GuestMemory& memory, const SurfaceMemory& surface) {
    if (!surface.address || !surface.state || !surface.pixel_size ||
        surface.pixel_size > surface.mapped_size ||
        !surface.storage || !surface.times ||
        surface.times_mapped_size != GuestMemory::kSectionGranularity ||
        (surface.storage->client_memory ? !memory.region_at(surface.address) ||
             memory.region_at(surface.address)->start != surface.address
         : !matches_view(memory, surface.address, surface.mapped_size, surface.storage->pixel_object)) ||
        !matches_view(memory, surface.times, surface.times_mapped_size, surface.storage->times_object)) return false;
    if (surface.state_mapped_size) {
        if (!matches_view(memory, surface.state, surface.state_mapped_size, surface.storage->state_object)) return false;
    } else if (surface.state != surface.address + surface.pixel_size ||
               surface.mapped_size - surface.pixel_size < GuestMemory::kPage) {
        return false;
    }

    // Validate all views before changing any. Still attempt every release
    // if an OS unmap fails, rather than abandoning the other owned mapping.
    bool success = true;
    if (!memory.unmap_section(surface.times, surface.times_mapped_size)) success = false;
    if (surface.state_mapped_size && !memory.unmap_section(surface.state, surface.state_mapped_size))
        success = false;
    if (!(surface.storage->client_memory ? memory.unmap(surface.address, surface.mapped_size)
                                         : memory.unmap_section(surface.address, surface.mapped_size))) success = false;
    return success;
}

int wrap_surface_memory(GuestMemory& memory, uint64_t address, uint64_t size, std::shared_ptr<SurfaceStorage>& output,
                        std::string& unsupported) {
    constexpr uint64_t page = GuestMemory::kPage;
    const uint64_t start = address & ~(page - 1), offset = address - start;
    if (!size || size > UINT32_MAX || start >= GuestMemory::kAddressLimit) return 4;
    const uint64_t length = (offset + size + page - 1) & ~(page - 1);
    // IOMemoryDescriptor::withAddressRange(start, length, direction, task)
    // keeps the pages, whatever the task later does with its mapping: a
    // VM_SHARE entry of them (vm_user.c mach_make_memory_entry_internal).
    std::shared_ptr<MemoryEntryBacking> backing;
    int allowed = 0;
    const int result = memory.export_memory_entry(start, length, kProtRead | kProtWrite, false, backing, allowed, unsupported);
    if (result || !unsupported.empty()) return result;
    if (backing->pieces.size() != 1 || !backing->pieces[0].anonymous_object) {
        unsupported = "IOSurface client memory of more than one anonymous object";
        return 0;
    }
    try {
        auto storage = std::make_shared<SurfaceStorage>();
        storage->client_memory = backing;
        storage->client_offset = offset;
        storage->object_offset = backing->pieces[0].offset;
        storage->pixel_object = backing->pieces[0].anonymous_object;
        storage->pixel_size = storage->mapped_size = length;
        storage->state_mapped_size = GuestMemory::kSectionGranularity;
        storage->state_object = create_storage(storage->state_mapped_size, true);
        if (!storage->state_object) return 6;
        storage->state = static_cast<uint8_t*>(storage->state_object->host_view.get());
        if (!create_times(*storage)) return 6;
        output = std::move(storage);
        return 0;
    } catch (const std::bad_alloc&) {
        return 6;
    }
}

bool map_shared_region(GuestMemory& memory, uint64_t size, const char* tag, SharedRegion& output) {
    uint64_t rounded = 0;
    if (!round_section(size, rounded) || rounded > GuestMemory::kSectionEnd - GuestMemory::kSectionBase) return false;
    try {
        auto object = create_storage(rounded, true);
        if (!object) return false;
        const auto address = memory.map_section(object->section.get(), rounded, tag, object);
        if (!address) return false;
        output.address = *address;
        output.size = rounded;
        output.host = static_cast<uint8_t*>(object->host_view.get());
        output.object = std::move(object);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool unmap_shared_region(GuestMemory& memory, const SharedRegion& region) {
    if (!region.address || !matches_view(memory, region.address, region.size, region.object)) return false;
    return memory.unmap_section(region.address, region.size);
}

} // namespace ipa
#else
namespace ipa {
bool map_shared_region(GuestMemory&, uint64_t, const char*, SharedRegion&) { return false; }
bool unmap_shared_region(GuestMemory&, const SharedRegion&) { return false; }
std::shared_ptr<SharedAnonymousObject> reserve_surface_pages(uint64_t) { return {}; }
bool map_surface_memory(GuestMemory&, uint64_t, bool, SurfaceMemory&, SurfacePool*, uint32_t) { return false; }
bool map_surface_memory(GuestMemory&, const std::shared_ptr<SurfaceStorage>&, SurfaceMemory&) { return false; }
bool unmap_surface_memory(GuestMemory&, const SurfaceMemory&) { return false; }
int wrap_surface_memory(GuestMemory&, uint64_t, uint64_t, std::shared_ptr<SurfaceStorage>&, std::string& unsupported) {
    unsupported = "host IOSurface shared sections";
    return 0;
}
}
#endif
