#pragma once
#include <stdint.h>

// Private to the V1 media capture plug-in. No IPAShim attach or App ABI.
// x0: operation, x1: stream token, x2: IPACameraBuffer for Read.
// Returns 1 for success, 0 for no new frame, -1 for unavailable.
enum { IPACameraSource = 163, IPACameraStart = 1, IPACameraRead, IPACameraStop,
       IPACameraSupportsHD, IPACameraStartHD };
typedef struct {
    uint64_t plane[2], stride[2];
    uint32_t width, height, format, reserved;
    int64_t pts; // 100 ns on the host clock
} IPACameraBuffer;
