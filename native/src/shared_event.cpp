#include "shared_event.h"
#include "cpu.h"
#include "guest_memory.h"
#include "guest_process.h"
#include <chrono>
#include <cstring>

namespace ipa {
namespace {
constexpr uint32_t bad_argument = 0xe00002c2u, no_memory = 0xe00002bdu, ipc_error = 0xe00002bfu, timed_out = 0xe00002d6u;

// xnu-10002.81.5 iokit/Kernel/IOUserClient.cpp _sendAsyncResult64 with the four
// arguments of IOSurface.kext 0xfffffff029cea9ac: block, event, the value that
// was asked for (not the one reached), and its high word once more.
MachMessage event_notification(const SharedEvent::Notification& n) {
    constexpr uint32_t reference = 24 + 8, content = reference + 8 * 8, args = content + 4, size = args + 4 * 8 + 4;
    MachMessage message;
    message.bytes.resize(size);
    const auto put = [&](size_t at, auto v) { std::memcpy(message.bytes.data() + at, &v, sizeof v); };
    put(0, uint32_t(17u << 8));
    put(4, size);
    put(20, uint32_t(53));      // kOSNotificationMessageID
    put(24, uint32_t(4 + 4 * 8));
    put(28, uint32_t(150));     // kIOAsyncCompletionNotificationType
    put(reference + 8, n.callback);
    put(reference + 16, n.listener);
    const uint64_t values[]{n.block, n.event, n.value, n.value >> 32};
    for (size_t k = 0; k < 4; ++k) put(args + 8 * k, values[k]);
    return message;
}
}

// Another client of the events of a page: the section where it already has it,
// or a new mapping.
uint64_t Kernel::shared_event_address(Port& connection, const SharedEvent& event) {
    auto& region = connection.shared_event_pages[event.page];
    if (!region.address) {
        const auto address = process_.mem.map_section(event.page->object->section.get(), SharedEventPage::slots * sizeof(uint64_t),
                                                      "iosurface_events", event.page->object);
        if (!address) { connection.shared_event_pages.erase(event.page); return 0; }
        region.address = *address;
        region.size = SharedEventPage::slots * sizeof(uint64_t);
        region.host = event.page->host;
        region.object = event.page->object;
    }
    return region.address + uint64_t(event.slot) * sizeof(uint64_t);
}

// Selector 36, IOSurface.kext 0xfffffff029d0fac4: options -> port name, address
// of the value. Options above 3 fail like a failed allocation (0xfffffff029ceb82c).
uint32_t Kernel::create_shared_event(Port& connection, uint64_t options, uint32_t& name, uint64_t& address) {
    if (options > 3) return no_memory;
    auto& pages = domain_->shared_event_pages;
    auto event = std::make_shared<SharedEvent>();
    for (const auto& page : pages)
        if (!page->free.empty() || page->used < SharedEventPage::slots) { event->page = page; break; }
    if (!event->page) {
        SharedRegion region;
        if (!map_shared_region(process_.mem, SharedEventPage::slots * sizeof(uint64_t), "iosurface_events", region)) return no_memory;
        auto page = std::make_shared<SharedEventPage>();
        page->object = region.object;
        page->host = region.host;
        connection.shared_event_pages[page] = region;
        pages.push_back(page);
        event->page = std::move(page);
    }
    auto& page = *event->page;
    if (page.free.empty()) event->slot = page.used++;
    else event->slot = page.free.back(), page.free.pop_back();
    event->options = options;
    event->id = ++domain_->shared_event_id;
    event->value().store(0);
    address = shared_event_address(connection, *event);
    if (!address) return no_memory;
    auto port = std::make_shared<Port>();
    port->kind = PortKind::IOSurfaceSharedEvent;
    port->shared_event = std::move(event);
    name = copyout_send_right(port, 17);
    return 0;
}

std::shared_ptr<Port> Kernel::shared_event_port(uint32_t name) {
    // copyObjectForPortNameInTask borrows a send right of an IOKit object.
    const auto* e = entry(name);
    return e && e->send_refs && e->port && e->port->active && e->port->shared_event ? e->port : nullptr;
}

// IOSurface.kext 0xfffffff029ceba3c: the value only rises, unless the event was
// made for rollback; what waits for a value reached is told in order.
void Kernel::signal_shared_event(Cpu& cpu, SharedEvent& event, uint64_t value) {
    auto current = event.value();
    if (!(event.options & SharedEvent::kRollback) && value <= current.load()) return;
    current.store(value);
    for (auto it = event.pending.begin(); it != event.pending.end();) {
        if (it->value > value) { ++it; continue; }
        if (it->wake->active) enqueue(cpu, it->wake, event_notification(*it));
        it = event.pending.erase(it);
    }
    cv_.notify_all(WaitSet::Source::Sync);
}

uint32_t Kernel::set_shared_event(Cpu& cpu, uint32_t name, uint64_t value) {
    const auto port = shared_event_port(name);
    if (!port) return ipc_error;
    signal_shared_event(cpu, *port->shared_event, value);
    return 0;
}

// Selector 38, 0xfffffff029d0fbb8: value, address of the value, trace ID, options.
uint32_t Kernel::query_shared_event(Port& connection, uint32_t name, std::array<uint64_t, 4>& out) {
    const auto port = shared_event_port(name);
    if (!port) return ipc_error;
    const auto& event = *port->shared_event;
    out = {event.value().load(), shared_event_address(connection, event), event.id, event.options};
    return out[1] ? 0 : no_memory;
}

// Selector 39, 0xfffffff029d0fccc: a listener of this connection, by the refcon
// it was added with, hears once when the value is at least the one given.
uint32_t Kernel::notify_shared_event(Cpu& cpu, Port& connection, uint32_t name, uint64_t listener, uint64_t event, uint64_t block, uint64_t value) {
    const auto port = shared_event_port(name);
    if (!port) return ipc_error;
    const auto found = connection.io_surface_listeners.find(listener);
    if (found == connection.io_surface_listeners.end()) return bad_argument;
    SharedEvent::Notification n{found->second.wake_port, found->second.callback, listener, event, block, value};
    if (port->shared_event->value().load() < value) port->shared_event->pending.push_back(std::move(n));
    else if (n.wake->active) enqueue(cpu, n.wake, event_notification(n));
    return 0;
}

// Trap 6, 0xfffffff029d0f110: wait at most so many milliseconds.
uint32_t Kernel::wait_shared_event(Cpu& cpu, IpcLock& lock, uint32_t name, uint64_t value, uint32_t milliseconds) {
    const auto port = shared_event_port(name);
    if (!port) return ipc_error;
    const auto event = port->shared_event; // its value outlives the port
    const auto reached = [&] { return event->value().load() >= value; };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    cv_.wait_until(lock, deadline, [&] { return reached() || cpu.proc.exiting || cpu.thread.safe_abort_pending(); });
    return reached() ? 0 : timed_out;
}
} // namespace ipa
