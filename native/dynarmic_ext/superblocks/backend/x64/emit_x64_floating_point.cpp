/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <type_traits>
#include <utility>

#include <mcl/assert.hpp>
#include <mcl/mp/metavalue/lift_value.hpp>
#include <mcl/mp/typelist/cartesian_product.hpp>
#include <mcl/mp/typelist/get.hpp>
#include <mcl/mp/typelist/lift_sequence.hpp>
#include <mcl/mp/typelist/list.hpp>
#include <mcl/mp/typelist/lower_to_tuple.hpp>
#include <mcl/stdint.hpp>
#include <mcl/type_traits/integer_of_size.hpp>
#include <xbyak/xbyak.h>

#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/constants.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/common/cast_util.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/info.h"
#include "dynarmic/common/fp/ipa_half_lanes.h"
#include "dynarmic/common/fp/op.h"
#include "dynarmic/common/fp/op/FPToFixed.h"
#include "dynarmic/common/fp/process_exception.h"
#include "dynarmic/common/fp/process_nan.h"
#include "dynarmic/common/fp/unpacked.h"
#include "dynarmic/common/fp/rounding_mode.h"
#include "dynarmic/common/lut_from_list.h"
#include "dynarmic/interface/optimization_flags.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;
namespace mp = mcl::mp;

namespace {

const Xbyak::Reg64 INVALID_REG = Xbyak::Reg64(-1);

constexpr u64 f32_negative_zero = 0x80000000u;
constexpr u64 f32_nan = 0x7fc00000u;
constexpr u64 f32_non_sign_mask = 0x7fffffffu;
constexpr u64 f32_smallest_normal = 0x00800000u;

constexpr u64 f64_negative_zero = 0x8000000000000000u;
constexpr u64 f64_nan = 0x7ff8000000000000u;
constexpr u64 f64_non_sign_mask = 0x7fffffffffffffffu;
constexpr u64 f64_smallest_normal = 0x0010000000000000u;

constexpr u64 f64_min_s16 = 0xc0e0000000000000u;      // -32768 as a double
constexpr u64 f64_max_s16 = 0x40dfffc000000000u;      // 32767 as a double
constexpr u64 f64_min_u16 = 0x0000000000000000u;      // 0 as a double
constexpr u64 f64_max_u16 = 0x40efffe000000000u;      // 65535 as a double
constexpr u64 f64_max_s32 = 0x41dfffffffc00000u;      // 2147483647 as a double
constexpr u64 f64_max_u32 = 0x41efffffffe00000u;      // 4294967295 as a double
constexpr u64 f64_max_s64_lim = 0x43e0000000000000u;  // 2^63 as a double (actual maximum unrepresentable)

#define FCODE(NAME)                  \
    [&code](auto... args) {          \
        if constexpr (fsize == 32) { \
            code.NAME##s(args...);   \
        } else {                     \
            code.NAME##d(args...);   \
        }                            \
    }
#define ICODE(NAME)                  \
    [&code](auto... args) {          \
        if constexpr (fsize == 32) { \
            code.NAME##d(args...);   \
        } else {                     \
            code.NAME##q(args...);   \
        }                            \
    }

template<size_t fsize>
void ForceDenormalsToZero(BlockOfCode& code, std::initializer_list<Xbyak::Xmm> to_daz) {
    if (code.HasHostFeature(HostFeature::AVX512_OrthoFloat)) {
        constexpr u32 denormal_to_zero = FixupLUT(
            FpFixup::Norm_Src,
            FpFixup::Norm_Src,
            FpFixup::Norm_Src,
            FpFixup::Norm_Src,
            FpFixup::Norm_Src,
            FpFixup::Norm_Src,
            FpFixup::Norm_Src,
            FpFixup::Norm_Src);

        const Xbyak::Xmm tmp = xmm16;
        FCODE(vmovap)(tmp, code.BConst<fsize>(xword, denormal_to_zero));

        for (const Xbyak::Xmm& xmm : to_daz) {
            FCODE(vfixupimms)(xmm, xmm, tmp, u8(0));
        }
        return;
    }

    for (const Xbyak::Xmm& xmm : to_daz) {
        code.movaps(xmm0, code.Const(xword, fsize == 32 ? f32_non_sign_mask : f64_non_sign_mask));
        code.andps(xmm0, xmm);
        if constexpr (fsize == 32) {
            code.pcmpgtd(xmm0, code.Const(xword, f32_smallest_normal - 1));
        } else if (code.HasHostFeature(HostFeature::SSE42)) {
            code.pcmpgtq(xmm0, code.Const(xword, f64_smallest_normal - 1));
        } else {
            code.pcmpgtd(xmm0, code.Const(xword, f64_smallest_normal - 1));
            code.pshufd(xmm0, xmm0, 0b11100101);
        }
        code.orps(xmm0, code.Const(xword, fsize == 32 ? f32_negative_zero : f64_negative_zero));
        code.andps(xmm, xmm0);
    }
}

template<size_t fsize>
void DenormalsAreZero(BlockOfCode& code, EmitContext& ctx, std::initializer_list<Xbyak::Xmm> to_daz) {
    if (ctx.FPCR().FZ()) {
        ForceDenormalsToZero<fsize>(code, to_daz);
    }
}

template<size_t fsize>
void ZeroIfNaN(BlockOfCode& code, Xbyak::Xmm xmm_value, Xbyak::Xmm xmm_scratch) {
    if (code.HasHostFeature(HostFeature::AVX512_OrthoFloat)) {
        constexpr u32 nan_to_zero = FixupLUT(FpFixup::PosZero,
                                             FpFixup::PosZero);
        FCODE(vfixupimms)(xmm_value, xmm_value, code.Const(ptr, u64(nan_to_zero)), u8(0));
    } else if (code.HasHostFeature(HostFeature::AVX)) {
        FCODE(vcmpords)(xmm_scratch, xmm_value, xmm_value);
        FCODE(vandp)(xmm_value, xmm_value, xmm_scratch);
    } else {
        code.xorps(xmm_scratch, xmm_scratch);
        FCODE(cmpords)(xmm_scratch, xmm_value);  // true mask when ordered (i.e.: when not an NaN)
        code.pand(xmm_value, xmm_scratch);
    }
}

template<size_t fsize>
void ForceToDefaultNaN(BlockOfCode& code, Xbyak::Xmm result) {
    if (code.HasHostFeature(HostFeature::AVX512_OrthoFloat)) {
        const Xbyak::Opmask nan_mask = k1;
        FCODE(vfpclasss)(nan_mask, result, u8(FpClass::QNaN | FpClass::SNaN));
        FCODE(vblendmp)(result | nan_mask, result, code.Const(ptr_b, fsize == 32 ? f32_nan : f64_nan));
    } else if (code.HasHostFeature(HostFeature::AVX)) {
        FCODE(vcmpunords)(xmm0, result, result);
        FCODE(blendvp)(result, code.Const(xword, fsize == 32 ? f32_nan : f64_nan));
    } else {
        Xbyak::Label end;
        FCODE(ucomis)(result, result);
        code.jnp(end);
        code.movaps(result, code.Const(xword, fsize == 32 ? f32_nan : f64_nan));
        code.L(end);
    }
}

template<size_t fsize>
SharedLabel ProcessNaN(BlockOfCode& code, EmitContext& ctx, Xbyak::Xmm a) {
    SharedLabel nan = GenSharedLabel(), end = GenSharedLabel();

    FCODE(ucomis)(a, a);
    code.jp(*nan, code.T_NEAR);

    ctx.deferred_emits.emplace_back([=, &code] {
        code.L(*nan);
        code.orps(a, code.Const(xword, fsize == 32 ? 0x00400000 : 0x0008'0000'0000'0000));
        code.jmp(*end, code.T_NEAR);
    });

    return end;
}

template<size_t fsize>
void PostProcessNaN(BlockOfCode& code, Xbyak::Xmm result, Xbyak::Xmm tmp) {
    code.movaps(tmp, result);
    FCODE(cmpunordp)(tmp, tmp);
    ICODE(psll)(tmp, int(fsize - 1));
    code.xorps(result, tmp);
}

// This is necessary because x86 and ARM differ in they way they return NaNs from floating point operations
//
// ARM behaviour:
// op1         op2          result
// SNaN        SNaN/QNaN    op1
// QNaN        SNaN         op2
// QNaN        QNaN         op1
// SNaN/QNaN   other        op1
// other       SNaN/QNaN    op2
//
// x86 behaviour:
// op1         op2          result
// SNaN/QNaN   SNaN/QNaN    op1
// SNaN/QNaN   other        op1
// other       SNaN/QNaN    op2
//
// With ARM: SNaNs take priority. With x86: it doesn't matter.
//
// From the above we can see what differs between the architectures is
// the case when op1 == QNaN and op2 == SNaN.
//
// We assume that registers op1 and op2 are read-only. This function also trashes xmm0.
// We allow for the case where op1 and result are the same register. We do not read from op1 once result is written to.
template<size_t fsize>
void EmitPostProcessNaNs(BlockOfCode& code, Xbyak::Xmm result, Xbyak::Xmm op1, Xbyak::Xmm op2, Xbyak::Reg64 tmp, Xbyak::Label end) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;
    constexpr FPT exponent_mask = FP::FPInfo<FPT>::exponent_mask;
    constexpr FPT mantissa_msb = FP::FPInfo<FPT>::mantissa_msb;
    constexpr u8 mantissa_msb_bit = static_cast<u8>(FP::FPInfo<FPT>::explicit_mantissa_width - 1);

    // At this point we know that at least one of op1 and op2 is a NaN.
    // Thus in op1 ^ op2 at least one of the two would have all 1 bits in the exponent.
    // Keeping in mind xor is commutative, there are only four cases:
    // SNaN      ^ SNaN/Inf  -> exponent == 0, mantissa_msb == 0
    // QNaN      ^ QNaN      -> exponent == 0, mantissa_msb == 0
    // QNaN      ^ SNaN/Inf  -> exponent == 0, mantissa_msb == 1
    // SNaN/QNaN ^ Otherwise -> exponent != 0, mantissa_msb == ?
    //
    // We're only really interested in op1 == QNaN and op2 == SNaN,
    // so we filter out everything else.
    //
    // We do it this way instead of checking that op1 is QNaN because
    // op1 == QNaN && op2 == QNaN is the most common case. With this method
    // that case would only require one branch.

    if (code.HasHostFeature(HostFeature::AVX)) {
        code.vxorps(xmm0, op1, op2);
    } else {
        code.movaps(xmm0, op1);
        code.xorps(xmm0, op2);
    }

    constexpr size_t shift = fsize == 32 ? 0 : 48;
    if constexpr (fsize == 32) {
        code.movd(tmp.cvt32(), xmm0);
    } else {
        // We do this to avoid requiring 64-bit immediates
        code.pextrw(tmp.cvt32(), xmm0, shift / 16);
    }
    code.and_(tmp.cvt32(), static_cast<u32>((exponent_mask | mantissa_msb) >> shift));
    code.cmp(tmp.cvt32(), static_cast<u32>(mantissa_msb >> shift));
    code.jne(end, code.T_NEAR);

    // If we're here there are four cases left:
    // op1 == SNaN && op2 == QNaN
    // op1 == Inf  && op2 == QNaN
    // op1 == QNaN && op2 == SNaN <<< The problematic case
    // op1 == QNaN && op2 == Inf

    if constexpr (fsize == 32) {
        code.movd(tmp.cvt32(), op2);
        code.shl(tmp.cvt32(), 32 - mantissa_msb_bit);
    } else {
        code.movq(tmp, op2);
        code.shl(tmp, 64 - mantissa_msb_bit);
    }
    // If op2 is a SNaN, CF = 0 and ZF = 0.
    code.jna(end, code.T_NEAR);

    // Silence the SNaN as required by spec.
    if (code.HasHostFeature(HostFeature::AVX)) {
        code.vorps(result, op2, code.Const(xword, mantissa_msb));
    } else {
        code.movaps(result, op2);
        code.orps(result, code.Const(xword, mantissa_msb));
    }
    code.jmp(end, code.T_NEAR);
}

template<size_t fsize, typename Function>
void FPTwoOp(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst, Function fn) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    SharedLabel end = GenSharedLabel();

    Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);

    if (!ctx.FPCR().DN() && !ctx.HasOptimization(OptimizationFlag::Unsafe_InaccurateNaN)) {
        end = ProcessNaN<fsize>(code, ctx, result);
    }
    if constexpr (std::is_member_function_pointer_v<Function>) {
        (code.*fn)(result, result);
    } else {
        fn(result);
    }
    if (ctx.HasOptimization(OptimizationFlag::Unsafe_InaccurateNaN)) {
        // Do nothing
    } else if (ctx.FPCR().DN()) {
        ForceToDefaultNaN<fsize>(code, result);
    } else {
        PostProcessNaN<fsize>(code, result, xmm0);
    }
    code.L(*end);

    ctx.reg_alloc.DefineValue(inst, result);
}

template<size_t fsize, typename Function>
void FPThreeOp(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst, Function fn) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    if (ctx.FPCR().DN() || ctx.HasOptimization(OptimizationFlag::Unsafe_InaccurateNaN)) {
        const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);
        const Xbyak::Xmm operand = ctx.reg_alloc.UseScratchXmm(args[1]);

        if constexpr (std::is_member_function_pointer_v<Function>) {
            (code.*fn)(result, operand);
        } else {
            fn(result, operand);
        }

        if (!ctx.HasOptimization(OptimizationFlag::Unsafe_InaccurateNaN)) {
            ForceToDefaultNaN<fsize>(code, result);
        }

        ctx.reg_alloc.DefineValue(inst, result);
        return;
    }

    const Xbyak::Xmm op1 = ctx.reg_alloc.UseXmm(args[0]);
    const Xbyak::Xmm op2 = ctx.reg_alloc.UseXmm(args[1]);
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();

    SharedLabel end = GenSharedLabel(), nan = GenSharedLabel();

    code.movaps(result, op1);
    if constexpr (std::is_member_function_pointer_v<Function>) {
        (code.*fn)(result, op2);
    } else {
        fn(result, op2);
    }
    FCODE(ucomis)(result, result);
    code.jp(*nan, code.T_NEAR);
    code.L(*end);

    ctx.deferred_emits.emplace_back([=, &code] {
        Xbyak::Label op_are_nans;

        code.L(*nan);
        FCODE(ucomis)(op1, op2);
        code.jp(op_are_nans);
        // Here we must return a positive NaN, because the indefinite value on x86 is a negative NaN!
        code.movaps(result, code.Const(xword, FP::FPInfo<FPT>::DefaultNaN()));
        code.jmp(*end, code.T_NEAR);
        code.L(op_are_nans);
        EmitPostProcessNaNs<fsize>(code, result, op1, op2, tmp, *end);
    });

    ctx.reg_alloc.DefineValue(inst, result);
}

}  // anonymous namespace

template<size_t fsize>
void FPAbs(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;
    constexpr FPT non_sign_mask = FP::FPInfo<FPT>::sign_mask - FPT(1u);

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);
    const Xbyak::Address mask = code.Const(xword, non_sign_mask);

    code.andps(result, mask);

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPAbs16(EmitContext& ctx, IR::Inst* inst) {
    FPAbs<16>(code, ctx, inst);
}

void EmitX64::EmitFPAbs32(EmitContext& ctx, IR::Inst* inst) {
    FPAbs<32>(code, ctx, inst);
}

void EmitX64::EmitFPAbs64(EmitContext& ctx, IR::Inst* inst) {
    FPAbs<64>(code, ctx, inst);
}

template<size_t fsize>
void FPNeg(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;
    constexpr FPT sign_mask = FP::FPInfo<FPT>::sign_mask;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);
    const Xbyak::Address mask = code.Const(xword, u64(sign_mask));

    code.xorps(result, mask);

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPNeg16(EmitContext& ctx, IR::Inst* inst) {
    FPNeg<16>(code, ctx, inst);
}

void EmitX64::EmitFPNeg32(EmitContext& ctx, IR::Inst* inst) {
    FPNeg<32>(code, ctx, inst);
}

void EmitX64::EmitFPNeg64(EmitContext& ctx, IR::Inst* inst) {
    FPNeg<64>(code, ctx, inst);
}

void EmitX64::EmitFPAdd32(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<32>(code, ctx, inst, &Xbyak::CodeGenerator::addss);
}

void EmitX64::EmitFPAdd64(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<64>(code, ctx, inst, &Xbyak::CodeGenerator::addsd);
}

void EmitX64::EmitFPDiv32(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<32>(code, ctx, inst, &Xbyak::CodeGenerator::divss);
}

void EmitX64::EmitFPDiv64(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<64>(code, ctx, inst, &Xbyak::CodeGenerator::divsd);
}

template<size_t fsize, bool is_max>
static void EmitFPMinMax(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);
    const Xbyak::Xmm operand = ctx.reg_alloc.UseScratchXmm(args[1]);
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm();
    const Xbyak::Reg64 gpr_scratch = ctx.reg_alloc.ScratchGpr();

    DenormalsAreZero<fsize>(code, ctx, {result, operand});

    SharedLabel equal = GenSharedLabel(), end = GenSharedLabel();

    FCODE(ucomis)(result, operand);
    code.jz(*equal, code.T_NEAR);
    if constexpr (is_max) {
        FCODE(maxs)(result, operand);
    } else {
        FCODE(mins)(result, operand);
    }
    code.L(*end);

    ctx.deferred_emits.emplace_back([=, &code, &ctx] {
        Xbyak::Label nan;

        code.L(*equal);
        code.jp(nan);
        if constexpr (is_max) {
            code.andps(result, operand);
        } else {
            code.orps(result, operand);
        }
        code.jmp(*end);

        code.L(nan);
        if (ctx.FPCR().DN()) {
            code.movaps(result, code.Const(xword, fsize == 32 ? f32_nan : f64_nan));
            code.jmp(*end);
        } else {
            code.movaps(tmp, result);
            FCODE(adds)(result, operand);
            EmitPostProcessNaNs<fsize>(code, result, tmp, operand, gpr_scratch, *end);
        }
    });

    ctx.reg_alloc.DefineValue(inst, result);
}

template<size_t fsize, bool is_max>
static void EmitFPMinMaxNumeric(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;
    constexpr FPT default_nan = FP::FPInfo<FPT>::DefaultNaN();

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Xmm op1 = ctx.reg_alloc.UseScratchXmm(args[0]);
    const Xbyak::Xmm op2 = ctx.reg_alloc.UseScratchXmm(args[1]);  // Result stored here!

    DenormalsAreZero<fsize>(code, ctx, {op1, op2});

    if (code.HasHostFeature(HostFeature::AVX512_OrthoFloat)) {
        // vrangep{s,d} will already correctly handle comparing
        // signed zeros and propagating NaNs similar to ARM
        constexpr FpRangeSelect range_select = is_max ? FpRangeSelect::Max : FpRangeSelect::Min;
        FCODE(vranges)(op2, op1, op2, FpRangeLUT(range_select, FpRangeSign::Preserve));

        if (ctx.FPCR().DN()) {
            FCODE(vcmps)(k1, op2, op2, Cmp::Unordered_Q);
            FCODE(vmovs)(op2 | k1, code.Const(xword, default_nan));
        }
    } else {
        Xbyak::Reg tmp = ctx.reg_alloc.ScratchGpr();
        tmp.setBit(fsize);

        const auto move_to_tmp = [=, &code](const Xbyak::Xmm& xmm) {
            if constexpr (fsize == 32) {
                code.movd(tmp.cvt32(), xmm);
            } else {
                code.movq(tmp.cvt64(), xmm);
            }
        };

        SharedLabel end = GenSharedLabel(), z = GenSharedLabel();

        FCODE(ucomis)(op1, op2);
        code.jz(*z, code.T_NEAR);
        if constexpr (is_max) {
            FCODE(maxs)(op2, op1);
        } else {
            FCODE(mins)(op2, op1);
        }
        code.L(*end);

        ctx.deferred_emits.emplace_back([=, &code, &ctx] {
            Xbyak::Label nan, op2_is_nan, snan, maybe_both_nan;

            constexpr u8 mantissa_msb_bit = static_cast<u8>(FP::FPInfo<FPT>::explicit_mantissa_width - 1);

            code.L(*z);
            code.jp(nan);
            if constexpr (is_max) {
                code.andps(op2, op1);
            } else {
                code.orps(op2, op1);
            }
            code.jmp(*end);

            // NaN requirements:
            // op1     op2      result
            // SNaN    anything op1
            // !SNaN   SNaN     op2
            // QNaN    !NaN     op2
            // !NaN    QNaN     op1
            // QNaN    QNaN     op1

            code.L(nan);
            FCODE(ucomis)(op1, op1);
            code.jnp(op2_is_nan);

            // op1 is NaN
            move_to_tmp(op1);
            code.bt(tmp, mantissa_msb_bit);
            code.jc(maybe_both_nan);
            if (ctx.FPCR().DN()) {
                code.L(snan);
                code.movaps(op2, code.Const(xword, default_nan));
                code.jmp(*end);
            } else {
                code.movaps(op2, op1);
                code.L(snan);
                code.orps(op2, code.Const(xword, FP::FPInfo<FPT>::mantissa_msb));
                code.jmp(*end);
            }

            code.L(maybe_both_nan);
            FCODE(ucomis)(op2, op2);
            code.jnp(*end, code.T_NEAR);
            if (ctx.FPCR().DN()) {
                code.jmp(snan);
            } else {
                move_to_tmp(op2);
                code.bt(tmp.cvt64(), mantissa_msb_bit);
                code.jnc(snan);
                code.movaps(op2, op1);
                code.jmp(*end);
            }

            // op2 is NaN
            code.L(op2_is_nan);
            move_to_tmp(op2);
            code.bt(tmp, mantissa_msb_bit);
            code.jnc(snan);
            code.movaps(op2, op1);
            code.jmp(*end);
        });
    }

    ctx.reg_alloc.DefineValue(inst, op2);
}

void EmitX64::EmitFPMax32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMax<32, true>(code, ctx, inst);
}

void EmitX64::EmitFPMax64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMax<64, true>(code, ctx, inst);
}

void EmitX64::EmitFPMaxNumeric32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMaxNumeric<32, true>(code, ctx, inst);
}

void EmitX64::EmitFPMaxNumeric64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMaxNumeric<64, true>(code, ctx, inst);
}

void EmitX64::EmitFPMin32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMax<32, false>(code, ctx, inst);
}

void EmitX64::EmitFPMin64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMax<64, false>(code, ctx, inst);
}

void EmitX64::EmitFPMinNumeric32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMaxNumeric<32, false>(code, ctx, inst);
}

void EmitX64::EmitFPMinNumeric64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMinMaxNumeric<64, false>(code, ctx, inst);
}

void EmitX64::EmitFPMul32(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<32>(code, ctx, inst, &Xbyak::CodeGenerator::mulss);
}

void EmitX64::EmitFPMul64(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<64>(code, ctx, inst, &Xbyak::CodeGenerator::mulsd);
}

template<size_t fsize, bool negate_product>
static void EmitFPMulAdd(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;
    const auto fallback_fn = negate_product ? &FP::FPMulSub<FPT> : &FP::FPMulAdd<FPT>;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    if constexpr (fsize != 16) {
        const bool needs_rounding_correction = ctx.FPCR().FZ();
        const bool needs_nan_correction = !ctx.FPCR().DN();

        if (code.HasHostFeature(HostFeature::FMA) && !needs_rounding_correction && !needs_nan_correction) {
            const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm operand3 = ctx.reg_alloc.UseXmm(args[2]);

            if constexpr (negate_product) {
                FCODE(vfnmadd231s)(result, operand2, operand3);
            } else {
                FCODE(vfmadd231s)(result, operand2, operand3);
            }
            if (ctx.FPCR().DN()) {
                ForceToDefaultNaN<fsize>(code, result);
            }

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }

        if (code.HasHostFeature(HostFeature::FMA | HostFeature::AVX)) {
            SharedLabel fallback = GenSharedLabel(), end = GenSharedLabel();

            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm operand3 = ctx.reg_alloc.UseXmm(args[2]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            code.movaps(result, operand1);
            if constexpr (negate_product) {
                FCODE(vfnmadd231s)(result, operand2, operand3);
            } else {
                FCODE(vfmadd231s)(result, operand2, operand3);
            }

            if (needs_rounding_correction && needs_nan_correction) {
                code.vandps(xmm0, result, code.Const(xword, fsize == 32 ? f32_non_sign_mask : f64_non_sign_mask));
                FCODE(ucomis)(xmm0, code.Const(xword, fsize == 32 ? f32_smallest_normal : f64_smallest_normal));
                code.jz(*fallback, code.T_NEAR);
            } else if (needs_rounding_correction) {
                code.vandps(xmm0, result, code.Const(xword, fsize == 32 ? f32_non_sign_mask : f64_non_sign_mask));
                code.vxorps(xmm0, xmm0, code.Const(xword, fsize == 32 ? f32_smallest_normal : f64_smallest_normal));
                code.ptest(xmm0, xmm0);
                code.jz(*fallback, code.T_NEAR);
            } else if (needs_nan_correction) {
                FCODE(ucomis)(result, result);
                code.jp(*fallback, code.T_NEAR);
            } else {
                UNREACHABLE();
            }
            if (ctx.FPCR().DN()) {
                ForceToDefaultNaN<fsize>(code, result);
            }
            code.L(*end);

            ctx.deferred_emits.emplace_back([=, &code, &ctx] {
                code.L(*fallback);

                Xbyak::Label nan;

                if (needs_rounding_correction && needs_nan_correction) {
                    code.jp(nan, code.T_NEAR);
                }

                if (needs_rounding_correction) {
                    // x64 rounds before flushing to zero
                    // AArch64 rounds after flushing to zero
                    // This difference of behaviour is noticable if something would round to a smallest normalized number

                    code.sub(rsp, 8);
                    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                    code.movq(code.ABI_PARAM1, operand1);
                    code.movq(code.ABI_PARAM2, operand2);
                    code.movq(code.ABI_PARAM3, operand3);
                    code.mov(code.ABI_PARAM4.cvt32(), ctx.FPCR().Value());
#ifdef _WIN32
                    code.sub(rsp, 16 + ABI_SHADOW_SPACE);
                    code.lea(rax, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
                    code.mov(qword[rsp + code.StackArguments()], rax);
                    code.CallFunction(fallback_fn);
                    code.add(rsp, 16 + ABI_SHADOW_SPACE);
#else
                    code.lea(code.ABI_PARAM5, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
                    code.CallFunction(fallback_fn);
#endif
                    code.movq(result, code.ABI_RETURN);
                    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                    code.add(rsp, 8);
                    code.jmp(*end);
                }

                if (needs_nan_correction) {
                    code.L(nan);

                    // AArch64 preferentially returns the first SNaN over the first QNaN
                    // For x64 vfmadd231ss, x64 returns the first of {op2, op3, op1} that is a NaN, irregardless of signalling state

                    Xbyak::Label has_nan, indeterminate, op1_snan, op1_done, op2_done, op3_done;

                    code.vmovaps(xmm0, code.Const(xword, FP::FPInfo<FPT>::mantissa_msb));

                    FCODE(ucomis)(operand2, operand3);
                    code.jp(has_nan);
                    FCODE(ucomis)(operand1, operand1);
                    code.jnp(indeterminate);

                    // AArch64 specifically emits a default NaN for the case when the addend is a QNaN and the two other arguments are {inf, zero}
                    code.ptest(operand1, xmm0);
                    code.jz(op1_snan);
                    FCODE(vmuls)(xmm0, operand2, operand3);  // check if {op2, op3} are {inf, zero}/{zero, inf}
                    FCODE(ucomis)(xmm0, xmm0);
                    code.jnp(*end);

                    code.L(indeterminate);
                    code.vmovaps(result, code.Const(xword, FP::FPInfo<FPT>::DefaultNaN()));
                    code.jmp(*end);

                    code.L(has_nan);

                    FCODE(ucomis)(operand1, operand1);
                    code.jnp(op1_done);
                    code.movaps(result, operand1);  // this is done because of NaN behavior of vfmadd231s (priority of op2, op3, op1)
                    code.ptest(operand1, xmm0);
                    code.jnz(op1_done);
                    code.L(op1_snan);
                    code.vorps(result, operand1, xmm0);
                    code.jmp(*end);
                    code.L(op1_done);

                    FCODE(ucomis)(operand2, operand2);
                    code.jnp(op2_done);
                    code.ptest(operand2, xmm0);
                    code.jnz(op2_done);
                    code.vorps(result, operand2, xmm0);
                    if constexpr (negate_product) {
                        code.xorps(result, code.Const(xword, FP::FPInfo<FPT>::sign_mask));
                    }
                    code.jmp(*end);
                    code.L(op2_done);

                    FCODE(ucomis)(operand3, operand3);
                    code.jnp(op3_done);
                    code.ptest(operand3, xmm0);
                    code.jnz(op3_done);
                    code.vorps(result, operand3, xmm0);
                    code.jmp(*end);
                    code.L(op3_done);

                    // at this point, all SNaNs have been handled
                    // if op1 was not a QNaN and op2 is, negate the result
                    if constexpr (negate_product) {
                        FCODE(ucomis)(operand1, operand1);
                        code.jp(*end);
                        FCODE(ucomis)(operand2, operand2);
                        code.jnp(*end);
                        code.xorps(result, code.Const(xword, FP::FPInfo<FPT>::sign_mask));
                    }

                    code.jmp(*end);
                }
            });

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }

        if (ctx.HasOptimization(OptimizationFlag::Unsafe_UnfuseFMA)) {
            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseScratchXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseScratchXmm(args[1]);
            const Xbyak::Xmm operand3 = ctx.reg_alloc.UseXmm(args[2]);

            if constexpr (negate_product) {
                code.xorps(operand2, code.Const(xword, FP::FPInfo<FPT>::sign_mask));
            }
            FCODE(muls)(operand2, operand3);
            FCODE(adds)(operand1, operand2);

            ctx.reg_alloc.DefineValue(inst, operand1);
            return;
        }
    }

    ctx.reg_alloc.HostCall(inst, args[0], args[1], args[2]);
    code.mov(code.ABI_PARAM4.cvt32(), ctx.FPCR().Value());
#ifdef _WIN32
    ctx.reg_alloc.AllocStackSpace(16 + ABI_SHADOW_SPACE);
    code.lea(rax, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.mov(qword[rsp + code.StackArguments()], rax);
    code.CallFunction(fallback_fn);
    ctx.reg_alloc.ReleaseStackSpace(16 + ABI_SHADOW_SPACE);
#else
    code.lea(code.ABI_PARAM5, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(fallback_fn);
#endif
}

void EmitX64::EmitFPMulAdd16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulAdd<16, false>(code, ctx, inst);
}

void EmitX64::EmitFPMulAdd32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulAdd<32, false>(code, ctx, inst);
}

void EmitX64::EmitFPMulAdd64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulAdd<64, false>(code, ctx, inst);
}

void EmitX64::EmitFPMulSub16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulAdd<16, true>(code, ctx, inst);
}

void EmitX64::EmitFPMulSub32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulAdd<32, true>(code, ctx, inst);
}

void EmitX64::EmitFPMulSub64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulAdd<64, true>(code, ctx, inst);
}

template<size_t fsize>
static void EmitFPMulX(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const bool do_default_nan = ctx.FPCR().DN();

    const Xbyak::Xmm op1 = ctx.reg_alloc.UseXmm(args[0]);
    const Xbyak::Xmm op2 = ctx.reg_alloc.UseXmm(args[1]);
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    const Xbyak::Reg64 tmp = do_default_nan ? INVALID_REG : ctx.reg_alloc.ScratchGpr();

    SharedLabel end = GenSharedLabel(), nan = GenSharedLabel();

    if (code.HasHostFeature(HostFeature::AVX)) {
        FCODE(vmuls)(result, op1, op2);
    } else {
        code.movaps(result, op1);
        FCODE(muls)(result, op2);
    }
    FCODE(ucomis)(result, result);
    code.jp(*nan, code.T_NEAR);
    code.L(*end);

    ctx.deferred_emits.emplace_back([=, &code] {
        Xbyak::Label op_are_nans;

        code.L(*nan);
        FCODE(ucomis)(op1, op2);
        code.jp(op_are_nans);
        if (code.HasHostFeature(HostFeature::AVX)) {
            code.vxorps(result, op1, op2);
        } else {
            code.movaps(result, op1);
            code.xorps(result, op2);
        }
        code.andps(result, code.Const(xword, FP::FPInfo<FPT>::sign_mask));
        code.orps(result, code.Const(xword, FP::FPValue<FPT, false, 0, 2>()));
        code.jmp(*end, code.T_NEAR);
        code.L(op_are_nans);
        if (do_default_nan) {
            code.movaps(result, code.Const(xword, FP::FPInfo<FPT>::DefaultNaN()));
            code.jmp(*end, code.T_NEAR);
        } else {
            EmitPostProcessNaNs<fsize>(code, result, op1, op2, tmp, *end);
        }
    });

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPMulX32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulX<32>(code, ctx, inst);
}

void EmitX64::EmitFPMulX64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPMulX<64>(code, ctx, inst);
}

template<size_t fsize>
static void EmitFPRecipEstimate(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;

    if constexpr (fsize != 16) {
        if (ctx.HasOptimization(OptimizationFlag::Unsafe_ReducedErrorFP)) {
            auto args = ctx.reg_alloc.GetArgumentInfo(inst);
            const Xbyak::Xmm operand = ctx.reg_alloc.UseXmm(args[0]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            if (code.HasHostFeature(HostFeature::AVX512_OrthoFloat)) {
                FCODE(vrcp14s)(result, operand, operand);
            } else {
                if constexpr (fsize == 32) {
                    code.rcpss(result, operand);
                } else {
                    code.cvtsd2ss(result, operand);
                    code.rcpss(result, result);
                    code.cvtss2sd(result, result);
                }
            }

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(inst, args[0]);
    code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
    code.lea(code.ABI_PARAM3, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPRecipEstimate<FPT>);
}

void EmitX64::EmitFPRecipEstimate16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipEstimate<16>(code, ctx, inst);
}

void EmitX64::EmitFPRecipEstimate32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipEstimate<32>(code, ctx, inst);
}

void EmitX64::EmitFPRecipEstimate64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipEstimate<64>(code, ctx, inst);
}

template<size_t fsize>
static void EmitFPRecipExponent(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(inst, args[0]);
    code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
    code.lea(code.ABI_PARAM3, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPRecipExponent<FPT>);
}

void EmitX64::EmitFPRecipExponent16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipExponent<16>(code, ctx, inst);
}

void EmitX64::EmitFPRecipExponent32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipExponent<32>(code, ctx, inst);
}

void EmitX64::EmitFPRecipExponent64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipExponent<64>(code, ctx, inst);
}

template<size_t fsize>
static void EmitFPRecipStepFused(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    if constexpr (fsize != 16) {
        if (code.HasHostFeature(HostFeature::FMA) && ctx.HasOptimization(OptimizationFlag::Unsafe_InaccurateNaN)) {
            Xbyak::Label end, fallback;

            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            code.movaps(result, code.Const(xword, FP::FPValue<FPT, false, 0, 2>()));
            FCODE(vfnmadd231s)(result, operand1, operand2);

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }

        if (code.HasHostFeature(HostFeature::FMA)) {
            SharedLabel end = GenSharedLabel(), fallback = GenSharedLabel();

            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            code.movaps(result, code.Const(xword, FP::FPValue<FPT, false, 0, 2>()));
            FCODE(vfnmadd231s)(result, operand1, operand2);
            FCODE(ucomis)(result, result);
            code.jp(*fallback, code.T_NEAR);
            code.L(*end);

            ctx.deferred_emits.emplace_back([=, &code, &ctx] {
                code.L(*fallback);

                code.sub(rsp, 8);
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                code.movq(code.ABI_PARAM1, operand1);
                code.movq(code.ABI_PARAM2, operand2);
                code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
                code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
                code.CallFunction(&FP::FPRecipStepFused<FPT>);
                code.movq(result, code.ABI_RETURN);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                code.add(rsp, 8);

                code.jmp(*end, code.T_NEAR);
            });

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }

        if (ctx.HasOptimization(OptimizationFlag::Unsafe_UnfuseFMA)) {
            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseScratchXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            code.movaps(result, code.Const(xword, FP::FPValue<FPT, false, 0, 2>()));
            FCODE(muls)(operand1, operand2);
            FCODE(subs)(result, operand1);

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }
    }

    ctx.reg_alloc.HostCall(inst, args[0], args[1]);
    code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPRecipStepFused<FPT>);
}

void EmitX64::EmitFPRecipStepFused16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipStepFused<16>(code, ctx, inst);
}

void EmitX64::EmitFPRecipStepFused32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipStepFused<32>(code, ctx, inst);
}

void EmitX64::EmitFPRecipStepFused64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRecipStepFused<64>(code, ctx, inst);
}

// Rounds value to the nearest integer, halves away from zero. Every step is exact, so neither the rounding mode nor the
// exception flags matter; only a signalling NaN raises Invalid. Uses xmm0.
template<size_t fsize>
static void EmitRoundTieAway(BlockOfCode& code, Xbyak::Xmm value, Xbyak::Xmm tmp) {
    static_assert(fsize == 32 || fsize == 64);
    constexpr int truncate = 0b1011;
    const auto constant = [&](u64 f64, u64 f32) { return code.Const(xword, fsize == 64 ? f64 : f32); };

    // tmp: the magnitude, or zero if it has no fraction bits (2^52 or 2^23 and more, infinity, NaN).
    code.movaps(xmm0, value);
    code.andps(xmm0, constant(0x7FFF'FFFF'FFFF'FFFF, 0x7FFF'FFFF));
    code.movdqa(tmp, xmm0);
    if constexpr (fsize == 64) {
        code.pcmpgtq(tmp, constant(0x4330'0000'0000'0000, 0));
    } else {
        code.pcmpgtd(tmp, constant(0, 0x4B00'0000));
    }
    code.pandn(tmp, xmm0);

    // tmp: one with the sign of value if the fraction is a half or more, else zero with that sign.
    FCODE(rounds)(xmm0, tmp, truncate);
    FCODE(subs)(tmp, xmm0);
    FCODE(cmpnlts)(tmp, constant(0x3FE0'0000'0000'0000, 0x3F00'0000));
    code.andps(tmp, constant(0x3FF0'0000'0000'0000, 0x3F80'0000));
    code.movaps(xmm0, value);
    code.andps(xmm0, constant(0x8000'0000'0000'0000, 0x8000'0000));
    code.orps(tmp, xmm0);

    FCODE(rounds)(value, value, truncate);
    FCODE(adds)(value, tmp);
}

static void EmitFPRound(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst, size_t fsize) {
    const auto rounding_mode = static_cast<FP::RoundingMode>(inst->GetArg(1).GetU8());
    const bool exact = inst->GetArg(2).GetU1();
    const auto round_imm = ConvertRoundingModeToX64Immediate(rounding_mode);

    if (fsize != 16 && !exact && rounding_mode == FP::RoundingMode::ToNearest_TieAwayFromZero && code.HasHostFeature(HostFeature::SSE42)) {
        const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm();
        if (fsize == 64) {
            FPTwoOp<64>(code, ctx, inst, [&](Xbyak::Xmm result) {
                EmitRoundTieAway<64>(code, result, tmp);
            });
        } else {
            FPTwoOp<32>(code, ctx, inst, [&](Xbyak::Xmm result) {
                EmitRoundTieAway<32>(code, result, tmp);
            });
        }

        return;
    }

    if (fsize != 16 && code.HasHostFeature(HostFeature::SSE41) && round_imm) {
        // Bit 3: no precision exception. Arm FPRoundInt reports Inexact only if exact (FRINTX).
        const int imm = *round_imm | (exact ? 0 : 0b1000);
        if (fsize == 64) {
            FPTwoOp<64>(code, ctx, inst, [&](Xbyak::Xmm result) {
                code.roundsd(result, result, imm);
            });
        } else {
            FPTwoOp<32>(code, ctx, inst, [&](Xbyak::Xmm result) {
                code.roundss(result, result, imm);
            });
        }

        return;
    }

    using fsize_list = mp::list<mp::lift_value<size_t(16)>,
                                mp::lift_value<size_t(32)>,
                                mp::lift_value<size_t(64)>>;
    using rounding_list = mp::list<
        mp::lift_value<FP::RoundingMode::ToNearest_TieEven>,
        mp::lift_value<FP::RoundingMode::TowardsPlusInfinity>,
        mp::lift_value<FP::RoundingMode::TowardsMinusInfinity>,
        mp::lift_value<FP::RoundingMode::TowardsZero>,
        mp::lift_value<FP::RoundingMode::ToNearest_TieAwayFromZero>>;
    using exact_list = mp::list<std::true_type, std::false_type>;

    static const auto lut = Common::GenerateLookupTableFromList(
        []<typename I>(I) {
            return std::pair{
                mp::lower_to_tuple_v<I>,
                Common::FptrCast(
                    [](u64 input, FP::FPSR& fpsr, FP::FPCR fpcr) {
                        constexpr size_t fsize = mp::get<0, I>::value;
                        constexpr FP::RoundingMode rounding_mode = mp::get<1, I>::value;
                        constexpr bool exact = mp::get<2, I>::value;
                        using InputSize = mcl::unsigned_integer_of_size<fsize>;

                        return FP::FPRoundInt<InputSize>(static_cast<InputSize>(input), fpcr, rounding_mode, exact, fpsr);
                    })};
        },
        mp::cartesian_product<fsize_list, rounding_list, exact_list>{});

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(inst, args[0]);
    code.lea(code.ABI_PARAM2, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
    code.CallFunction(lut.at(std::make_tuple(fsize, rounding_mode, exact)));
}

void EmitX64::EmitFPRoundInt16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRound(code, ctx, inst, 16);
}

void EmitX64::EmitFPRoundInt32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRound(code, ctx, inst, 32);
}

void EmitX64::EmitFPRoundInt64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRound(code, ctx, inst, 64);
}

template<size_t fsize>
static void EmitFPRSqrtEstimate(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;

    if constexpr (fsize != 16) {
        if (ctx.HasOptimization(OptimizationFlag::Unsafe_ReducedErrorFP)) {
            auto args = ctx.reg_alloc.GetArgumentInfo(inst);
            const Xbyak::Xmm operand = ctx.reg_alloc.UseXmm(args[0]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            if (code.HasHostFeature(HostFeature::AVX512_OrthoFloat)) {
                FCODE(vrsqrt14s)(result, operand, operand);
            } else {
                if constexpr (fsize == 32) {
                    code.rsqrtss(result, operand);
                } else {
                    code.cvtsd2ss(result, operand);
                    code.rsqrtss(result, result);
                    code.cvtss2sd(result, result);
                }
            }

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }

        auto args = ctx.reg_alloc.GetArgumentInfo(inst);

        const Xbyak::Xmm operand = ctx.reg_alloc.UseXmm(args[0]);
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
        const Xbyak::Xmm value = ctx.reg_alloc.ScratchXmm();
        [[maybe_unused]] const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();

        SharedLabel bad_values = GenSharedLabel(), end = GenSharedLabel();

        code.movaps(value, operand);

        code.movaps(xmm0, code.Const(xword, fsize == 32 ? 0xFFFF8000 : 0xFFFF'F000'0000'0000));
        code.pand(value, xmm0);
        code.por(value, code.Const(xword, fsize == 32 ? 0x00008000 : 0x0000'1000'0000'0000));

        // Detect NaNs, negatives, zeros, denormals and infinities
        FCODE(ucomis)(value, code.Const(xword, FPT(1) << FP::FPInfo<FPT>::explicit_mantissa_width));
        code.jna(*bad_values, code.T_NEAR);

        FCODE(sqrts)(value, value);
        ICODE(mov)(result, code.Const(xword, FP::FPValue<FPT, false, 0, 1>()));
        FCODE(divs)(result, value);

        ICODE(padd)(result, code.Const(xword, fsize == 32 ? 0x00004000 : 0x0000'0800'0000'0000));
        code.pand(result, xmm0);

        code.L(*end);

        ctx.deferred_emits.emplace_back([=, &code, &ctx] {
            Xbyak::Label fallback, default_nan;
            bool needs_fallback = false;

            code.L(*bad_values);
            if constexpr (fsize == 32) {
                code.movd(tmp, operand);

                if (!ctx.FPCR().FZ()) {
                    if (ctx.FPCR().DN()) {
                        // a > 0x80000000
                        code.cmp(tmp, 0x80000000);
                        code.ja(default_nan, code.T_NEAR);
                    }

                    // a > 0 && a < 0x00800000;
                    code.sub(tmp, 1);
                    code.cmp(tmp, 0x007FFFFF);
                    code.jb(fallback);
                    needs_fallback = true;
                }

                code.rsqrtss(result, operand);

                if (ctx.FPCR().DN()) {
                    code.ucomiss(result, result);
                    code.jnp(*end, code.T_NEAR);
                } else {
                    // FZ ? (a >= 0x80800000 && a <= 0xFF800000) : (a >= 0x80000001 && a <= 0xFF800000)
                    // !FZ path takes into account the subtraction by one from the earlier block
                    code.add(tmp, ctx.FPCR().FZ() ? 0x7F800000 : 0x80000000);
                    code.cmp(tmp, ctx.FPCR().FZ() ? 0x7F000001 : 0x7F800000);
                    code.jnb(*end, code.T_NEAR);
                }

                code.L(default_nan);
                code.movd(result, code.Const(xword, 0x7FC00000));
                code.jmp(*end, code.T_NEAR);
            } else {
                Xbyak::Label nan, zero;

                code.movaps(value, operand);
                DenormalsAreZero<fsize>(code, ctx, {value});
                code.pxor(result, result);

                code.ucomisd(value, result);
                if (ctx.FPCR().DN()) {
                    code.jc(default_nan);
                    code.je(zero);
                } else {
                    code.jp(nan);
                    code.je(zero);
                    code.jc(default_nan);
                }

                if (!ctx.FPCR().FZ()) {
                    needs_fallback = true;
                    code.jmp(fallback);
                } else {
                    // result = 0
                    code.jmp(*end, code.T_NEAR);
                }

                code.L(zero);
                if (code.HasHostFeature(HostFeature::AVX)) {
                    code.vpor(result, value, code.Const(xword, 0x7FF0'0000'0000'0000));
                } else {
                    code.movaps(result, value);
                    code.por(result, code.Const(xword, 0x7FF0'0000'0000'0000));
                }
                code.jmp(*end, code.T_NEAR);

                code.L(nan);
                if (!ctx.FPCR().DN()) {
                    if (code.HasHostFeature(HostFeature::AVX)) {
                        code.vpor(result, operand, code.Const(xword, 0x0008'0000'0000'0000));
                    } else {
                        code.movaps(result, operand);
                        code.por(result, code.Const(xword, 0x0008'0000'0000'0000));
                    }
                    code.jmp(*end, code.T_NEAR);
                }

                code.L(default_nan);
                code.movq(result, code.Const(xword, 0x7FF8'0000'0000'0000));
                code.jmp(*end, code.T_NEAR);
            }

            code.L(fallback);
            if (needs_fallback) {
                code.sub(rsp, 8);
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                code.movq(code.ABI_PARAM1, operand);
                code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
                code.lea(code.ABI_PARAM3, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
                code.CallFunction(&FP::FPRSqrtEstimate<FPT>);
                code.movq(result, rax);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                code.add(rsp, 8);
                code.jmp(*end, code.T_NEAR);
            }
        });

        ctx.reg_alloc.DefineValue(inst, result);
    } else {
        auto args = ctx.reg_alloc.GetArgumentInfo(inst);
        ctx.reg_alloc.HostCall(inst, args[0]);
        code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
        code.lea(code.ABI_PARAM3, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
        code.CallFunction(&FP::FPRSqrtEstimate<FPT>);
    }
}

void EmitX64::EmitFPRSqrtEstimate16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRSqrtEstimate<16>(code, ctx, inst);
}

void EmitX64::EmitFPRSqrtEstimate32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRSqrtEstimate<32>(code, ctx, inst);
}

void EmitX64::EmitFPRSqrtEstimate64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRSqrtEstimate<64>(code, ctx, inst);
}

template<size_t fsize>
static void EmitFPRSqrtStepFused(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    using FPT = mcl::unsigned_integer_of_size<fsize>;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    if constexpr (fsize != 16) {
        if (code.HasHostFeature(HostFeature::FMA | HostFeature::AVX) && ctx.HasOptimization(OptimizationFlag::Unsafe_InaccurateNaN)) {
            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            code.vmovaps(result, code.Const(xword, FP::FPValue<FPT, false, 0, 3>()));
            FCODE(vfnmadd231s)(result, operand1, operand2);
            FCODE(vmuls)(result, result, code.Const(xword, FP::FPValue<FPT, false, -1, 1>()));

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }

        if (code.HasHostFeature(HostFeature::FMA | HostFeature::AVX)) {
            SharedLabel end = GenSharedLabel(), fallback = GenSharedLabel();

            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            code.vmovaps(result, code.Const(xword, FP::FPValue<FPT, false, 0, 3>()));
            FCODE(vfnmadd231s)(result, operand1, operand2);

            // Detect if the intermediate result is infinity or NaN or nearly an infinity.
            // Why do we need to care about infinities? This is because x86 doesn't allow us
            // to fuse the divide-by-two with the rest of the FMA operation. Therefore the
            // intermediate value may overflow and we would like to handle this case.
            const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
            code.vpextrw(tmp, result, fsize == 32 ? 1 : 3);
            code.and_(tmp.cvt16(), fsize == 32 ? 0x7f80 : 0x7ff0);
            code.cmp(tmp.cvt16(), fsize == 32 ? 0x7f00 : 0x7fe0);
            ctx.reg_alloc.Release(tmp);

            code.jae(*fallback, code.T_NEAR);

            FCODE(vmuls)(result, result, code.Const(xword, FP::FPValue<FPT, false, -1, 1>()));
            code.L(*end);

            ctx.deferred_emits.emplace_back([=, &code, &ctx] {
                code.L(*fallback);

                code.sub(rsp, 8);
                ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                code.movq(code.ABI_PARAM1, operand1);
                code.movq(code.ABI_PARAM2, operand2);
                code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
                code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
                code.CallFunction(&FP::FPRSqrtStepFused<FPT>);
                code.movq(result, code.ABI_RETURN);
                ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
                code.add(rsp, 8);

                code.jmp(*end, code.T_NEAR);
            });

            ctx.reg_alloc.DefineValue(inst, result);
            return;
        }

        if (ctx.HasOptimization(OptimizationFlag::Unsafe_UnfuseFMA)) {
            const Xbyak::Xmm operand1 = ctx.reg_alloc.UseScratchXmm(args[0]);
            const Xbyak::Xmm operand2 = ctx.reg_alloc.UseXmm(args[1]);
            const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();

            code.movaps(result, code.Const(xword, FP::FPValue<FPT, false, 0, 3>()));
            FCODE(muls)(operand1, operand2);
            FCODE(subs)(result, operand1);
            FCODE(muls)(result, code.Const(xword, FP::FPValue<FPT, false, -1, 1>()));

            ctx.reg_alloc.DefineValue(inst, operand1);
            return;
        }
    }

    ctx.reg_alloc.HostCall(inst, args[0], args[1]);
    code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPRSqrtStepFused<FPT>);
}

void EmitX64::EmitFPRSqrtStepFused16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRSqrtStepFused<16>(code, ctx, inst);
}

void EmitX64::EmitFPRSqrtStepFused32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRSqrtStepFused<32>(code, ctx, inst);
}

void EmitX64::EmitFPRSqrtStepFused64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPRSqrtStepFused<64>(code, ctx, inst);
}

void EmitX64::EmitFPSqrt32(EmitContext& ctx, IR::Inst* inst) {
    FPTwoOp<32>(code, ctx, inst, &Xbyak::CodeGenerator::sqrtss);
}

void EmitX64::EmitFPSqrt64(EmitContext& ctx, IR::Inst* inst) {
    FPTwoOp<64>(code, ctx, inst, &Xbyak::CodeGenerator::sqrtsd);
}

void EmitX64::EmitFPSub32(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<32>(code, ctx, inst, &Xbyak::CodeGenerator::subss);
}

void EmitX64::EmitFPSub64(EmitContext& ctx, IR::Inst* inst) {
    FPThreeOp<64>(code, ctx, inst, &Xbyak::CodeGenerator::subsd);
}

static Xbyak::Reg64 SetFpscrNzcvFromFlags(BlockOfCode& code, EmitContext& ctx) {
    ctx.reg_alloc.ScratchGpr(HostLoc::RCX);  // shifting requires use of cl
    const Xbyak::Reg64 nzcv = ctx.reg_alloc.ScratchGpr();

    //               x64 flags    ARM flags
    //               ZF  PF  CF     NZCV
    // Unordered      1   1   1     0011
    // Greater than   0   0   0     0010
    // Less than      0   0   1     1000
    // Equal          1   0   0     0110
    //
    // Thus we can take use ZF:CF as an index into an array like so:
    //  x64      ARM      ARM as x64
    // ZF:CF     NZCV     NZ-----C-------V
    //   0       0010     0000000100000000 = 0x0100
    //   1       1000     1000000000000000 = 0x8000
    //   2       0110     0100000100000000 = 0x4100
    //   3       0011     0000000100000001 = 0x0101

    code.mov(nzcv, 0x0101'4100'8000'0100);
    code.sete(cl);
    code.rcl(cl, 5);  // cl = ZF:CF:0000
    code.shr(nzcv, cl);

    return nzcv;
}

void EmitX64::EmitFPCompare32(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Xmm reg_a = ctx.reg_alloc.UseXmm(args[0]);
    const Xbyak::Xmm reg_b = ctx.reg_alloc.UseXmm(args[1]);
    const bool exc_on_qnan = args[2].GetImmediateU1();

    if (exc_on_qnan) {
        code.comiss(reg_a, reg_b);
    } else {
        code.ucomiss(reg_a, reg_b);
    }

    const Xbyak::Reg64 nzcv = SetFpscrNzcvFromFlags(code, ctx);
    ctx.reg_alloc.DefineValue(inst, nzcv);
}

void EmitX64::EmitFPCompare64(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Xmm reg_a = ctx.reg_alloc.UseXmm(args[0]);
    const Xbyak::Xmm reg_b = ctx.reg_alloc.UseXmm(args[1]);
    const bool exc_on_qnan = args[2].GetImmediateU1();

    if (exc_on_qnan) {
        code.comisd(reg_a, reg_b);
    } else {
        code.ucomisd(reg_a, reg_b);
    }

    const Xbyak::Reg64 nzcv = SetFpscrNzcvFromFlags(code, ctx);
    ctx.reg_alloc.DefineValue(inst, nzcv);
}

void EmitX64::EmitFPHalfToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto rounding_mode = static_cast<FP::RoundingMode>(args[1].GetImmediateU8());

    if (code.HasHostFeature(HostFeature::F16C) && !ctx.FPCR().AHP() && !ctx.FPCR().FZ16()) {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
        const Xbyak::Xmm value = ctx.reg_alloc.UseXmm(args[0]);

        // Double-conversion here is acceptable as this is expanding precision.
        code.vcvtph2ps(result, value);
        code.vcvtps2pd(result, result);
        if (ctx.FPCR().DN()) {
            ForceToDefaultNaN<64>(code, result);
        }

        ctx.reg_alloc.DefineValue(inst, result);
        return;
    }

    ctx.reg_alloc.HostCall(inst, args[0]);
    code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
    code.mov(code.ABI_PARAM3.cvt32(), static_cast<u32>(rounding_mode));
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPConvert<u64, u16>);
}

void EmitX64::EmitFPHalfToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto rounding_mode = static_cast<FP::RoundingMode>(args[1].GetImmediateU8());

    if (code.HasHostFeature(HostFeature::F16C) && !ctx.FPCR().AHP() && !ctx.FPCR().FZ16()) {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
        const Xbyak::Xmm value = ctx.reg_alloc.UseXmm(args[0]);

        code.vcvtph2ps(result, value);
        if (ctx.FPCR().DN()) {
            ForceToDefaultNaN<32>(code, result);
        }

        ctx.reg_alloc.DefineValue(inst, result);
        return;
    }

    ctx.reg_alloc.HostCall(inst, args[0]);
    code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
    code.mov(code.ABI_PARAM3.cvt32(), static_cast<u32>(rounding_mode));
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPConvert<u32, u16>);
}

void EmitX64::EmitFPSingleToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto rounding_mode = static_cast<FP::RoundingMode>(args[1].GetImmediateU8());

    // We special-case the non-IEEE-defined ToOdd rounding mode.
    if (rounding_mode == ctx.FPCR().RMode() && rounding_mode != FP::RoundingMode::ToOdd) {
        const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);

        code.cvtss2sd(result, result);
        if (ctx.FPCR().DN()) {
            ForceToDefaultNaN<64>(code, result);
        }
        ctx.reg_alloc.DefineValue(inst, result);
    } else {
        ctx.reg_alloc.HostCall(inst, args[0]);
        code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
        code.mov(code.ABI_PARAM3.cvt32(), static_cast<u32>(rounding_mode));
        code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
        code.CallFunction(&FP::FPConvert<u64, u32>);
    }
}

void EmitX64::EmitFPSingleToHalf(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto rounding_mode = static_cast<FP::RoundingMode>(args[1].GetImmediateU8());
    const auto round_imm = ConvertRoundingModeToX64Immediate(rounding_mode);

    if (code.HasHostFeature(HostFeature::F16C) && !ctx.FPCR().AHP() && !ctx.FPCR().FZ16()) {
        const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);

        if (ctx.FPCR().DN()) {
            ForceToDefaultNaN<32>(code, result);
        }
        code.vcvtps2ph(result, result, static_cast<u8>(*round_imm));

        ctx.reg_alloc.DefineValue(inst, result);
        return;
    }

    ctx.reg_alloc.HostCall(inst, args[0]);
    code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
    code.mov(code.ABI_PARAM3.cvt32(), static_cast<u32>(rounding_mode));
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPConvert<u16, u32>);
}

void EmitX64::EmitFPDoubleToHalf(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto rounding_mode = static_cast<FP::RoundingMode>(args[1].GetImmediateU8());

    // NOTE: Do not double-convert here as that is inaccurate.
    //       To be accurate, the first conversion would need to be "round-to-odd", which x64 doesn't support.

    ctx.reg_alloc.HostCall(inst, args[0]);
    code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
    code.mov(code.ABI_PARAM3.cvt32(), static_cast<u32>(rounding_mode));
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&FP::FPConvert<u16, u64>);
}

void EmitX64::EmitFPDoubleToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto rounding_mode = static_cast<FP::RoundingMode>(args[1].GetImmediateU8());

    // We special-case the non-IEEE-defined ToOdd rounding mode.
    if (rounding_mode == ctx.FPCR().RMode() && rounding_mode != FP::RoundingMode::ToOdd) {
        const Xbyak::Xmm result = ctx.reg_alloc.UseScratchXmm(args[0]);

        code.cvtsd2ss(result, result);
        if (ctx.FPCR().DN()) {
            ForceToDefaultNaN<32>(code, result);
        }
        ctx.reg_alloc.DefineValue(inst, result);
    } else {
        ctx.reg_alloc.HostCall(inst, args[0]);
        code.mov(code.ABI_PARAM2.cvt32(), ctx.FPCR().Value());
        code.mov(code.ABI_PARAM3.cvt32(), static_cast<u32>(rounding_mode));
        code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
        code.CallFunction(&FP::FPConvert<u32, u64>);
    }
}

template<size_t fsize, bool unsigned_, size_t isize>
static void EmitFPToFixed(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const size_t fbits = args[1].GetImmediateU8();
    const auto rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());

    if constexpr (fsize != 16) {
        const auto round_imm = ConvertRoundingModeToX64Immediate(rounding_mode);

        if constexpr (isize == 32 || isize == 64) {
            if (fbits == 0 && rounding_mode == FP::RoundingMode::ToNearest_TieAwayFromZero && code.HasHostFeature(HostFeature::SSE42)) {
                // Arm FPToFixed: Invalid alone for a NaN or a result out of range, else Inexact if there was a fraction.
                const Xbyak::Xmm src = ctx.reg_alloc.UseScratchXmm(args[0]);
                const Xbyak::Xmm rounded = ctx.reg_alloc.ScratchXmm();
                const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm();
                const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr().cvt64();
                SharedLabel out_of_range = GenSharedLabel(), upper_half = GenSharedLabel(), end = GenSharedLabel();

                constexpr u64 two_to_31 = 0x41E0'0000'0000'0000, two_to_32 = 0x41F0'0000'0000'0000;
                constexpr u64 two_to_63 = 0x43E0'0000'0000'0000, two_to_64 = 0x43F0'0000'0000'0000;
                constexpr u64 limit = isize == 32 ? (unsigned_ ? two_to_32 : two_to_31) : (unsigned_ ? two_to_64 : two_to_63);
                constexpr u64 lowest = unsigned_ ? 0 : limit | 0x8000'0000'0000'0000;

                if constexpr (fsize == 32) {
                    code.cvtss2sd(src, src);
                }
                code.movaps(rounded, src);
                EmitRoundTieAway<64>(code, rounded, tmp);

                code.comisd(rounded, code.Const(xword, lowest));
                code.jb(*out_of_range, code.T_NEAR);  // or a NaN
                code.comisd(rounded, code.Const(xword, limit));
                code.jae(*out_of_range, code.T_NEAR);
                code.roundsd(xmm0, src, 0b0011);  // for its precision exception
                if constexpr (isize == 64 && unsigned_) {
                    code.comisd(rounded, code.Const(xword, two_to_63));
                    code.jae(*upper_half, code.T_NEAR);
                    code.cvttsd2si(result, rounded);
                } else if constexpr (isize == 64 || unsigned_) {
                    code.cvttsd2si(result, rounded);
                } else {
                    code.cvttsd2si(result.cvt32(), rounded);
                }
                code.L(*end);

                ctx.deferred_emits.emplace_back([=, &code] {
                    if constexpr (isize == 64 && unsigned_) {
                        code.L(*upper_half);
                        code.subsd(rounded, code.Const(xword, two_to_63));
                        code.cvttsd2si(result, rounded);
                        code.btc(result, 63);
                        code.jmp(*end, code.T_NEAR);
                    }
                    code.L(*out_of_range);
                    code.or_(code.dword[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc], 1);  // IOC
                    code.xor_(result.cvt32(), result.cvt32());
                    code.ucomisd(src, src);
                    code.jp(*end, code.T_NEAR);
                    code.mov(result, unsigned_ ? (isize == 32 ? 0xFFFF'FFFF : 0xFFFF'FFFF'FFFF'FFFF) : (isize == 32 ? 0x7FFF'FFFF : 0x7FFF'FFFF'FFFF'FFFF));
                    code.xorps(xmm0, xmm0);
                    code.comisd(src, xmm0);
                    code.ja(*end, code.T_NEAR);
                    code.mov(result, unsigned_ ? 0 : (isize == 32 ? 0x8000'0000 : 0x8000'0000'0000'0000));
                    code.jmp(*end, code.T_NEAR);
                });

                ctx.reg_alloc.DefineValue(inst, result);
                return;
            }
        }

        // cvttsd2si truncates during operation so rounding (and thus SSE4.1) not required
        const bool truncating = rounding_mode == FP::RoundingMode::TowardsZero;

        if (round_imm && (truncating || code.HasHostFeature(HostFeature::SSE41))) {
            const Xbyak::Xmm src = ctx.reg_alloc.UseScratchXmm(args[0]);
            const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr().cvt64();

            if constexpr (fsize == 64) {
                if (fbits != 0) {
                    const u64 scale_factor = static_cast<u64>((fbits + 1023) << 52);
                    code.mulsd(src, code.Const(xword, scale_factor));
                }

                if (!truncating) {
                    code.roundsd(src, src, *round_imm);
                }
            } else {
                if (fbits != 0) {
                    const u32 scale_factor = static_cast<u32>((fbits + 127) << 23);
                    code.mulss(src, code.Const(xword, scale_factor));
                }

                if (!truncating) {
                    code.roundss(src, src, *round_imm);
                }

                code.cvtss2sd(src, src);
            }

            if constexpr (isize == 64) {
                const Xbyak::Xmm scratch = ctx.reg_alloc.ScratchXmm();

                if (!unsigned_) {
                    SharedLabel saturate_max = GenSharedLabel(), end = GenSharedLabel();

                    ZeroIfNaN<64>(code, src, scratch);

                    code.movsd(scratch, code.Const(xword, f64_max_s64_lim));
                    code.comisd(scratch, src);
                    code.jna(*saturate_max, code.T_NEAR);
                    code.cvttsd2si(result, src);  // 64 bit gpr
                    code.L(*end);

                    ctx.deferred_emits.emplace_back([=, &code] {
                        code.L(*saturate_max);
                        code.mov(result, 0x7FFF'FFFF'FFFF'FFFF);
                        code.jmp(*end, code.T_NEAR);
                    });
                } else {
                    Xbyak::Label below_max;

                    const Xbyak::Reg64 result2 = ctx.reg_alloc.ScratchGpr().cvt64();

                    code.pxor(xmm0, xmm0);

                    code.movaps(scratch, src);
                    code.subsd(scratch, code.Const(xword, f64_max_s64_lim));

                    // these both result in zero if src/scratch are NaN
                    code.maxsd(src, xmm0);
                    code.maxsd(scratch, xmm0);

                    code.cvttsd2si(result, src);
                    code.cvttsd2si(result2, scratch);
                    code.or_(result, result2);

                    // when src < 2^63, result2 == 0, and result contains the final result
                    // when src >= 2^63, result contains 0x800.... and result2 contains the non-MSB bits
                    // MSB if result2 is 1 when src >= 2^64

                    code.sar(result2, 63);
                    code.or_(result, result2);
                }
            } else if constexpr (isize == 32) {
                if (!unsigned_) {
                    const Xbyak::Xmm scratch = ctx.reg_alloc.ScratchXmm();

                    ZeroIfNaN<64>(code, src, scratch);
                    code.minsd(src, code.Const(xword, f64_max_s32));
                    // maxsd not required as cvttsd2si results in 0x8000'0000 when out of range
                    code.cvttsd2si(result.cvt32(), src);  // 32 bit gpr
                } else {
                    code.pxor(xmm0, xmm0);
                    code.maxsd(src, xmm0);  // results in a zero if src is NaN
                    code.minsd(src, code.Const(xword, f64_max_u32));
                    code.cvttsd2si(result, src);  // 64 bit gpr
                }
            } else {
                const Xbyak::Xmm scratch = ctx.reg_alloc.ScratchXmm();

                ZeroIfNaN<64>(code, src, scratch);
                code.maxsd(src, code.Const(xword, unsigned_ ? f64_min_u16 : f64_min_s16));
                code.minsd(src, code.Const(xword, unsigned_ ? f64_max_u16 : f64_max_s16));
                code.cvttsd2si(result, src);  // 64 bit gpr
            }

            ctx.reg_alloc.DefineValue(inst, result);

            return;
        }
    }

    using fbits_list = mp::lift_sequence<std::make_index_sequence<isize + 1>>;
    using rounding_list = mp::list<
        mp::lift_value<FP::RoundingMode::ToNearest_TieEven>,
        mp::lift_value<FP::RoundingMode::TowardsPlusInfinity>,
        mp::lift_value<FP::RoundingMode::TowardsMinusInfinity>,
        mp::lift_value<FP::RoundingMode::TowardsZero>,
        mp::lift_value<FP::RoundingMode::ToNearest_TieAwayFromZero>>;

    static const auto lut = Common::GenerateLookupTableFromList(
        []<typename I>(I) {
            return std::pair{
                mp::lower_to_tuple_v<I>,
                Common::FptrCast(
                    [](u64 input, FP::FPSR& fpsr, FP::FPCR fpcr) {
                        constexpr size_t fbits = mp::get<0, I>::value;
                        constexpr FP::RoundingMode rounding_mode = mp::get<1, I>::value;
                        using FPT = mcl::unsigned_integer_of_size<fsize>;

                        return FP::FPToFixed<FPT>(isize, static_cast<FPT>(input), fbits, unsigned_, fpcr, rounding_mode, fpsr);
                    })};
        },
        mp::cartesian_product<fbits_list, rounding_list>{});

    ctx.reg_alloc.HostCall(inst, args[0]);
    code.lea(code.ABI_PARAM2, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
    code.CallFunction(lut.at(std::make_tuple(fbits, rounding_mode)));
}

// ipa-runner: FJCVTZS (ARMv8.3 FEAT_JSCVT). Arm ARM pseudocode FPToFixedJS
// with M=64, N=32: truncate toward zero whatever FPCR.RMode says, keep the
// low 32 bits of the integer (JavaScript ToInt32), report exactness in Z.
// arm64e code may use the instruction without querying hw.optional, as
// JavaScriptCore does under CPU(ARM64E). Returns word | Z << 32.
static u64 IpaFPDoubleToJSInt32(u64 op, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const bool sign = (op >> 63) != 0;
    const u32 exponent = static_cast<u32>(op >> 52) & 0x7ff;
    const u64 fraction = op & ((u64{1} << 52) - 1);
    if (exponent == 0x7ff) {
        // NaN: FPUnpack gives value 0, Invalid Operation, Z clear.
        // Infinity: the integer is out of range (Invalid Operation) and the
        // pseudocode forces the result to zero.
        FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        return 0;
    }
    if (exponent == 0) {
        if (fraction == 0)  // +0 sets Z; -0 converts to 0 with Z clear.
            return sign ? 0 : u64{1} << 32;
        // Subnormal. With FPCR.FZ FPUnpack flushes it to zero and raises
        // Input Denormal; the "value == 0 but op<51:0> != 0" and "sign == 1"
        // tests both clear Z. Without FZ the value lies strictly between -1
        // and 1, truncates to 0 and is Inexact.
        FP::FPProcessException(fpcr.FZ() ? FP::FPExc::InputDenorm : FP::FPExc::Inexact, fpcr, fpsr);
        return 0;
    }
    const u64 mantissa = fraction | (u64{1} << 52);
    const int shift = static_cast<int>(exponent) - 1075;  // value = mantissa * 2^shift
    u64 magnitude;      // |truncated integer|, exact while it fits 64 bits
    bool fractional;
    bool out_of_range;
    if (shift >= 0) {
        // mantissa >= 2^52, so every integral value here exceeds int32.
        magnitude = shift < 64 ? mantissa << shift : 0;  // only bits 31:0 are used
        fractional = false;
        out_of_range = true;
    } else {
        const int right = -shift;
        magnitude = right < 64 ? mantissa >> right : 0;
        fractional = right < 64 ? (mantissa & ((u64{1} << right) - 1)) != 0 : true;
        out_of_range = magnitude > (sign ? u64{0x80000000} : u64{0x7fffffff});
    }
    // RoundDown followed by the increment for a negative inexact value is
    // truncation toward zero; the result is that integer modulo 2^32.
    const u32 low = static_cast<u32>(magnitude);
    const u32 converted = sign ? static_cast<u32>(0u - low) : low;
    bool z = true;
    if (out_of_range) {
        FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        z = false;
    } else if (fractional) {
        FP::FPProcessException(FP::FPExc::Inexact, fpcr, fpsr);
        z = false;
    }
    return converted | (u64{z} << 32);
}

void EmitX64::EmitIpaFPDoubleToJSInt32(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto value = ctx.reg_alloc.UseXmm(args[0]);
    const auto result = ctx.reg_alloc.ScratchGpr();
    const auto tmp = ctx.reg_alloc.ScratchGpr();
    const auto back = ctx.reg_alloc.ScratchXmm();
    const auto slow = GenSharedLabel(), end = GenSharedLabel();
    Xbyak::Label convert;

    // Test the exponent before CVTT: an out-of-range fractional conversion
    // must raise only IOC, and DAZ cannot distinguish -0 from a subnormal.
    code.movq(tmp, value);
    code.test(tmp, tmp);
    code.jnz(convert);
    code.LoadImmediate64(result, u64{1} << 32);  // +0 is exact
    code.jmp(*end, code.T_NEAR);
    code.L(convert);
    code.shl(tmp, 1);
    code.shr(tmp, 53);
    code.sub(tmp.cvt32(), 1);
    code.cmp(tmp.cvt32(), 1023 + 31 - 2);
    code.ja(*slow, code.T_NEAR);

    // |x| < 2^31 and normal: truncation sets MXCSR.PE exactly for IXC.
    // Every int32 converts back exactly, regardless of the rounding mode.
    code.cvttsd2si(result.cvt32(), value);
    code.cvtsi2sd(back, result.cvt32());
    code.ucomisd(back, value);
    code.sete(tmp.cvt8());
    code.movzx(tmp.cvt32(), tmp.cvt8());
    code.shl(tmp, 32);
    code.or_(result, tmp);
    code.L(*end);
    const u32 fpcr = ctx.FPCR().Value();
    ctx.deferred_emits.emplace_back([=, &code = this->code] {
        code.L(*slow);
        code.sub(rsp, 8);
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
        code.movq(code.ABI_PARAM1, value);
        code.mov(code.ABI_PARAM2.cvt32(), fpcr);
        code.lea(code.ABI_PARAM3, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
        code.CallFunction(&IpaFPDoubleToJSInt32);
        code.mov(result, code.ABI_RETURN);
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
        code.add(rsp, 8);
        code.jmp(*end, code.T_NEAR);
    });
    ctx.reg_alloc.DefineValue(inst, result);
}

// ipa-runner: FEAT_FP16 data processing (ARMv8.2), which arm64e code uses
// freely (RenderBox, for one). Arm ARM pseudocode, on the host. FPAdd, FPSub
// and FPMul are FPMulAdd with one exact operand: a + b*1, a + b*(-1) and a*b
// plus the zero that leaves a zero product its sign (-0, or +0 when rounding
// toward minus infinity); FPMulAdd rounds once and processes NaNs in operand
// order, as they do. FPDiv and FPSqrt compute 40 and 20 more bits than a
// half significand has, with a sticky bit, and round with FPRound.
namespace {

enum : u8 {
    kIpaHalfAdd, kIpaHalfSub, kIpaHalfMul, kIpaHalfDiv, kIpaHalfMax, kIpaHalfMin, kIpaHalfMaxNum, kIpaHalfMinNum,
    kIpaHalfMulX, kIpaHalfAbd, kIpaHalfNMul, kIpaHalfSqrt, kIpaHalfCmEq, kIpaHalfCmGe, kIpaHalfCmGt, kIpaHalfAcGe,
    kIpaHalfAcGt,
    // Same-size conversions: 16-bit integer to half, half to 16-bit integer
    // rounding to nearest even, plus, minus, zero, nearest away.
    kIpaHalfFromS16, kIpaHalfFromU16,
    kIpaHalfToS16N, kIpaHalfToS16P, kIpaHalfToS16M, kIpaHalfToS16Z, kIpaHalfToS16A,
    kIpaHalfToU16N, kIpaHalfToU16P, kIpaHalfToU16M, kIpaHalfToU16Z, kIpaHalfToU16A,
    // FEAT_FHM FMLAL / FMLSL: single lanes of a plus the half products of b's
    // lanes 0-3 and 4-7. FEAT_BF16 BFCVT: single lanes of a to BFloat16.
    kIpaHalfMlal, kIpaHalfMlsl, kIpaBFloatConvert,
};

// FixedToFP for N = 16: value / 2^fbits, rounded once by FPRound (so FZ16
// applies, as for the other data processing).
u16 IpaHalfFromFixed(u64 value, int fbits, bool is_unsigned, FP::FPCR fpcr, FP::FPSR& fpsr) {
    if (value == 0) return 0;
    const bool sign = !is_unsigned && static_cast<s64>(value) < 0;
    u64 magnitude = sign ? 0 - value : value;
    int exponent = -fbits;
    if (magnitude >> 63) {  // ToNormalized takes at most 63 bits
        magnitude = (magnitude >> 1) | (magnitude & 1);
        exponent += 1;
    }
    return FP::FPRound<u16>(FP::ToNormalized(sign, exponent, magnitude), fpcr, fpcr.RMode(), fpsr);
}

u16 IpaHalfToInt16(u16 a, u8 op, FP::FPCR fpcr, FP::FPSR& fpsr) {
    static constexpr FP::RoundingMode modes[] = {
        FP::RoundingMode::ToNearest_TieEven, FP::RoundingMode::TowardsPlusInfinity, FP::RoundingMode::TowardsMinusInfinity,
        FP::RoundingMode::TowardsZero, FP::RoundingMode::ToNearest_TieAwayFromZero,
    };
    const bool is_unsigned = op >= kIpaHalfToU16N;
    const FP::RoundingMode mode = modes[op - (is_unsigned ? kIpaHalfToU16N : kIpaHalfToS16N)];
    // FPToFixed rounds first and saturates the integer after: -0.5 to an
    // unsigned integer is 0 and inexact, not invalid (the library refuses
    // any negative input for unsigned results). Every finite half fits in
    // 32 bits, so convert signed there and saturate to 16 bits here.
    const auto [type, sign, value] = FP::FPUnpack(a, fpcr, fpsr);
    if (type == FP::FPType::QNaN || type == FP::FPType::SNaN) {
        FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        return 0;
    }
    const s64 lo = is_unsigned ? 0 : -32768, hi = is_unsigned ? 65535 : 32767;
    if (type == FP::FPType::Infinity) {
        FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        return static_cast<u16>(sign ? lo : hi);
    }
    FP::FPSR local;
    const s64 result = static_cast<s32>(FP::FPToFixed<u16>(32, a, 0, false, fpcr, mode, local));
    if (result < lo || result > hi) {
        FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        return static_cast<u16>(result < lo ? lo : hi);
    }
    if (local.IXC()) FP::FPProcessException(FP::FPExc::Inexact, fpcr, fpsr);
    return static_cast<u16>(result);
}

double IpaHalfValue(FP::FPType type, bool sign, const FP::FPUnpacked& value) {
    if (type == FP::FPType::Infinity) return sign ? -HUGE_VAL : HUGE_VAL;
    if (type == FP::FPType::Zero) return sign ? -0.0 : 0.0;
    const double magnitude = std::ldexp(static_cast<double>(value.mantissa),
                                        value.exponent - static_cast<int>(FP::normalized_point_position));
    return sign ? -magnitude : magnitude;
}

u16 IpaHalfMulRaw(u16 a, u16 b, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const u16 zero = fpcr.RMode() == FP::RoundingMode::TowardsMinusInfinity ? 0x0000 : 0x8000;
    return FP::FPMulAdd<u16>(zero, a, b, fpcr, fpsr);
}

// FPMax / FPMin, with FPMaxNum / FPMinNum first replacing a lone quiet NaN by
// the infinity that loses.
u16 IpaHalfMaxMin(u16 a, u16 b, bool max, bool numeric, FP::FPCR fpcr, FP::FPSR& fpsr) {
    if (numeric) {
        const auto [t1, s1, v1] = FP::FPUnpack(a, fpcr, fpsr);
        const auto [t2, s2, v2] = FP::FPUnpack(b, fpcr, fpsr);
        const bool nan1 = t1 == FP::FPType::QNaN || t1 == FP::FPType::SNaN;
        const bool nan2 = t2 == FP::FPType::QNaN || t2 == FP::FPType::SNaN;
        const u16 losing = FP::FPInfo<u16>::Infinity(max);
        if (t1 == FP::FPType::QNaN && !nan2) a = losing;
        else if (t2 == FP::FPType::QNaN && !nan1) b = losing;
    }
    const auto [t1, s1, v1] = FP::FPUnpack(a, fpcr, fpsr);
    const auto [t2, s2, v2] = FP::FPUnpack(b, fpcr, fpsr);
    if (const auto nan = FP::FPProcessNaNs(t1, t2, a, b, fpcr, fpsr)) return *nan;
    const double x1 = IpaHalfValue(t1, s1, v1), x2 = IpaHalfValue(t2, s2, v2);
    const bool first = max ? x1 > x2 : x1 < x2;
    const FP::FPType type = first ? t1 : t2;
    bool sign = first ? s1 : s2;
    if (type == FP::FPType::Infinity) return FP::FPInfo<u16>::Infinity(sign);
    if (type == FP::FPType::Zero) {
        sign = max ? (s1 && s2) : (s1 || s2);
        return FP::FPInfo<u16>::Zero(sign);
    }
    return FP::FPRound<u16>(first ? v1 : v2, fpcr, fpsr);
}

// FPCompareEQ / FPCompareGE / FPCompareGT: false on NaN; equality signals only
// for a signalling NaN, the ordered comparisons for any NaN.
u16 IpaHalfCompare(u16 a, u16 b, u8 op, FP::FPCR fpcr, FP::FPSR& fpsr) {
    if (op == kIpaHalfAcGe || op == kIpaHalfAcGt) {
        a &= 0x7fff;
        b &= 0x7fff;
    }
    const auto [t1, s1, v1] = FP::FPUnpack(a, fpcr, fpsr);
    const auto [t2, s2, v2] = FP::FPUnpack(b, fpcr, fpsr);
    const bool nan1 = t1 == FP::FPType::QNaN || t1 == FP::FPType::SNaN;
    const bool nan2 = t2 == FP::FPType::QNaN || t2 == FP::FPType::SNaN;
    if (nan1 || nan2) {
        if (op != kIpaHalfCmEq || t1 == FP::FPType::SNaN || t2 == FP::FPType::SNaN)
            FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        return 0;
    }
    const double x1 = IpaHalfValue(t1, s1, v1), x2 = IpaHalfValue(t2, s2, v2);
    const bool result = op == kIpaHalfCmEq ? x1 == x2 : (op == kIpaHalfCmGe || op == kIpaHalfAcGe) ? x1 >= x2 : x1 > x2;
    return result ? 0xffff : 0;
}

u16 IpaHalfDiv(u16 a, u16 b, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const auto [t1, s1, v1] = FP::FPUnpack(a, fpcr, fpsr);
    const auto [t2, s2, v2] = FP::FPUnpack(b, fpcr, fpsr);
    if (const auto nan = FP::FPProcessNaNs(t1, t2, a, b, fpcr, fpsr)) return *nan;
    const bool inf1 = t1 == FP::FPType::Infinity, inf2 = t2 == FP::FPType::Infinity;
    const bool zero1 = t1 == FP::FPType::Zero, zero2 = t2 == FP::FPType::Zero;
    if ((inf1 && inf2) || (zero1 && zero2)) {
        FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        return FP::FPInfo<u16>::DefaultNaN();
    }
    if (inf1 || zero2) {
        if (!inf1) FP::FPProcessException(FP::FPExc::DivideByZero, fpcr, fpsr);
        return FP::FPInfo<u16>::Infinity(s1 != s2);
    }
    if (zero1 || inf2) return FP::FPInfo<u16>::Zero(s1 != s2);
    // Unpacked half significands occupy bits 62..52: n = significand, value = n * 2^(exponent - 10).
    const u64 n1 = v1.mantissa >> 52, n2 = v2.mantissa >> 52;
    const u64 q = (n1 << 40) / n2, r = (n1 << 40) % n2;
    return FP::FPRound<u16>(FP::ToNormalized(s1 != s2, v1.exponent - v2.exponent - 40, q | (r != 0)), fpcr, fpsr);
}

u16 IpaHalfSqrt(u16 a, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const auto [type, sign, value] = FP::FPUnpack(a, fpcr, fpsr);
    if (type == FP::FPType::QNaN || type == FP::FPType::SNaN) return FP::FPProcessNaN(type, a, fpcr, fpsr);
    if (type == FP::FPType::Zero) return FP::FPInfo<u16>::Zero(sign);
    if (type == FP::FPType::Infinity && !sign) return FP::FPInfo<u16>::Infinity(false);
    if (sign) {
        FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
        return FP::FPInfo<u16>::DefaultNaN();
    }
    u64 n = value.mantissa >> 52;
    int exponent = value.exponent - 10;  // value = n * 2^exponent
    if (exponent & 1) {
        n <<= 1;
        exponent -= 1;
    }
    const u64 radicand = n << 40;  // below 2^52: exact as a double
    u64 root = static_cast<u64>(std::sqrt(static_cast<double>(radicand)));
    while (root * root > radicand) --root;
    while ((root + 1) * (root + 1) <= radicand) ++root;
    return FP::FPRound<u16>(FP::ToNormalized(false, (exponent - 40) / 2, root | (root * root != radicand)), fpcr, fpsr);
}

u16 IpaHalfOperation(u8 op, u16 a, u16 b, FP::FPCR fpcr, FP::FPSR& fpsr) {
    switch (op) {
    case kIpaHalfAdd: return FP::FPMulAdd<u16>(a, b, 0x3c00, fpcr, fpsr);
    case kIpaHalfSub: return FP::FPMulAdd<u16>(a, b, 0xbc00, fpcr, fpsr);
    case kIpaHalfMul: return IpaHalfMulRaw(a, b, fpcr, fpsr);
    case kIpaHalfNMul: return IpaHalfMulRaw(a, b, fpcr, fpsr) ^ 0x8000;
    case kIpaHalfDiv: return IpaHalfDiv(a, b, fpcr, fpsr);
    case kIpaHalfSqrt: return IpaHalfSqrt(a, fpcr, fpsr);
    case kIpaHalfMax: return IpaHalfMaxMin(a, b, true, false, fpcr, fpsr);
    case kIpaHalfMin: return IpaHalfMaxMin(a, b, false, false, fpcr, fpsr);
    case kIpaHalfMaxNum: return IpaHalfMaxMin(a, b, true, true, fpcr, fpsr);
    case kIpaHalfMinNum: return IpaHalfMaxMin(a, b, false, true, fpcr, fpsr);
    case kIpaHalfAbd: return FP::FPMulAdd<u16>(a, b, 0xbc00, fpcr, fpsr) & 0x7fff;
    case kIpaHalfMulX: {
        const auto [t1, s1, v1] = FP::FPUnpack(a, fpcr, fpsr);
        const auto [t2, s2, v2] = FP::FPUnpack(b, fpcr, fpsr);
        if (const auto nan = FP::FPProcessNaNs(t1, t2, a, b, fpcr, fpsr)) return *nan;
        if ((t1 == FP::FPType::Infinity && t2 == FP::FPType::Zero) || (t1 == FP::FPType::Zero && t2 == FP::FPType::Infinity))
            return static_cast<u16>(0x4000 | (s1 != s2 ? 0x8000 : 0));  // FPTwo
        return IpaHalfMulRaw(a, b, fpcr, fpsr);
    }
    case kIpaHalfCmEq:
    case kIpaHalfCmGe:
    case kIpaHalfCmGt:
    case kIpaHalfAcGe:
    case kIpaHalfAcGt:
        return IpaHalfCompare(a, b, op, fpcr, fpsr);
    case kIpaHalfFromS16: return IpaHalfFromFixed(static_cast<u64>(static_cast<s64>(static_cast<s16>(a))), 0, false, fpcr, fpsr);
    case kIpaHalfFromU16: return IpaHalfFromFixed(a, 0, true, fpcr, fpsr);
    default:
        if (op >= kIpaHalfToS16N && op <= kIpaHalfToU16A) return IpaHalfToInt16(a, op, fpcr, fpsr);
        break;
    }
    UNREACHABLE();
}

// a | op << 16, b: one operation on two halves.
u64 IpaHalfScalar(u32 a_op, u32 b, FP::FPCR fpcr, FP::FPSR& fpsr) {
    return IpaHalfOperation(static_cast<u8>(a_op >> 16), static_cast<u16>(a_op), static_cast<u16>(b), fpcr, fpsr);
}

// Arm ARM Reduce: op(Reduce(lower half), Reduce(upper half)).
u16 IpaHalfReduce(u8 op, const u16* lanes, size_t count, FP::FPCR fpcr, FP::FPSR& fpsr) {
    if (count == 1) return lanes[0];
    const size_t half = count / 2;
    const u16 lo = IpaHalfReduce(op, lanes, half, fpcr, fpsr);
    const u16 hi = IpaHalfReduce(op, lanes + half, half, fpcr, fpsr);
    return IpaHalfOperation(op, lo, hi, fpcr, fpsr);
}

// Arm ARM FPMulAddH (FMLAL, FMLSL): addend + op1 * op2 for a single addend
// and half factors, rounded once. FPProcessNaNs3H takes the NaNs in operand
// order, signalling ones first, widening a half NaN with FPConvertNaN; a quiet
// NaN addend with infinity times zero still gives the default NaN. The half
// product is exact in single precision (22 significand bits, exponents
// -48..32), so the fused result is FPMulAdd on the widened factors. FPUnpack
// flushes half subnormals with FZ16 (no exception), the addend with FZ.
u32 IpaHalfWiden(u16 h, FP::FPType type, bool sign) {
    if (type == FP::FPType::Zero) return sign ? 0x80000000u : 0;
    if (type == FP::FPType::Infinity) return (sign ? 0x80000000u : 0) | 0x7f800000u;
    if (type == FP::FPType::QNaN || type == FP::FPType::SNaN)  // FPConvertNaN
        return (sign ? 0x80000000u : 0) | 0x7f800000u | (static_cast<u32>(h & 0x3ff) << 13);
    const int exponent = (h >> 10) & 0x1f;
    u32 fraction = h & 0x3ff;
    if (exponent != 0) return (sign ? 0x80000000u : 0) | (static_cast<u32>(exponent - 15 + 127) << 23) | (fraction << 13);
    int e = -14;  // subnormal half: fraction * 2^-24
    while (!(fraction & 0x400)) {
        fraction <<= 1;
        --e;
    }
    return (sign ? 0x80000000u : 0) | (static_cast<u32>(e + 127) << 23) | ((fraction & 0x3ff) << 13);
}

u32 IpaHalfMulAddH(u32 addend, u16 op1, u16 op2, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const auto [ta, sa, va] = FP::FPUnpack(addend, fpcr, fpsr);
    const auto [t1, s1, v1] = FP::FPUnpack(op1, fpcr, fpsr);
    const auto [t2, s2, v2] = FP::FPUnpack(op2, fpcr, fpsr);
    const u32 w1 = IpaHalfWiden(op1, t1, s1), w2 = IpaHalfWiden(op2, t2, s2);
    const bool inf_times_zero = (t1 == FP::FPType::Infinity && t2 == FP::FPType::Zero) ||
                                (t1 == FP::FPType::Zero && t2 == FP::FPType::Infinity);
    if (ta == FP::FPType::SNaN) return FP::FPProcessNaN(ta, addend, fpcr, fpsr);
    if (t1 == FP::FPType::SNaN) return FP::FPProcessNaN(t1, w1, fpcr, fpsr);
    if (t2 == FP::FPType::SNaN) return FP::FPProcessNaN(t2, w2, fpcr, fpsr);
    if (ta == FP::FPType::QNaN) {
        if (inf_times_zero) {
            FP::FPProcessException(FP::FPExc::InvalidOp, fpcr, fpsr);
            return FP::FPInfo<u32>::DefaultNaN();
        }
        return FP::FPProcessNaN(ta, addend, fpcr, fpsr);
    }
    if (t1 == FP::FPType::QNaN) return FP::FPProcessNaN(t1, w1, fpcr, fpsr);
    if (t2 == FP::FPType::QNaN) return FP::FPProcessNaN(t2, w2, fpcr, fpsr);
    return FP::FPMulAdd<u32>(addend, w1, w2, fpcr, fpsr);
}

// Arm ARM FPConvertBF (BFCVT, BFCVTN): FPRoundBase with 8 exponent and 7
// fraction bits, FPCR rounding, FZ and DN; the discarded fraction is the low
// half of the single, and tininess (before rounding) means a subnormal input.
u16 IpaBFloatConvert(u32 x, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const auto [type, sign, value] = FP::FPUnpack(x, fpcr, fpsr);
    const u16 sign_bit = sign ? 0x8000 : 0;
    switch (type) {
    case FP::FPType::SNaN:
    case FP::FPType::QNaN:
        return static_cast<u16>(FP::FPProcessNaN(type, x, fpcr, fpsr) >> 16);
    case FP::FPType::Infinity:
        return static_cast<u16>(sign_bit | 0x7f80);
    case FP::FPType::Zero:
        return sign_bit;  // FPUnpack has already flushed a subnormal input with FZ (IDC)
    default:
        break;
    }
    u32 kept = x >> 16;
    const u32 discarded = x & 0xffff;
    if (((x >> 23) & 0xff) == 0 && discarded != 0) FP::FPProcessException(FP::FPExc::Underflow, fpcr, fpsr);
    bool round_up = false, overflow_to_inf = false;
    switch (fpcr.RMode()) {
    case FP::RoundingMode::ToNearest_TieEven:
        round_up = discarded > 0x8000 || (discarded == 0x8000 && (kept & 1));
        overflow_to_inf = true;
        break;
    case FP::RoundingMode::TowardsPlusInfinity:
        round_up = discarded != 0 && !sign;
        overflow_to_inf = !sign;
        break;
    case FP::RoundingMode::TowardsMinusInfinity:
        round_up = discarded != 0 && sign;
        overflow_to_inf = sign;
        break;
    default:
        break;
    }
    if (round_up) ++kept;  // a carry moves into the exponent, as in FPRoundBase
    if ((kept & 0x7f80) == 0x7f80) {
        FP::FPProcessException(FP::FPExc::Overflow, fpcr, fpsr);
        FP::FPProcessException(FP::FPExc::Inexact, fpcr, fpsr);
        return static_cast<u16>(sign_bit | (overflow_to_inf ? 0x7f80 : 0x7f7f));
    }
    if (discarded != 0) FP::FPProcessException(FP::FPExc::Inexact, fpcr, fpsr);
    return static_cast<u16>(kept);
}

// FMLA, FADD, FSUB and FMUL of eight lanes at once. False: the modes or the host need the lanes one by one.
const bool ipa_host_has_half_lanes = [] {
    const Xbyak::util::Cpu cpu;
    return cpu.has(Xbyak::util::Cpu::tAVX2) && cpu.has(Xbyak::util::Cpu::tF16C);
}();

bool IpaHalfLanes(std::array<u16, 8>& out, const std::array<u16, 8>& addend, const std::array<u16, 8>& a,
                  const std::array<u16, 8>& b, FP::FPCR fpcr, FP::FPSR& fpsr) {
    if (!ipa_host_has_half_lanes || !FP::HalfLanesSupport(fpcr)) return false;
    FP::HalfMulAddLanes(out, addend, a, b, fpcr, fpsr);
    return true;
}

// result[0] holds the operation on entry: bits 4..0 the operation, 0x20
// pairwise over a:b (Vn then Vm), 0x40 a reduction of a, 0x80 eight lanes
// (four otherwise). Lanes past the count are zero. FMLAL/FMLSL: four single
// lanes with 0x80, two otherwise. BFCVT: four single lanes to the low four
// halves with 0x80, one otherwise.
void IpaHalfVector(std::array<u16, 8>& result, const std::array<u16, 8>& a, const std::array<u16, 8>& b, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const u8 code = static_cast<u8>(result[0]);
    const u8 op = code & 0x1f;
    const size_t lanes = (code & 0x80) ? 8 : 4;
    std::array<u16, 8> out{};
    if (op == kIpaHalfMlal || op == kIpaHalfMlsl) {
        for (size_t i = 0; i < ((code & 0x80) ? 4u : 2u); ++i) {
            const u32 addend = a[2 * i] | (static_cast<u32>(a[2 * i + 1]) << 16);
            const u16 op1 = static_cast<u16>(op == kIpaHalfMlsl ? b[i] ^ 0x8000 : b[i]);  // FPNeg
            const u32 sum = IpaHalfMulAddH(addend, op1, b[4 + i], fpcr, fpsr);
            out[2 * i] = static_cast<u16>(sum);
            out[2 * i + 1] = static_cast<u16>(sum >> 16);
        }
    } else if (op == kIpaBFloatConvert) {
        for (size_t i = 0; i < ((code & 0x80) ? 4u : 1u); ++i)
            out[i] = IpaBFloatConvert(a[2 * i] | (static_cast<u32>(a[2 * i + 1]) << 16), fpcr, fpsr);
    } else if (code & 0x40) {
        out[0] = IpaHalfReduce(op, a.data(), lanes, fpcr, fpsr);
    } else if (code & 0x20) {
        std::array<u16, 16> pairs{};
        for (size_t i = 0; i < lanes; ++i) {
            pairs[i] = a[i];
            pairs[lanes + i] = b[i];
        }
        for (size_t i = 0; i < lanes; ++i) out[i] = IpaHalfOperation(op, pairs[2 * i], pairs[2 * i + 1], fpcr, fpsr);
    } else {
        std::array<u16, 8> addend = a, factor;
        const bool product = op == kIpaHalfMul;
        // As IpaHalfOperation: a + b * 1, a + b * -1, and -0 + a * b (rounding to nearest).
        if (product) addend.fill(0x8000);
        else factor.fill(op == kIpaHalfSub ? 0xbc00 : 0x3c00);
        if (lanes == 8 && (product || op == kIpaHalfAdd || op == kIpaHalfSub) &&
            IpaHalfLanes(out, addend, product ? a : b, product ? b : factor, fpcr, fpsr)) {
            result = out;
            return;
        }
        for (size_t i = 0; i < lanes; ++i) out[i] = IpaHalfOperation(op, a[i], b[i], fpcr, fpsr);
    }
    result = out;
}

// SCVTF/UCVTF Hd, Wn/Xn (#fbits).
u64 IpaFixedToHalf(u64 value, u32 packed, FP::FPCR fpcr, FP::FPSR& fpsr) {
    return IpaHalfFromFixed(value, static_cast<int>(packed & 0xff), (packed >> 8) & 1, fpcr, fpsr);
}

}  // namespace

void EmitX64::EmitIpaFPHalf(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 op = args[2].GetImmediateU8();
    ctx.reg_alloc.HostCall(inst, args[0], args[1]);
    code.movzx(code.ABI_PARAM1.cvt32(), code.ABI_PARAM1.cvt16());
    code.or_(code.ABI_PARAM1.cvt32(), static_cast<u32>(op) << 16);
    code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&IpaHalfScalar);
}

static void IpaHalfFMA(std::array<u16, 8>& acc, const std::array<u16, 8>& a, const std::array<u16, 8>& b, FP::FPCR fpcr, FP::FPSR& fpsr) {
    if (IpaHalfLanes(acc, acc, a, b, fpcr, fpsr)) return;
    for (size_t i = 0; i < acc.size(); ++i)
        acc[i] = FP::FPMulAdd<u16>(acc[i], a[i], b[i], fpcr, fpsr);
}

static void EmitHalfCall(BlockOfCode& code, u32 fpcr, u8 op, Xbyak::Xmm result, Xbyak::Xmm arg1,
                         Xbyak::Xmm arg2, std::optional<Xbyak::Xmm> acc) {
#ifdef _WIN32
    constexpr u32 stack_space = 4 * 16;
    code.sub(rsp, stack_space + ABI_SHADOW_SPACE);
    code.lea(code.ABI_PARAM1, ptr[rsp + ABI_SHADOW_SPACE + 1 * 16]);
    code.lea(code.ABI_PARAM2, ptr[rsp + ABI_SHADOW_SPACE + 2 * 16]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE + 3 * 16]);
    code.mov(code.ABI_PARAM4.cvt32(), fpcr);
    code.lea(rax, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.mov(qword[rsp + code.StackArguments() + 0], rax);
#else
    constexpr u32 stack_space = 3 * 16;
    code.sub(rsp, stack_space + ABI_SHADOW_SPACE);
    code.lea(code.ABI_PARAM1, ptr[rsp + ABI_SHADOW_SPACE + 0 * 16]);
    code.lea(code.ABI_PARAM2, ptr[rsp + ABI_SHADOW_SPACE + 1 * 16]);
    code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE + 2 * 16]);
    code.mov(code.ABI_PARAM4.cvt32(), fpcr);
    code.lea(code.ABI_PARAM5, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
#endif
    code.movaps(xword[code.ABI_PARAM2], arg1);
    code.movaps(xword[code.ABI_PARAM3], arg2);
    if (acc) {
        code.movaps(xword[code.ABI_PARAM1], *acc);
        code.CallFunction(&IpaHalfFMA);
    } else {
        code.mov(word[code.ABI_PARAM1], static_cast<u16>(op));
        code.CallFunction(&IpaHalfVector);
    }
#ifdef _WIN32
    code.movaps(result, xword[rsp + ABI_SHADOW_SPACE + 1 * 16]);
#else
    code.movaps(result, xword[rsp + ABI_SHADOW_SPACE + 0 * 16]);
#endif
    code.add(rsp, stack_space + ABI_SHADOW_SPACE);
}

// Stored code finds its host functions by the order in which a block first calls them. An inline form registers its
// helper where the call was, so that code stored by a build without the form keeps its table (RepeatHostCalls).
static void RegisterHalfVector(BlockOfCode& code) {
    const u64 address = reinterpret_cast<u64>(&IpaHalfVector);
    const auto& calls = code.HostCalls();
    if (std::find(calls.begin(), calls.end(), address) == calls.end()) code.AddHostCall(address);
}

static bool InlineHalf(BlockOfCode& code, FP::FPCR fpcr) {
    return code.HasHostFeature(HostFeature::AVX2 | HostFeature::F16C) && !fpcr.AHP() && !fpcr.FZ16() &&
           fpcr.RMode() == FP::RoundingMode::ToNearest_TieEven;
}

static void EmitHalfSlow(BlockOfCode& code, u32 fpcr, u8 op, Xbyak::Xmm result, Xbyak::Xmm a, Xbyak::Xmm b,
                         std::optional<Xbyak::Xmm> acc) {
    code.sub(rsp, 8);
    ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
    EmitHalfCall(code, fpcr, op, result, a, b, acc);
    ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocXmmIdx(result.getIdx()));
    code.add(rsp, 8);
}

// AArch64 only. Half products have at most 22 significant bits. Widening
// is exact, including half subnormals. MXCSR contributes sticky flags to
// GetFpsr, so never speculatively narrow a tiny or ambiguous result.
bool TryEmitIpaHalfArithmetic(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst, bool fused) {
    const auto fpcr = ctx.FPCR();
    if (!InlineHalf(code, fpcr)) return false;
    const u8 op = fused ? 0x80 : inst->GetArg(2).GetU8();
    const bool wide = op == (0x80 | kIpaHalfMlal) || op == (0x80 | kIpaHalfMlsl);
    const u8 operation = op & 0x7f;  // of eight lanes or, without 0x80, four
    if (!wide && !fused && operation != kIpaHalfAdd && operation != kIpaHalfSub && operation != kIpaHalfMul)
        return false;
    if ((wide || fused) && !code.HasHostFeature(HostFeature::FMA))
        return false;

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    std::optional<Xbyak::Xmm> acc;
    if (fused) acc = ctx.reg_alloc.UseXmm(args[0]);
    const auto a = ctx.reg_alloc.UseXmm(args[fused ? 1 : 0]);
    const auto b = ctx.reg_alloc.UseXmm(args[fused ? 2 : 1]);
    const auto result = ctx.reg_alloc.ScratchXmm();
    const auto t = ctx.reg_alloc.ScratchXmm();
    const auto u = ctx.reg_alloc.ScratchXmm();
    const auto slow = GenSharedLabel(), end = GenSharedLabel(), special = GenSharedLabel(), narrow = GenSharedLabel();
    const bool eight = !wide && (op & 0x80) != 0;
    const auto kind = eight ? Xbyak::Operand::YMM : Xbyak::Operand::XMM;
    const Xbyak::Xmm value(kind, result.getIdx()), y(kind, t.getIdx()), z(kind, u.getIdx());
    if (wide) {
        // Reject FP32 subnormals under FZ: DAZ cannot set ARM's IDC.
        if (fpcr.FZ()) {
            code.vpslld(t, a, 1);
            code.vpsrld(t, t, 1);
            code.vpcmpgtd(u, t, code.BConst<32>(xword, 0x007fffff));
            code.vpandn(u, u, t);
            code.vptest(u, u);
            code.jnz(*slow, code.T_NEAR);
        }
        code.vpsrldq(t, b, 8);
        code.vcvtph2ps(result, b);
        code.vcvtph2ps(t, t);
        if (op == (0x80 | kIpaHalfMlal)) code.vfmadd213ps(result, t, a);
        else code.vfnmadd213ps(result, t, a);
        code.vcmpunordps(t, result, result);
        code.vptest(t, t);
        code.jnz(*slow, code.T_NEAR);
    } else {
        if (!eight) RegisterHalfVector(code);
        code.vcvtph2ps(value, a);
        code.vcvtph2ps(y, b);
        if (fused) {
            code.vcvtph2ps(z, *acc);
            code.vfmadd213ps(value, y, z);
        } else if (operation == kIpaHalfMul) code.vmulps(value, value, y);
        else if (operation == kIpaHalfSub) code.vsubps(value, value, y);
        else code.vaddps(value, value, y);

        // One test for all lanes that VCVTPS2PH alone might get wrong. 2 * bits + 0xffffff drops the sign and is up to
        // 0x71ffffff for a NaN (it wraps), a magnitude up to 2^-14 and zero, told apart out of line.
        code.vpbroadcastd(z, code.Const(dword, 0x00ffffff));
        code.vpaddd(y, value, z);
        code.vpaddd(y, y, value);
        code.vpbroadcastd(z, code.Const(dword, 0x71ffffff));
        code.vpminud(z, z, y);
        code.vpcmpeqd(y, y, z);
        if (fused) {
            // RNE twice can differ only if the first rounding lands on
            // a half midpoint (13 discarded bits exactly 0x1000). This
            // includes the overflow threshold.
            // Only of INT32_MIN VPABSD leaves the sign.
            code.vpslld(z, value, 19);
            code.vpabsd(z, z);
            code.vorps(y, y, z);
        }
        code.vtestps(y, y);
        code.jnz(*special, code.T_NEAR);
        code.L(*narrow);
        code.vcvtps2ph(result, value, 0);
        if (eight) code.vzeroupper();
    }
    code.L(*end);
    ctx.deferred_emits.emplace_back([=, &code] {
        if (!wide) {
            code.L(*special);
            // Any NaN (including invalid operations) needs ARM payload selection.
            // VCVTPH2PS quiets sNaNs but sets precisely the required IOC.
            code.vcmpunordps(y, value, value);
            code.vtestps(y, y);
            code.jnz(*slow, code.T_NEAR);
            // z: the magnitudes up to 2^-14, zero in other lanes. Subnormal halves have fewer bits, and ARM decides
            // tininess before rounding. From 2^-14 - 2^-25 on a lane may round up to 2^-14: x86, which looks after
            // rounding, may not call that an underflow.
            code.vpslld(y, value, 1);
            code.vpsrld(y, y, 1);
            code.vpbroadcastd(z, code.Const(dword, 0x38800000));
            code.vpcmpgtd(z, y, z);
            code.vpandn(z, z, y);
            code.vpbroadcastd(y, code.Const(dword, 0x387fdfff));
            code.vpcmpgtd(y, z, y);
            code.vtestps(y, y);
            code.jnz(*slow, code.T_NEAR);
            if (fused) {
                // Two more registers. Only the low halves hold values of the guest.
                std::array<Xbyak::Xmm, 2> spare;
                for (int i = 0, found = 0; found < 2; ++i)
                    if (i != result.getIdx() && i != t.getIdx() && i != u.getIdx() && i != a.getIdx() && i != b.getIdx() && i != acc->getIdx())
                        spare[found++] = Xbyak::Xmm(i);
                const Xbyak::Ymm m(spare[0].getIdx()), w(spare[1].getIdx());
                code.lea(rsp, ptr[rsp - 32]);
                code.vmovups(xword[rsp], spare[0]);
                code.vmovups(xword[rsp + 16], spare[1]);
                // m: the midpoints. Of a tiny lane they are odd multiples of 2^-25; the even ones are halves, and if
                // FP32 already rounded, VCVTPS2PH is exact there and misses the underflow.
                code.vpbroadcastd(w, code.Const(dword, 0x4c000000));
                code.vmulps(y, z, w);
                code.vroundps(w, y, 0xb);
                code.vcmpeqps(w, w, y);
                code.vxorps(y, y, y);
                code.vpcmpgtd(z, z, y);
                code.vandps(w, w, z);
                code.vpslld(m, value, 19);
                code.vpabsd(m, m);
                code.vpsrad(m, m, 31);
                code.vorps(m, m, w);
                // They are right as they are if the sum was exact, as it often is with weights of few bits. The error
                // of value = acc + a * b (Knuth's TwoSum), in those lanes only: an infinity would raise a flag.
                code.vcvtph2ps(y, a);
                code.vcvtph2ps(z, b);
                code.vmulps(y, y, z);
                code.vandps(y, y, m);
                code.vcvtph2ps(z, *acc);
                code.vandps(z, z, m);
                code.vandps(w, value, m);
                code.vsubps(m, w, z);
                code.vsubps(y, y, m);
                code.vsubps(w, w, m);
                code.vsubps(z, z, w);
                code.vaddps(y, y, z);
                code.vpaddd(y, y, y);
                code.vptest(y, y);
                code.vmovups(spare[0], xword[rsp]);
                code.vmovups(spare[1], xword[rsp + 16]);
                code.lea(rsp, ptr[rsp + 32]);
                code.jnz(*slow, code.T_NEAR);
            }
            code.jmp(*narrow, code.T_NEAR);
        }
        code.L(*slow);
        if (eight) code.vzeroupper();
        EmitHalfSlow(code, fpcr.Value(), op, result, a, b, acc);
        code.jmp(*end, code.T_NEAR);
    });
    ctx.reg_alloc.DefineValue(inst, result);
    return true;
}

// FMAX, FMIN, FCMEQ, FCMGE, FCMGT, SCVTF and FCVTZS (8H).
static bool TryEmitIpaHalfLanewise(BlockOfCode& code, EmitContext& ctx, IR::Inst* inst) {
    const auto fpcr = ctx.FPCR();
    if (!InlineHalf(code, fpcr)) return false;
    const u8 op = inst->GetArg(2).GetU8();
    int predicate = -1;
    switch (op) {
    case 0x80 | kIpaHalfCmEq: predicate = 0x00; break;  // EQ_OQ
    case 0x80 | kIpaHalfCmGe: predicate = 0x0d; break;  // GE_OS: invalid for any NaN, as for ARM
    case 0x80 | kIpaHalfCmGt: predicate = 0x0e; break;  // GT_OS
    case 0x80 | kIpaHalfMax: case 0x80 | kIpaHalfMin: case 0x80 | kIpaHalfFromS16: case 0x80 | kIpaHalfToS16Z: break;
    default: return false;
    }
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto a = ctx.reg_alloc.UseXmm(args[0]);
    const auto b = ctx.reg_alloc.UseXmm(args[1]);
    const auto result = ctx.reg_alloc.ScratchXmm();
    const auto t = ctx.reg_alloc.ScratchXmm();
    const auto u = ctx.reg_alloc.ScratchXmm();
    const Xbyak::Ymm value(result.getIdx()), y(t.getIdx()), z(u.getIdx());
    const auto slow = GenSharedLabel(), end = GenSharedLabel();
    bool may_be_slow = true;
    RegisterHalfVector(code);
    if (predicate >= 0) {
        code.vcvtph2ps(y, a);
        code.vcvtph2ps(z, b);
        code.vcmpps(y, y, z, u8(predicate));
        code.vextracti128(result, y, 1);
        code.vpackssdw(result, t, result);
        may_be_slow = false;
    } else if (op == (0x80 | kIpaHalfFromS16)) {
        code.vpmovsxwd(value, a);
        code.vcvtdq2ps(value, value);
        code.vcvtps2ph(result, value, 0);
        may_be_slow = false;
    } else if (op == (0x80 | kIpaHalfToS16Z)) {
        // Saturation needs ARM's invalid operation. For NaN and infinity x86 raises it too.
        code.vcvtph2ps(value, a);
        code.vcvttps2dq(y, value);
        code.vextracti128(result, y, 1);
        code.vpackssdw(result, t, result);
        code.vpmovsxwd(z, result);
        code.vpxor(z, z, y);
        code.vptest(z, z);
        code.jnz(*slow, code.T_NEAR);
    } else {
        // VMAXPS and VMINPS raise an invalid operation for a quiet NaN and return the second of two zeros.
        const bool max = op == (0x80 | kIpaHalfMax);
        code.vcvtph2ps(value, a);
        code.vcvtph2ps(y, b);
        code.vcmpunordps(z, value, y);
        code.vtestps(z, z);
        code.jnz(*slow, code.T_NEAR);
        if (max) code.vmaxps(z, value, y);
        else code.vminps(z, value, y);
        if (max) code.vmaxps(value, y, value);
        else code.vminps(value, y, value);
        if (max) code.vandps(value, value, z);
        else code.vorps(value, value, z);
        code.vcvtps2ph(result, value, 0);
    }
    code.vzeroupper();
    code.L(*end);
    if (may_be_slow)
        ctx.deferred_emits.emplace_back([=, &code] {
            code.L(*slow);
            code.vzeroupper();
            EmitHalfSlow(code, fpcr.Value(), op, result, a, b, std::nullopt);
            code.jmp(*end, code.T_NEAR);
        });
    ctx.reg_alloc.DefineValue(inst, result);
    return true;
}

void EmitX64::EmitIpaFPVectorHalf(EmitContext& ctx, IR::Inst* inst) {
    if (TryEmitIpaHalfArithmetic(code, ctx, inst, false) || TryEmitIpaHalfLanewise(code, ctx, inst)) return;
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 op = args[2].GetImmediateU8();
    const auto arg1 = ctx.reg_alloc.UseXmm(args[0]);
    const auto arg2 = ctx.reg_alloc.UseXmm(args[1]);
    const auto result = ctx.reg_alloc.ScratchXmm();
    ctx.reg_alloc.EndOfAllocScope();
    ctx.reg_alloc.HostCall(nullptr);
    EmitHalfCall(code, ctx.FPCR().Value(), op, result, arg1, arg2, std::nullopt);
    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitIpaFPFixedToHalf(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u32 packed = args[1].GetImmediateU8() | (static_cast<u32>(args[2].GetImmediateU1()) << 8);
    ctx.reg_alloc.HostCall(inst, args[0]);
    code.mov(code.ABI_PARAM2.cvt32(), packed);
    code.mov(code.ABI_PARAM3.cvt32(), ctx.FPCR().Value());
    code.lea(code.ABI_PARAM4, code.ptr[code.State() + code.GetJitStateInfo().offsetof_fpsr_exc]);
    code.CallFunction(&IpaFixedToHalf);
}

void EmitX64::EmitFPDoubleToFixedS16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<64, false, 16>(code, ctx, inst);
}

void EmitX64::EmitFPDoubleToFixedS32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<64, false, 32>(code, ctx, inst);
}

void EmitX64::EmitFPDoubleToFixedS64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<64, false, 64>(code, ctx, inst);
}

void EmitX64::EmitFPDoubleToFixedU16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<64, true, 16>(code, ctx, inst);
}

void EmitX64::EmitFPDoubleToFixedU32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<64, true, 32>(code, ctx, inst);
}

void EmitX64::EmitFPDoubleToFixedU64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<64, true, 64>(code, ctx, inst);
}

void EmitX64::EmitFPHalfToFixedS16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<16, false, 16>(code, ctx, inst);
}

void EmitX64::EmitFPHalfToFixedS32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<16, false, 32>(code, ctx, inst);
}

void EmitX64::EmitFPHalfToFixedS64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<16, false, 64>(code, ctx, inst);
}

void EmitX64::EmitFPHalfToFixedU16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<16, true, 16>(code, ctx, inst);
}

void EmitX64::EmitFPHalfToFixedU32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<16, true, 32>(code, ctx, inst);
}

void EmitX64::EmitFPHalfToFixedU64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<16, true, 64>(code, ctx, inst);
}

void EmitX64::EmitFPSingleToFixedS16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<32, false, 16>(code, ctx, inst);
}

void EmitX64::EmitFPSingleToFixedS32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<32, false, 32>(code, ctx, inst);
}

void EmitX64::EmitFPSingleToFixedS64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<32, false, 64>(code, ctx, inst);
}

void EmitX64::EmitFPSingleToFixedU16(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<32, true, 16>(code, ctx, inst);
}

void EmitX64::EmitFPSingleToFixedU32(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<32, true, 32>(code, ctx, inst);
}

void EmitX64::EmitFPSingleToFixedU64(EmitContext& ctx, IR::Inst* inst) {
    EmitFPToFixed<32, true, 64>(code, ctx, inst);
}

void EmitX64::EmitFPFixedS16ToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg16 from = ctx.reg_alloc.UseGpr(args[0]).cvt16();
    const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.pxor(result, result); // CVTSI2SS merges upper lanes from the old destination.
    const size_t fbits = args[1].GetImmediateU8();
    [[maybe_unused]] const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());  // Not required

    code.movsx(tmp, from);
    code.cvtsi2ss(result, tmp);

    if (fbits != 0) {
        const u32 scale_factor = static_cast<u32>((127 - fbits) << 23);
        code.mulss(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedU16ToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg16 from = ctx.reg_alloc.UseGpr(args[0]).cvt16();
    const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.pxor(result, result); // CVTSI2SS merges upper lanes from the old destination.
    const size_t fbits = args[1].GetImmediateU8();
    [[maybe_unused]] const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());  // Not required

    code.movzx(tmp, from);
    code.cvtsi2ss(result, tmp);

    if (fbits != 0) {
        const u32 scale_factor = static_cast<u32>((127 - fbits) << 23);
        code.mulss(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedS32ToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg32 from = ctx.reg_alloc.UseGpr(args[0]).cvt32();
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.pxor(result, result); // CVTSI2SS merges upper lanes from the old destination.
    const size_t fbits = args[1].GetImmediateU8();
    const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());

    if (rounding_mode == ctx.FPCR().RMode() || ctx.HasOptimization(OptimizationFlag::Unsafe_IgnoreStandardFPCRValue)) {
        code.cvtsi2ss(result, from);
    } else {
        ASSERT(rounding_mode == FP::RoundingMode::ToNearest_TieEven);
        code.EnterStandardASIMD();
        code.cvtsi2ss(result, from);
        code.LeaveStandardASIMD();
    }

    if (fbits != 0) {
        const u32 scale_factor = static_cast<u32>((127 - fbits) << 23);
        code.mulss(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedU32ToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.pxor(result, result); // CVTSI2SS merges upper lanes from the old destination.
    const size_t fbits = args[1].GetImmediateU8();
    const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());

    const auto op = [&] {
        if (code.HasHostFeature(HostFeature::AVX512F)) {
            const Xbyak::Reg64 from = ctx.reg_alloc.UseGpr(args[0]);
            code.vcvtusi2ss(result, result, from.cvt32());
        } else {
            // We are using a 64-bit GPR register to ensure we don't end up treating the input as signed
            const Xbyak::Reg64 from = ctx.reg_alloc.UseScratchGpr(args[0]);
            code.mov(from.cvt32(), from.cvt32());  // TODO: Verify if this is necessary
            code.cvtsi2ss(result, from);
        }
    };

    if (rounding_mode == ctx.FPCR().RMode() || ctx.HasOptimization(OptimizationFlag::Unsafe_IgnoreStandardFPCRValue)) {
        op();
    } else {
        ASSERT(rounding_mode == FP::RoundingMode::ToNearest_TieEven);
        code.EnterStandardASIMD();
        op();
        code.LeaveStandardASIMD();
    }

    if (fbits != 0) {
        const u32 scale_factor = static_cast<u32>((127 - fbits) << 23);
        code.mulss(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedS16ToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg16 from = ctx.reg_alloc.UseGpr(args[0]).cvt16();
    const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    const size_t fbits = args[1].GetImmediateU8();
    [[maybe_unused]] const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());  // Not required

    code.movsx(tmp, from);
    code.cvtsi2sd(result, tmp);

    if (fbits != 0) {
        const u64 scale_factor = static_cast<u64>((1023 - fbits) << 52);
        code.mulsd(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedU16ToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg16 from = ctx.reg_alloc.UseGpr(args[0]).cvt16();
    const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    const size_t fbits = args[1].GetImmediateU8();
    [[maybe_unused]] const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());  // Not required

    code.movzx(tmp, from);
    code.cvtsi2sd(result, tmp);

    if (fbits != 0) {
        const u64 scale_factor = static_cast<u64>((1023 - fbits) << 52);
        code.mulsd(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedS32ToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg32 from = ctx.reg_alloc.UseGpr(args[0]).cvt32();
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    const size_t fbits = args[1].GetImmediateU8();
    [[maybe_unused]] const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());  // Not required

    code.cvtsi2sd(result, from);

    if (fbits != 0) {
        const u64 scale_factor = static_cast<u64>((1023 - fbits) << 52);
        code.mulsd(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedU32ToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Xmm to = ctx.reg_alloc.ScratchXmm();
    const size_t fbits = args[1].GetImmediateU8();
    [[maybe_unused]] const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());  // Not required

    code.xorps(to, to);

    if (code.HasHostFeature(HostFeature::AVX512F)) {
        const Xbyak::Reg64 from = ctx.reg_alloc.UseGpr(args[0]);
        code.vcvtusi2sd(to, to, from.cvt32());
    } else {
        // We are using a 64-bit GPR register to ensure we don't end up treating the input as signed
        const Xbyak::Reg64 from = ctx.reg_alloc.UseScratchGpr(args[0]);
        code.mov(from.cvt32(), from.cvt32());  // TODO: Verify if this is necessary
        code.cvtsi2sd(to, from);
    }

    if (fbits != 0) {
        const u64 scale_factor = static_cast<u64>((1023 - fbits) << 52);
        code.mulsd(to, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, to);
}

void EmitX64::EmitFPFixedS64ToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg64 from = ctx.reg_alloc.UseGpr(args[0]);
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    const size_t fbits = args[1].GetImmediateU8();
    const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());
    ASSERT(rounding_mode == ctx.FPCR().RMode());

    code.cvtsi2sd(result, from);

    if (fbits != 0) {
        const u64 scale_factor = static_cast<u64>((1023 - fbits) << 52);
        code.mulsd(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedS64ToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg64 from = ctx.reg_alloc.UseGpr(args[0]);
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.pxor(result, result); // CVTSI2SS merges upper lanes from the old destination.
    const size_t fbits = args[1].GetImmediateU8();
    const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());
    ASSERT(rounding_mode == ctx.FPCR().RMode());

    code.cvtsi2ss(result, from);

    if (fbits != 0) {
        const u32 scale_factor = static_cast<u32>((127 - fbits) << 23);
        code.mulss(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedU64ToDouble(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Reg64 from = ctx.reg_alloc.UseGpr(args[0]);
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    const size_t fbits = args[1].GetImmediateU8();
    const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());
    ASSERT(rounding_mode == ctx.FPCR().RMode());

    if (code.HasHostFeature(HostFeature::AVX512F)) {
        code.vcvtusi2sd(result, result, from);
    } else {
        const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm();

        code.movq(tmp, from);
        code.punpckldq(tmp, code.Const(xword, 0x4530000043300000, 0));
        code.subpd(tmp, code.Const(xword, 0x4330000000000000, 0x4530000000000000));
        code.pshufd(result, tmp, 0b01001110);
        code.addpd(result, tmp);
        if (ctx.FPCR().RMode() == FP::RoundingMode::TowardsMinusInfinity) {
            code.pand(result, code.Const(xword, f64_non_sign_mask));
        }
    }

    if (fbits != 0) {
        const u64 scale_factor = static_cast<u64>((1023 - fbits) << 52);
        code.mulsd(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}

void EmitX64::EmitFPFixedU64ToSingle(EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.pxor(result, result); // CVTSI2SS merges upper lanes from the old destination.
    const size_t fbits = args[1].GetImmediateU8();
    const FP::RoundingMode rounding_mode = static_cast<FP::RoundingMode>(args[2].GetImmediateU8());
    ASSERT(rounding_mode == ctx.FPCR().RMode());

    if (code.HasHostFeature(HostFeature::AVX512F)) {
        const Xbyak::Reg64 from = ctx.reg_alloc.UseGpr(args[0]);
        code.vcvtusi2ss(result, result, from);
    } else {
        const Xbyak::Reg64 from = ctx.reg_alloc.UseScratchGpr(args[0]);
        // ipa-runner: taken before the branch. With every register in use the
        // allocator emits a move to free this one, and after the label that
        // move ran only for operands with the top bit set: for all others the
        // value it had moved was read from where it never arrived.
        const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();

        Xbyak::Label negative;
        Xbyak::Label end;

        code.test(from, from);
        code.js(negative);

        code.cvtsi2ss(result, from);
        code.jmp(end);

        code.L(negative);
        code.mov(tmp, from);
        code.shr(tmp, 1);
        code.and_(from.cvt32(), 1);
        code.or_(from, tmp);
        code.cvtsi2ss(result, from);
        code.addss(result, result);

        code.L(end);
    }

    if (fbits != 0) {
        const u32 scale_factor = static_cast<u32>((127 - fbits) << 23);
        code.mulss(result, code.Const(xword, scale_factor));
    }

    ctx.reg_alloc.DefineValue(inst, result);
}
}  // namespace Dynarmic::Backend::X64
