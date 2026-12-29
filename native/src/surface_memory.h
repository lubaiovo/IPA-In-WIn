#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ipa {

class GuestMemory;
struct SharedAnonymousObject;
struct MemoryEntryBacking;

// Free sections of an IOSurfaceMemoryPool. Protected by the IPC domain lock.
struct SurfacePool {
    uint64_t id = 0, owner = 0;
    std::string entitlement;
    bool zero_fill = true, switch_mode = true;
    struct Block {
        uint64_t bytes;
        uint32_t mode;
        std::shared_ptr<SharedAnonymousObject> pages;
    };
    std::vector<Block> free;
};

std::shared_ptr<SharedAnonymousObject> reserve_surface_pages(uint64_t size);

// Storage belongs to the IOSurface, not its creating task or any one client.
// The native views and section handles remain valid while an exported port or
// client retains this object.
struct SurfaceStorage {
    std::shared_ptr<SharedAnonymousObject> pixel_object, state_object, times_object;
    uint8_t* pixels = nullptr;
    uint8_t* state = nullptr;
    // The surface's second shared block (21D61 IOSurface 0xfffffff029cef074,
    // +0x390; the clients' third pointer): five time stamps and at +0x28 the
    // detach mode. Like the state it is one for all clients.
    uint8_t* times = nullptr;
    uint64_t mapped_size = 0;
    uint64_t state_mapped_size = 0;
    uint64_t pixel_size = 0;
    bool write_combine = false;
    // kIOSurfaceClientAddress (21D61 IOSurface 0xfffffff029cef0c0..0f8,
    // 0xfffffff029cf4c60): the creator's own pages, from trunc_page of the
    // address over round_page(offset + size), retained as a named entry and
    // mapped anew into each client, the creator included. Its base is that
    // mapping plus client_offset (0xfffffff029d00fa0). pixel_object is the
    // entry's single anonymous object and object_offset where it starts; the
    // state page is a separate object; pixels stays null.
    std::shared_ptr<MemoryEntryBacking> client_memory;
    uint64_t client_offset = 0, object_offset = 0;
};

struct SurfaceMemory {
    uint64_t address = 0;
    uint64_t mapped_size = 0;
    uint64_t state = 0;
    // Zero when the state page is part of the pixel mapping.
    uint64_t state_mapped_size = 0;
    uint64_t pixel_size = 0;
    uint64_t times = 0; // this client's mapping of storage->times
    uint64_t times_mapped_size = 0;
    std::shared_ptr<SurfaceStorage> storage;
};

// pixel_size must already be rounded to GuestMemory::kPage. The output is
// assigned only after all views succeed; release a previous allocation before
// reusing it. A write-combined surface has a separate state page; the host
// pages are cached either way (surface_memory.cpp create_storage).
bool map_surface_memory(GuestMemory&, uint64_t pixel_size, bool write_combine, SurfaceMemory&, SurfacePool* pool = nullptr,
                        uint32_t mode = 0);
bool map_surface_memory(GuestMemory&, const std::shared_ptr<SurfaceStorage>&, SurfaceMemory&);
bool unmap_surface_memory(GuestMemory&, const SurfaceMemory&);
// Storage over [address, address + size) of the task: 0, or a kern_return_t
// for memory it cannot wrap; unsupported names what the host does not do.
int wrap_surface_memory(GuestMemory&, uint64_t address, uint64_t size, std::shared_ptr<SurfaceStorage>&,
                        std::string& unsupported);

// A shared section mapped into one task with a native view, for memory a
// host thread writes while the guest reads it (a driver's shared buffers).
struct SharedRegion {
    uint64_t address = 0, size = 0;
    uint8_t* host = nullptr;
    std::shared_ptr<SharedAnonymousObject> object;
};
// size is rounded up to the section granularity; contents start zeroed.
bool map_shared_region(GuestMemory&, uint64_t size, const char* tag, SharedRegion&);
bool unmap_shared_region(GuestMemory&, const SharedRegion&);

} // namespace ipa
