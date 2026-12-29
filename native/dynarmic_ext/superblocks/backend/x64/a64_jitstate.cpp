/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_jitstate.h"

#include <cstdlib>
#include <cstring>

#include <mcl/assert.hpp>
#include <mcl/bit/bit_field.hpp>

#ifdef _WIN32
#    define WIN32_LEAN_AND_MEAN
#    define NOMINMAX
#    include <windows.h>
#endif

#include "dynarmic/frontend/A64/a64_location_descriptor.h"

namespace Dynarmic::Backend::X64 {

/**
 * Comparing MXCSR and FPCR
 * ========================
 *
 * SSE MSCSR exception masks
 * -------------------------
 * PM   bit 12  Precision Mask
 * UM   bit 11  Underflow Mask
 * OM   bit 10  Overflow Mask
 * ZM   bit 9   Divide By Zero Mask
 * DM   bit 8   Denormal Mask
 * IM   bit 7   Invalid Operation Mask
 *
 * A64 FPCR exception trap enables
 * -------------------------------
 * IDE  bit 15  Input Denormal exception trap enable
 * IXE  bit 12  Inexact exception trap enable
 * UFE  bit 11  Underflow exception trap enable
 * OFE  bit 10  Overflow exception trap enable
 * DZE  bit 9   Division by Zero exception trap enable
 * IOE  bit 8   Invalid Operation exception trap enable
 *
 * SSE MXCSR mode bits
 * -------------------
 * FZ   bit 15  Flush To Zero
 * DAZ  bit 6   Denormals Are Zero
 * RN   bits 13-14  Round to {0 = Nearest, 1 = Negative, 2 = Positive, 3 = Zero}
 *
 * A64 FPCR mode bits
 * ------------------
 * AHP  bit 26  Alternative half-precision
 * DN   bit 25  Default NaN
 * FZ   bit 24  Flush to Zero
 * RMode    bits 22-23  Round to {0 = Nearest, 1 = Positive, 2 = Negative, 3 = Zero}
 * FZ16 bit 19  Flush to Zero for half-precision
 */

constexpr u32 FPCR_MASK = 0x07C89F00;

u32 A64JitState::GetFpcr() const {
    return fpcr;
}

static A64JitState::Target* NewTargets() {
    const size_t size = sizeof(A64JitState::Target) * A64JitState::kTargets;
#ifdef _WIN32
    // Zeroed pages that cost nothing until an entry is written.
    auto* const table = static_cast<A64JitState::Target*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    auto* const table = static_cast<A64JitState::Target*>(std::calloc(1, size));
#endif
    ASSERT(table);
    // An empty entry has PC 0, which belongs in the first one: only there
    // could it be found. That one starts with a PC of the last entry.
    table[0].pc = ~u64(0);
    return table;
}

void A64JitState::UseTargets() {
    for (const TargetMode& mode : target_modes) {
        if (mode.targets && mode.dispatch_fpcr == dispatch_fpcr) {
            targets = mode.targets;
            return;
        }
    }
    for (TargetMode& mode : target_modes) {
        if (!mode.targets) {
            mode = {dispatch_fpcr, NewTargets()};
            targets = mode.targets;
            return;
        }
    }
    // More modes than tables: the oldest one starts over.
    TargetMode& mode = target_modes[next_target_mode++ % target_modes.size()];
    std::memset(static_cast<void*>(mode.targets), 0, sizeof(Target) * kTargets);
    mode.targets[0].pc = ~u64(0);
    mode.dispatch_fpcr = dispatch_fpcr;
    targets = mode.targets;
}

void A64JitState::FreeTargets() {
    for (TargetMode& mode : target_modes) {
        if (!mode.targets) continue;
#ifdef _WIN32
        VirtualFree(mode.targets, 0, MEM_RELEASE);
#else
        std::free(mode.targets);
#endif
        mode = {};
    }
    targets = nullptr;
}

void A64JitState::SetFpcr(u32 value) {
    fpcr = value & FPCR_MASK;
    const u64 dispatch = static_cast<u64>(fpcr & A64::LocationDescriptor::fpcr_mask) << A64::LocationDescriptor::fpcr_shift;
    if (dispatch != dispatch_fpcr || !targets) {
        // Return predictions and indirect destinations are found by PC alone.
        dispatch_fpcr = dispatch;
        returns_stale = 1;
        UseTargets();
    }

    asimd_MXCSR &= 0x0000003D;
    guest_MXCSR &= 0x0000003D;
    asimd_MXCSR |= 0x00001f80;
    guest_MXCSR |= 0x00001f80;  // Mask all exceptions

    // RMode
    const std::array<u32, 4> MXCSR_RMode{0x0, 0x4000, 0x2000, 0x6000};
    guest_MXCSR |= MXCSR_RMode[(value >> 22) & 0x3];

    if (mcl::bit::get_bit<24>(value)) {
        guest_MXCSR |= (1 << 15);  // SSE Flush to Zero
        guest_MXCSR |= (1 << 6);   // SSE Denormals are Zero
    }
}

/**
 * Comparing MXCSR and FPSR
 * ========================
 *
 * SSE MXCSR exception flags
 * -------------------------
 * PE   bit 5   Precision Flag
 * UE   bit 4   Underflow Flag
 * OE   bit 3   Overflow Flag
 * ZE   bit 2   Divide By Zero Flag
 * DE   bit 1   Denormal Flag                                 // Appears to only be set when MXCSR.DAZ = 0
 * IE   bit 0   Invalid Operation Flag
 *
 * A64 FPSR cumulative exception bits
 * ----------------------------------
 * QC   bit 27  Cumulative saturation bit
 * IDC  bit 7   Input Denormal cumulative exception bit       // Only ever set when FPCR.FTZ = 1
 * IXC  bit 4   Inexact cumulative exception bit
 * UFC  bit 3   Underflow cumulative exception bit
 * OFC  bit 2   Overflow cumulative exception bit
 * DZC  bit 1   Division by Zero cumulative exception bit
 * IOC  bit 0   Invalid Operation cumulative exception bit
 */

u32 A64JitState::GetFpsr() const {
    const u32 mxcsr = guest_MXCSR | asimd_MXCSR;
    u32 fpsr = 0;
    fpsr |= (mxcsr & 0b0000000000001);       // IOC = IE
    fpsr |= (mxcsr & 0b0000000111100) >> 1;  // IXC, UFC, OFC, DZC = PE, UE, OE, ZE
    fpsr |= fpsr_exc;
    fpsr |= (fpsr_qc == 0 ? 0 : 1) << 27;
    return fpsr;
}

void A64JitState::SetFpsr(u32 value) {
    guest_MXCSR &= ~0x0000003D;
    asimd_MXCSR &= ~0x0000003D;
    fpsr_qc = (value >> 27) & 1;
    fpsr_exc = value & 0x9F;
}

}  // namespace Dynarmic::Backend::X64
