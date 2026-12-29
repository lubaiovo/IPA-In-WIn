// ipa-runner shared code
/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>
#include <unordered_map>
#include <vector>

#include <mcl/bit/bit_field.hpp>
#include <mcl/stdint.hpp>
#include <xbyak/xbyak.h>
#include <xbyak/xbyak_util.h>

#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/callback.h"
#include "dynarmic/backend/x64/constant_pool.h"
#include "dynarmic/backend/x64/host_feature.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/common/cast_util.h"
#include "dynarmic/interface/halt_reason.h"
#include "dynarmic/ir/cond.h"

namespace Dynarmic::Backend::X64 {

using CodePtr = const void*;

struct RunCodeCallbacks {
    std::unique_ptr<Callback> LookupBlock;
    std::unique_ptr<Callback> AddTicks;
    std::unique_ptr<Callback> GetTicksRemaining;
    bool enable_cycle_counting;
    size_t state_bias = 0;
    u64 constant_base = 0;  // nonzero only with a reserved R14
};

class BlockOfCode final : public Xbyak::CodeGenerator {
public:
    BlockOfCode(RunCodeCallbacks cb, JitStateInfo jsi, size_t total_code_size, std::function<void(BlockOfCode&)> rcp);
    BlockOfCode(const BlockOfCode&) = delete;

    /// Call when external emitters have finished emitting their preludes.
    void PreludeComplete();

    /// Change permissions to RW. This is required to support systems with W^X enforced.
    void EnableWriting();
    /// Change permissions to RX. This is required to support systems with W^X enforced.
    void DisableWriting();

    /// Clears this block of code and resets code pointer to beginning.
    void ClearCache();
    /// Calculates how much space is remaining to use.
    size_t SpaceRemaining() const;
    /// Ensure at least codesize bytes of code cache memory are committed at the current code_ptr.
    void EnsureMemoryCommitted(size_t codesize);
    /// Commits the pages of [begin, end), offsets from the start of the buffer, wherever the code pointers are.
    void CommitRange(size_t begin, size_t end);
    /// What lies below the code pointers of both regions is committed by CommitRange from now on.
    void CommittedUpToPositions();

    /// Runs emulated code from code_ptr.
    HaltReason RunCode(void* jit_state, CodePtr code_ptr) const;
    /// Runs emulated code from code_ptr for a single cycle.
    HaltReason StepCode(void* jit_state, CodePtr code_ptr) const;
    /// Code emitter: Returns to dispatcher
    void ReturnFromRunCode(bool mxcsr_already_exited = false);
    /// Code emitter: Returns to dispatcher, forces return to host
    void ForceReturnFromRunCode(bool mxcsr_already_exited = false);
    /// Code emitter: Makes guest MXCSR the current MXCSR
    void SwitchMxcsrOnEntry();
    /// Code emitter: Makes saved host MXCSR the current MXCSR
    void SwitchMxcsrOnExit();
    /// Code emitter: Enter standard ASIMD MXCSR region
    void EnterStandardASIMD();
    /// Code emitter: Leave standard ASIMD MXCSR region
    void LeaveStandardASIMD();
    /// Code emitter: Updates cycles remaining my calling cb.AddTicks and cb.GetTicksRemaining
    /// @note this clobbers ABI caller-save registers
    void UpdateTicks();
    /// Code emitter: Performs a block lookup based on current state
    /// @note this clobbers ABI caller-save registers
    void LookupBlock();

    /// Code emitter: Load required flags for conditional cond from rax into host rflags
    void LoadRequiredFlagsForCondFromRax(IR::Cond cond);

    /// Code emitter: Calls the function
    template<typename FunctionPointer>
    void CallFunction(FunctionPointer fn) {
        static_assert(std::is_pointer_v<FunctionPointer> && std::is_function_v<std::remove_pointer_t<FunctionPointer>>,
                      "Supplied type must be a pointer to a function");

        // The home space of the callee would be the newest return addresses of the guest, see returns_on_stack.
        const bool below = returns_on_stack && ABI_SHADOW_SPACE != 0;
        if (below) lea(rsp, ptr[rsp - ABI_SHADOW_SPACE]);
        // Through a table beside the code, so that stored code can be loaded again.
        call(qword[rip + static_cast<const void*>(call_table + HostCallIndex(reinterpret_cast<u64>(fn)))]);
        if (below) lea(rsp, ptr[rsp + ABI_SHADOW_SPACE]);
    }

    /// Code emitter: Calls the lambda. Lambda must not have any captures.
    template<typename Lambda>
    void CallLambda(Lambda l) {
        CallFunction(Common::FptrCast(l));
    }

    void ZeroExtendFrom(size_t bitsize, Xbyak::Reg64 reg) {
        switch (bitsize) {
        case 8:
            movzx(reg.cvt32(), reg.cvt8());
            return;
        case 16:
            movzx(reg.cvt32(), reg.cvt16());
            return;
        case 32:
            mov(reg.cvt32(), reg.cvt32());
            return;
        case 64:
            return;
        default:
            UNREACHABLE();
        }
    }

    Xbyak::Address Const(const Xbyak::AddressFrame& frame, u64 lower, u64 upper = 0);

    template<size_t esize>
    Xbyak::Address BConst(const Xbyak::AddressFrame& frame, u64 value) {
        return Const(frame, mcl::bit::replicate_element<u64>(esize, value),
                     mcl::bit::replicate_element<u64>(esize, value));
    }

    CodePtr GetCodeBegin() const;
    size_t GetTotalCodeSize() const;

    const void* GetReturnFromRunCodeAddress() const {
        return return_from_run_code[0];
    }

    const void* GetForceReturnFromRunCodeAddress() const {
        return return_from_run_code[FORCE_RETURN];
    }

    void int3() { db(0xCC); }

    /// Code that rarely runs is kept apart, so that the rest is dense.
    void UseColdRegion(bool cold) {
        if (cold == in_cold_region) return;
        std::swap(size_, other_position);
        in_cold_region = cold;
    }
    size_t ColdPosition() const { return in_cold_region ? size_ : other_position; }
    size_t HotPosition() const { return in_cold_region ? other_position : size_; }
    void SetColdPosition(size_t position) { (in_cold_region ? size_ : other_position) = position; }

    /// Host functions called by the code, in table order.
    const std::vector<u64>& HostCalls() const { return host_calls; }
    void AddHostCall(u64 address);
    void TruncateHostCalls(size_t count);
    ConstantPool& Constants() { return constant_pool; }
    const ConstantPool& Constants() const { return constant_pool; }
    HostFeature HostFeatures() const { return host_features; }

    /// Allocate memory of `size` bytes from the same block of memory the code is in.
    /// This is useful for objects that need to be placed close to or within code.
    /// The lifetime of this memory is the same as the code around it.
    void* AllocateFromCodeSpace(size_t size);

    void SetCodePtr(CodePtr code_ptr);
    void EnsurePatchLocationSize(CodePtr begin, size_t size);

    // ABI registers
#ifdef _WIN32
    static const Xbyak::Reg64 ABI_RETURN;
    static const Xbyak::Reg64 ABI_PARAM1;
    static const Xbyak::Reg64 ABI_PARAM2;
    static const Xbyak::Reg64 ABI_PARAM3;
    static const Xbyak::Reg64 ABI_PARAM4;
    static const std::array<Xbyak::Reg64, ABI_PARAM_COUNT> ABI_PARAMS;
#else
    static const Xbyak::Reg64 ABI_RETURN;
    static const Xbyak::Reg64 ABI_RETURN2;
    static const Xbyak::Reg64 ABI_PARAM1;
    static const Xbyak::Reg64 ABI_PARAM2;
    static const Xbyak::Reg64 ABI_PARAM3;
    static const Xbyak::Reg64 ABI_PARAM4;
    static const Xbyak::Reg64 ABI_PARAM5;
    static const Xbyak::Reg64 ABI_PARAM6;
    static const std::array<Xbyak::Reg64, ABI_PARAM_COUNT> ABI_PARAMS;
#endif

    // BZHI uses only bits 7:0 of R14. The upper bits center a window
    // immediately above the range MOV r32, imm32 already covers. A LEA
    // there saves three bytes over MOVABS and also preserves flags.
    void InitConstantBase() { mov(r14, cb.constant_base); }
    void LoadImmediate64(Xbyak::Reg64 dst, u64 value) {
        const u64 delta = value - cb.constant_base, far_delta = delta - cb.constant_base;
        if (cb.constant_base && delta == u64(s64(s32(delta)))) {
            lea(dst, ptr[r14 + delta]);
        } else if (cb.constant_base && value > 0xFFFFFFFF && far_delta == u64(s64(s32(far_delta)))) {
            lea(dst, ptr[r14 + r14 + far_delta]);  // the window after it, one byte more
        } else {
            mov(dst, value);
        }
    }

    /// Whether LoadImmediate64 takes four bytes. All its other forms have five and more.
    bool HasShortImmediate64(u64 value) const {
        const u64 delta = value - cb.constant_base;
        return cb.constant_base && delta == u64(s64(s8(delta)));
    }

    /// Unbiased JitState base. Field offsets (including JitStateInfo and
    /// ArgCallback) are always relative to the start of the C++ object.
    Xbyak::RegExp State() const { return r15 - cb.state_bias; }

    JitStateInfo GetJitStateInfo() const { return jsi; }

    bool HasHostFeature(HostFeature feature) const {
        return (host_features & feature) == feature;
    }

    /// Set by the entry prelude (the constructor's `rcp`) of a guest whose calls and returns
    /// are host CALLs and RETs (A64): translated code then runs with the return addresses of
    /// the guest's callers on the stack, below the frame of RunCode, and reaches that frame
    /// through R12. Each entry is 16 bytes, so RSP stays aligned for host calls.
    bool returns_on_stack = false;
    /// Even an invalid guest PC can match the bottom key. Give it a real
    /// continuation in the prelude, without another test on every RET.
    Xbyak::Label return_sentinel;
    void PushReturnSentinel() {
        push(u32(-1));
        lea(rcx, ptr[rip + return_sentinel]);
        push(rcx);
    }
    /// The frame of RunCode (the home space, then StackLayout) as translated code addresses it.
    Xbyak::Reg64 Frame() const { return returns_on_stack ? r12 : rsp; }
    /// Where the fifth argument of a host function goes, from RSP: CallFunction lowers RSP
    /// by the home space, so the caller's own home space holds the stack arguments.
    size_t StackArguments() const { return returns_on_stack ? 0 : ABI_SHADOW_SPACE; }

private:
    RunCodeCallbacks cb;
    JitStateInfo jsi;

    bool prelude_complete = false;
    CodePtr code_begin = nullptr;

    bool in_cold_region = false;
    // Offsets from the start of the buffer, the cold region is its second half.
    const size_t cold_start = (maxSize_ / 2) & ~size_t(0xFFFF);
    size_t other_position = cold_start;
#ifdef _WIN32
    size_t committed_size = 0, committed_cold = cold_start;
#endif

    ConstantPool constant_pool;

    size_t HostCallIndex(u64 address);
    std::vector<u64> host_calls;
    std::unordered_map<u64, size_t> host_call_index;
    u64* call_table = nullptr;

    using RunCodeFuncType = HaltReason (*)(void*, CodePtr);
    RunCodeFuncType run_code = nullptr;
    RunCodeFuncType step_code = nullptr;
    static constexpr size_t MXCSR_ALREADY_EXITED = 1 << 0;
    static constexpr size_t FORCE_RETURN = 1 << 1;
    std::array<const void*, 4> return_from_run_code;
    void GenRunCode(std::function<void(BlockOfCode&)> rcp);

    const HostFeature host_features;
};

}  // namespace Dynarmic::Backend::X64
