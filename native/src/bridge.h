// Host side of the IPAShim bridge (`svc #0x1338`, operation in x16).
// The bridge carries only display configuration, frame data, GPU commands and
// input events between the guest replacement layer and the host; it never
// carries Objective-C objects. Unknown operations stop the guest.
#pragma once

#include <cstdint>
#include <stop_token>

namespace ipa {

class Cpu;
struct Process;

void photo_bridge_call(Cpu& c, uint64_t op); // photo_bridge.cpp
constexpr uint32_t kBridgeSvc = 0x1338;
constexpr uint64_t kBridgeAbiVersion = 31; // 5: IPAMetalTranslation carries threadgroup memory lengths; 6: IPAMetalArgumentLayout; 7: IPAMetalFunctionArguments; 8: IPAMetalFunctionConstants; 9: IPANetworkInformation; 10: IPAMetalCopyDepthPlane; 11: IPAFilteredOverlayLayer luminance curve and brightness; 12: IPAFilteredOverlayLayer crop; 13: render slots (slot_bridge.h), role 2; 14: IPAMetalTranslation.samples; 15: pointer-stage diagnostics (pointer_bridge.h); 16: alpha-preserving backdrop matrix; 17: placement heaps (IPAMetalNewHeap kind, IPAMetalPlaceResource), IPAMetalFunctionReturnType, IPAMetalFunctionStitchingArguments; 18: CAContext video planes; 19: IPAMetalAttachXRSurface; 20: IPAMetalCreateTexture optional 420 surface; 21: keyboard and input method (text_bridge.h); 22: IPAMetal420Surface.matrix; 23: IPAWindowSceneSize; 24: IPAMetalTranslation.fetched; 25: IPAMetalResolveDepth; 26: IPAMetalDraw.stencil_back; 27: the time in IPAMetalPresent; 28: IPAMetalDraw.raster_array; 29: patch draws; 30: IPARemotePlane.rate; 31: IPARemotePlane.queue

void bridge_call(Cpu& cpu);
// Opens the graphics device of an App that is about to start, on a host thread.
void prepare_metal(Process& proc);
void finish_metal(Process& proc); // before _Exit, which skips the device destructor
// After the guest stopped: --capture-frame also keeps the last presented frame.
void capture_last_frame(Process& proc);
void capture_settled_frames(Process& proc, std::stop_token stop); // returns at once unless it was asked for

}  // namespace ipa
