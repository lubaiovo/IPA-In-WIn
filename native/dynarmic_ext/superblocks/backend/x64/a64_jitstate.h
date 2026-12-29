// ipa-runner shared code
/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>

#include <mcl/stdint.hpp>

#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/common/atomic.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"

namespace Dynarmic::Backend::X64 {

class BlockOfCode;

#ifdef _MSC_VER
#    pragma warning(push)
#    pragma warning(disable : 4324)  // Structure was padded due to alignment specifier
#endif

struct A64JitState {
    using ProgramCounterType = u64;

    A64JitState() { ResetRSB(); }

    // R15 points at X30, the most frequently addressed register. Keep the
    // other call/return fields and all but X13-X15 within signed disp8.
    struct Target;
    static constexpr size_t kHigh = 16;
    // Translated code compares RSP with this one field to see that its return
    // stack is full or that a halt was requested: see Halt.
    volatile u64 return_limit = 0;
    u64 sp = 0;
    std::array<u64, 31 - kHigh> high{};
    Target* targets = nullptr;  // of the current mode; never null in translated code
    volatile u32 halt_reason = 0;
    u32 cpsr_nzcv = 0;
    std::array<u64, kHigh> low{};
    u64 pc = 0;

    static constexpr size_t RegOffset(size_t index) {
        return index < kHigh ? offsetof(A64JitState, low) + sizeof(u64) * index
                             : offsetof(A64JitState, high) + sizeof(u64) * (index - kHigh);
    }

    u32 GetPstate() const {
        return NZCV::FromX64(cpsr_nzcv);
    }
    void SetPstate(u32 new_pstate) {
        cpsr_nzcv = NZCV::ToX64(new_pstate);
    }

    alignas(16) std::array<u64, 64> vec{};  // Extension registers.

    // For internal use (See: BlockOfCode::RunCode)
    u32 guest_MXCSR = 0x00001f80;
    u32 asimd_MXCSR = 0x00009fc0;

    // Exclusive state
    static constexpr u64 RESERVATION_GRANULE_MASK = 0xFFFF'FFFF'FFFF'FFF0ull;
    u8 exclusive_state = 0;

    // Return predictions are on the host stack (BlockOfCode::returns_on_stack):
    // a guest call pushes the return address as the guest writes it to X30,
    // without the FPCR mode of a location descriptor, and is a host CALL; the
    // guest's return compares and is a host RET, which the host predicts from
    // its own return stack. About the newest kHostReturns are kept: beyond
    // return_limit the next check starts again from the bottom. Checks are on
    // the ways back, on indirect branches and on returns that do not match,
    // so a chain of calls to ever higher addresses goes further, by 16 bytes
    // for each function. SetFpcr marks them stale
    // when the mode changes, and translated code drops them after the host
    // call that can change it. The arrays below are only for JitStateInfo.
    static constexpr size_t kHostReturns = 1024;
    u8 returns_stale = 0;
    static constexpr size_t RSBSize = 32;  // MUST be a power of 2.
    static constexpr size_t RSBPtrMask = RSBSize - 1;
    u32 rsb_ptr = 0;
    std::array<u64, RSBSize> rsb_location_descriptors;
    std::array<u64, RSBSize> rsb_codeptrs;
    void ResetRSB() {
        rsb_location_descriptors.fill(0xFFFFFFFFFFFFFFFFull);
        rsb_codeptrs.fill(0);
    }

    // Destinations of this thread's indirect branches: what an emitted BR
    // looks at first. Nobody else reads or writes it, so key and code need
    // no atomic pair, and the key is the PC alone: each FPCR mode the thread
    // has used keeps its own table, and SetFpcr switches between them.
    // A retired block stays reachable (RedirectRetiredBlock), as for returns.
    struct Target {
        u64 pc;
        const void* code;
    };
    static constexpr size_t kTargetBits = 12;
    static constexpr size_t kTargets = size_t(1) << kTargetBits;
    static constexpr u32 kTargetIndexMask = u32(kTargets - 1) << 2;  // of a PC; times 4 is the entry's offset
    static size_t TargetIndex(u64 pc_) { return size_t(pc_ >> 2) & (kTargets - 1); }
    struct TargetMode {
        u64 dispatch_fpcr;
        Target* targets;
    };
    std::array<TargetMode, 4> target_modes{};
    u32 next_target_mode = 0;
    void UseTargets();   // selects, making or reusing one, the table of dispatch_fpcr
    void FreeTargets();
    void RememberTarget(u64 pc_, const void* code) {
        Target& entry = targets[TargetIndex(pc_)];
        entry.pc = pc_;
        entry.code = code;
    }

    u32 fpsr_exc = 0;
    u32 fpsr_qc = 0;
    u32 fpcr = 0;
    u64 dispatch_fpcr = 0; // FPCR bits at their location-descriptor positions
    u32 GetFpcr() const;
    u32 GetFpsr() const;
    void SetFpcr(u32 value);
    void SetFpsr(u32 value);

    // The thread executing this state, for code that belongs to no particular Jit.
    void* jit = nullptr;
    void* callbacks = nullptr;
    u64* tpidr = nullptr;
    const u64* tpidrro = nullptr;
    u64 fastmem_base = 0;
    void* dispatch_table = nullptr; // of the process, see SharedCode::UseDispatchTable
    u32 dispatch_mask = 0;
    int* monitor_lock = nullptr;
    u64* monitor_addresses = nullptr;
    u64* monitor_address = nullptr;
    void* monitor_value = nullptr;
    const u64* monitor_active = nullptr;
    // The reservation of the inline LDXR and STXR: see exclusive_versions in shared_code_patch.py.
    u64* exclusive_versions = nullptr;
    u64 exclusive_address = 0;
    u64 exclusive_version = 0;
    alignas(16) std::array<u64, 2> exclusive_value{};
    const void* user_config = nullptr;

    // Diagnostic totals belong to the executing Jit, never the shared block.
    u64 indirect = 0, indirect_miss = 0;
    u64 pushes = 0, returns = 0, return_miss = 0, return_lookup = 0, return_slow = 0;
    u64 last_dispatch_us = 0;
    static void ReportDispatch(A64JitState* state);

    /// From any thread. A request sets the limit as well, in this order; the entry
    /// of RunCode and terminal_handler_limit set the real limit with an XCHG and look
    /// for a request after it. So a request is seen there or leaves the limit raised.
    void Halt(u32 reason) {
        Atomic::Or(&halt_reason, reason);
        return_limit = ~u64(0);
    }

    u64 GetUniqueHash() const noexcept {
        return (pc & A64::LocationDescriptor::pc_mask) | dispatch_fpcr;
    }
};

#ifdef _MSC_VER
#    pragma warning(pop)
#endif

static_assert(A64JitState::RegOffset(30) == 128);

using CodePtr = const void*;

}  // namespace Dynarmic::Backend::X64
