#pragma once
// Render-server slots shared between processes. On a device the render server
// keeps one slot table for all of its clients: a slot a daemon creates in its
// remote CAContext (-[CAContext createSlot], setObject:forSlot:) is drawn
// where an app's layer shows a CASlotProxy of the same slot. Here each process
// composites in-process, so the processes share what such a slot holds: the
// shared memory of a CAImageQueue (CA::Render::Shmem), as a memory entry.
enum {
    // Daemon: slot, memory entry send right (one reference moved to the
    // registry), size of the queue's shared memory. Returns 0, or 4
    // (KERN_INVALID_ARGUMENT) for a name that is not a memory entry.
    IPASlotPublish = 129,
    // App: slot, guest address of a u64 that receives the size. Returns a
    // send right to the memory entry, 0 when no process published the slot.
    IPASlotCopy = 130,
    // Daemon: slot (-[CAContext deleteSlot:]).
    IPASlotRemove = 131,
    // App: slot, IOSurface ID of an image in the slot's queue. Returns a send
    // right for IOSurfaceLookupFromMachPort, 0 when the slot's publisher does
    // not hold that surface.
    IPASlotSurface = 132,
};
