#pragma once
#include <stdint.h>
// ABI 18: bounds of one video slot and its clip, normalized in the
// remote CAContext. No object pointers cross task boundaries.
typedef struct {
    uint32_t slot;
    float opacity;
    double x, y, w, h;
    double left, top, right, bottom;
    double width, height; // ABI 22: the size of the remote root, in points
    double rate, shift;   // ABI 30: the local time of the slot's layer is host time * rate + shift
    uint32_t queue, pad;  // ABI 31: 1 for a context that MediaToolbox made for a sample buffer layer, also before its first
                          // picture (slot 0). The size of its host says nothing (RenderSlots.m remoteView).
} IPARemotePlane;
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
    // CAContext id, IPARemotePlane pointer, size. slot=0 and queue=0 unpublish.
    IPARemotePublish = 135,
    IPARemoteCopy = 136,
    // App: overlay changes show with the next present of the window's base.
    IPAWindowHoldOverlay = 137,
    IPAWindowSceneSize = 157, // a0, a1 = width and height of the scene of the App in points, when they have changed
};
