#pragma once
#include <stddef.h>
#include <stdint.h>

enum { IPAPointerEnabled = 7, IPAPointerSubscribe, IPAPointerNext };

// Optional stage diagnostics. Stages 1-15 retain the packet payload:
// a0 = stage, a1 = packet timestamp (zero before dequeue), a2 = phase.
enum { IPAPointerTraceEnabled = 133, IPAPointerTraceStage = 134 };
// op133 returns zero when disabled. Every nonzero mask includes bit0 so an
// older shim's !=0 check remains valid. A new shim must retain the raw mask.
enum { IPAPointerTracePackets = 1, IPAPointerTracePresents = 2 };
enum {
    IPAPointerTraceReceive = 1,
    IPAPointerTraceDeliveryEnter,
    IPAPointerTracePending,
    IPAPointerTraceEmpty,
    IPAPointerTraceDequeued,
    IPAPointerTraceMainScheduled,
    IPAPointerTraceMainEnter,
    IPAPointerTraceMainConverted,
    IPAPointerTraceFetchScheduled,
    IPAPointerTraceFetchEnter,
    IPAPointerTraceHidEnter,
    IPAPointerTraceHidReturn,
    IPAPointerTracePendingCleared,
    IPAPointerTracePresentEnter,
    IPAPointerTracePresentExit,
};
// Stages above 15 require IPAPointerTracePresents. They reuse the ring fields:
// a1 (packet) = nonzero process-local present ID, a2 (phase) = outcome below.
// Entry records use Interrupted until their matching exit provides an outcome.
enum {
    IPAPointerTraceFrameEnter = 16, IPAPointerTraceFrameExit,
    IPAPointerTraceFramePrepareEnter, IPAPointerTraceFramePrepareExit,
    IPAPointerTracePlanePrepareEnter, IPAPointerTracePlanePrepareExit,
    IPAPointerTracePlaneBitmapEnter, IPAPointerTracePlaneBitmapExit,
    IPAPointerTracePlanePublishEnter, IPAPointerTracePlanePublishExit,
    IPAPointerTraceFallbackDrawEnter, IPAPointerTraceFallbackDrawExit,
    IPAPointerTraceFallbackPublishEnter, IPAPointerTraceFallbackPublishExit,
    IPAPointerTraceDirectPublishEnter, IPAPointerTraceDirectPublishExit,
};
enum {
    IPAPresentTraceInterrupted = 0, // no explicit completion, including exceptions
    IPAPresentTraceComplete,        // preparation/drawing completed, no publish claim
    IPAPresentTraceAccepted,        // existing BOOL publication returned YES
    IPAPresentTraceDeclined,        // existing BOOL publication returned NO
    IPAPresentTraceSubmitted,       // statusless bridge returned, no display guarantee
    IPAPresentTraceNoWindows,
    IPAPresentTraceNoOverlay,
    IPAPresentTraceUnchanged,
    IPAPresentTraceInvalidDimensions,
    IPAPresentTraceAllocationFailed,
    IPAPresentTraceUnsupported,
    IPAPresentTraceDirectAccepted,  // frame completed via the direct BOOL path
    IPAPresentTracePlanesAccepted,  // presentOverlayPlanes returned YES
    IPAPresentTraceFallbackSubmitted,
};
enum { IPAPointerDown = 1, IPAPointerMove, IPAPointerUp, IPAPointerCancel, IPAPointerStationary };
// WebKit HIDEventGenerator.mm, HIDMaxTouchCount. Slots do not move when
// another finger leaves. A zero phase is an unused slot.
enum { IPAMaxFingers = 5 };
typedef struct {
    double x, y;
    float pressure, majorRadius, minorRadius;
    uint32_t phase;
} IPAFinger;
typedef struct {
    double x, y; // normalized to the DXGI client area, origin at top left
    uint64_t timestamp; // guest mach_absolute_time units
    uint32_t phase, reserved; // zero for the original single contact, otherwise a slot bitmap
    IPAFinger fingers[IPAMaxFingers];
} IPAPointerEvent;
// IPAPointerNext still takes the original size. A caller can offer extra
// space in its third argument. Old hosts ignore it and return only the prefix.
#define IPA_POINTER_PREFIX offsetof(IPAPointerEvent, fingers)
