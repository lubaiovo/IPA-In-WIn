#pragma once

#include "surface_memory.h"
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <vector>

namespace ipa {
struct Port;

// The current values of shared events: one section, mapped into every client
// that has an event of it. A free slot can be used for another event.
struct SharedEventPage {
    static constexpr uint32_t slots = 0x10000 / sizeof(uint64_t);
    std::shared_ptr<SharedAnonymousObject> object;
    uint8_t* host = nullptr;
    uint32_t used = 0;           // slots handed out so far
    std::vector<uint32_t> free;  // given back
};

// 21D61 IOSurface.kext IOSurfaceSharedEvent (IOSurfaceEvent.cpp), the object
// behind MTLSharedEvent: a 64-bit value that user space reads in place, and
// what waits for it. Everything here is under the IPC domain's lock.
struct SharedEvent {
    static constexpr uint64_t kRollback = 1; // options bit 0: the value may go down
    std::shared_ptr<SharedEventPage> page;
    uint32_t slot = 0;
    uint64_t id = 0, options = 0;
    // One notifyListener:atValue:block:, in the order they were asked for.
    struct Notification {
        std::shared_ptr<Port> wake;
        uint64_t callback, listener, event, block, value;
    };
    std::list<Notification> pending;

    std::atomic_ref<uint64_t> value() const {
        return std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(page->host + size_t(slot) * sizeof(uint64_t)));
    }
    ~SharedEvent() { if (page) page->free.push_back(slot); }
};
} // namespace ipa
