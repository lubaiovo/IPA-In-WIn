// Host side of the IPAShim bridge (`svc #0x1338`, operation in x16).
// The bridge carries only display configuration, frame data, GPU commands and
// input events between the guest replacement layer and the host; it never
// carries Objective-C objects. Unknown operations stop the guest.
#pragma once

#include <cstdint>

namespace ipa {

class Cpu;
class Process;

constexpr uint32_t kBridgeSvc = 0x1338;
constexpr uint64_t kBridgeAbiVersion = 16; // 5: IPAMetalTranslation carries threadgroup memory lengths; 6: IPAMetalArgumentLayout; 7: IPAMetalFunctionArguments; 8: IPAMetalFunctionConstants; 9: IPANetworkInformation; 10: IPAMetalCopyDepthPlane; 11: IPAFilteredOverlayLayer luminance curve and brightness; 12: IPAFilteredOverlayLayer crop; 13: render slots (slot_bridge.h), role 2; 14: IPAMetalTranslation.samples; 15: pointer-stage diagnostics (pointer_bridge.h); 16: alpha-preserving backdrop matrix

void bridge_call(Cpu& cpu);
// After the guest stopped: --capture-frame also keeps the last presented frame.
void capture_last_frame(Process& proc);

}  // namespace ipa
