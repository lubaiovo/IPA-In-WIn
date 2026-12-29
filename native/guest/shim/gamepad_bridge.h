#pragma once
#include <stdint.h>

// IPAPointerEnabled with the packet size in x0 returns this additional
// capability bit. An ABI 31 runner predating it returns only 0 or 1.
// 158 is IPAPickScope (picker_bridge.h).
enum { IPAGamepadAvailable = 4, IPAGamepadCount = 4, IPAGamepadSubscribe = 160, IPAGamepadNext = 161,
       IPAGamepadMotors = 162 }; // a0 = slot, a1 = the low band motor << 16 | the high band motor, each 0...65535

typedef struct {
    uint64_t timestamp; // guest mach_absolute_time
    uint32_t slot;      // one-based, including on disconnect
    uint16_t buttons;   // XInput.h XINPUT_GAMEPAD_* bits
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
    uint32_t connected;
    int32_t battery;     // XInput.h BATTERY_LEVEL_*, -1 when unavailable or wired
} IPAGamepadEvent;
