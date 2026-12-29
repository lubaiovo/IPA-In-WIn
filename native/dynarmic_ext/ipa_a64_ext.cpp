// ipa-runner extensions to the dynarmic A64 frontend (dynarmic a41c380).
// Installed into dynarmic by scripts/patch_dynarmic.py; the decoder entries
// for these instructions are commented out upstream.
//
// Pointer authentication (ARMv8.3) runs with PAC disabled: PAC* and AUT*
// leave the value unchanged and the authenticated branches/loads behave like
// their plain forms. The loader writes every authenticated pointer of the
// shared cache unsigned, so signing and authenticating stay consistent.
//
// LSE atomics (ARMv8.1) become inline locked host instructions on guest memory
// (ipa_a64_atomics.inc), atomic with respect to other guest threads and to
// LDXR/STXR (fastmem cmpxchg). The 128-bit CASP exits the JIT with
// CallSupervisor(kHostAtomicSvc); the host re-reads the instruction at PC-4.
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/ir/opcodes.h"

namespace Dynarmic::A64 {

namespace {

constexpr u32 kHostAtomicSvc = 0x10000;  // outside the 16-bit SVC immediate range

bool HostAtomic(TranslatorVisitor& v) {
    v.ir.SetPC(v.ir.Imm64(v.ir.current_location->PC() + 4));
    v.ir.CallSupervisor(kHostAtomicSvc);
    v.ir.SetTerm(IR::Term::CheckHalt{IR::Term::ReturnToDispatch{}});
    return false;
}

}  // namespace

// Arm ARM FCMP/FCMPE (scalar), FPCompare and FPUnpack. Build operands for
// Dynarmic's FPCompare32 without quieting an sNaN during FP conversion.
// Only order, equality and NaN class matter here. Extending the exponent
// from E to (E << 3) | 7 keeps finite magnitudes ordered, maps 31 to 255
// and lets half subnormals compare as ordinary numbers even with FPCR.FZ.
// The quiet/signaling payload bit retains its position below the exponent.
IR::U32 IPAHalfComparisonOperand(TranslatorVisitor& v, Vec reg) {
    auto& ir = v.ir;
    const auto bits = ir.ZeroExtendHalfToWord(v.V_scalar(16, reg));
    const auto sign_exponent = ir.LogicalShiftLeft(ir.And(bits, ir.Imm32(0xfc00)), ir.Imm8(16));
    const auto fraction = ir.LogicalShiftLeft(ir.And(bits, ir.Imm32(0x03ff)), ir.Imm8(13));
    const auto encoded = ir.Or(ir.Or(sign_exponent, ir.Imm32(7u << 23)), fraction);
    // Both signed zeros compare equal. FPUnpack also treats half subnormals
    // as zero when FZ16 is set, without an input denormal exception.
    const auto magnitude = ir.And(bits, ir.Imm32(ir.current_location->FPCR().FZ16() ? 0x7c00 : 0x7fff));
    const auto nonzero_mask = ir.ArithmeticShiftRight(ir.Sub(ir.Imm32(0), magnitude), ir.Imm8(31));
    return ir.And(encoded, nonzero_mask);
}

// Mixed-sign dot products from FEAT_I8MM. The indexed group can be in
// the high D even when only two sums are written.
bool TranslatorVisitor::USDOT_vec(bool Q, Vec Vm, Vec Vn, Vec Vd) {
    V(Q ? 128 : 64, Vd, ir.IpaDotProduct(ir.GetQ(Vd), ir.GetQ(Vn), ir.GetQ(Vm), false, true));
    return true;
}

bool TranslatorVisitor::USDOT_element(bool Q, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    const auto m = ir.VectorBroadcastElement(32, ir.GetQ(concatenate(M, Vmlo).ZeroExtend<Vec>()), concatenate(H, L).ZeroExtend());
    V(Q ? 128 : 64, Vd, ir.IpaDotProduct(ir.GetQ(Vd), ir.GetQ(Vn), m, false, true));
    return true;
}

bool TranslatorVisitor::SUDOT_element(bool Q, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    const auto m = ir.VectorBroadcastElement(32, ir.GetQ(concatenate(M, Vmlo).ZeroExtend<Vec>()), concatenate(H, L).ZeroExtend());
    V(Q ? 128 : 64, Vd, ir.IpaDotProduct(ir.GetQ(Vd), ir.GetQ(Vn), m, true, false));
    return true;
}

// --- FEAT_FP16 data processing (ARMv8.2) ------------------------------------
// Every operation runs on the host (IpaFPHalf / IpaFPVectorHalf in
// emit_x64_floating_point.cpp); the numbering below is the host's.
namespace {
enum : u8 {
    kHalfAdd, kHalfSub, kHalfMul, kHalfDiv, kHalfMax, kHalfMin, kHalfMaxNum, kHalfMinNum,
    kHalfMulX, kHalfAbd, kHalfNMul, kHalfSqrt, kHalfCmEq, kHalfCmGe, kHalfCmGt, kHalfAcGe, kHalfAcGt,
    kHalfFromS16, kHalfFromU16,
    kHalfToS16N, kHalfToS16P, kHalfToS16M, kHalfToS16Z, kHalfToS16A,
    kHalfToU16N, kHalfToU16P, kHalfToU16M, kHalfToU16Z, kHalfToU16A,
    kHalfMlal, kHalfMlsl, kBFloatConvert,
};
constexpr u8 kHalfPairwise = 0x20, kHalfReduce = 0x40, kHalfEightLanes = 0x80;

IR::U16 HalfScalar(TranslatorVisitor& v, Vec reg) { return IR::U16{v.V_scalar(16, reg)}; }

bool HalfVector(TranslatorVisitor& v, bool Q, u8 op, const IR::U128& a, const IR::U128& b, Vec Vd) {
    const size_t datasize = Q ? 128 : 64;
    v.V(datasize, Vd, v.ir.IpaFPVectorHalf(a, b, static_cast<u8>(op | (Q ? kHalfEightLanes : 0))));
    return true;
}

bool HalfVector(TranslatorVisitor& v, bool Q, u8 op, Vec Vm, Vec Vn, Vec Vd) {
    const size_t datasize = Q ? 128 : 64;
    return HalfVector(v, Q, op, v.V(datasize, Vn), v.V(datasize, Vm), Vd);
}

// Scalar compare with zero: op(Vn, 0), or op(0, Vn) for LE and LT.
bool HalfScalarZero(TranslatorVisitor& v, u8 op, bool swap, Vec Vn, Vec Vd) {
    const IR::U16 a = HalfScalar(v, Vn), zero = v.ir.Imm16(0);
    v.V_scalar(16, Vd, swap ? v.ir.IpaFPHalf(zero, a, op) : v.ir.IpaFPHalf(a, zero, op));
    return true;
}

bool HalfVectorZero(TranslatorVisitor& v, bool Q, u8 op, bool swap, Vec Vn, Vec Vd) {
    const IR::U128 a = v.V(Q ? 128 : 64, Vn), zero = v.ir.ZeroVector();
    return swap ? HalfVector(v, Q, op, zero, a, Vd) : HalfVector(v, Q, op, a, zero, Vd);
}

bool HalfPair(TranslatorVisitor& v, u8 op, Vec Vn, Vec Vd) {
    const IR::U128 n = v.V(128, Vn);
    const IR::U16 a{v.ir.VectorGetElement(16, n, 0)}, b{v.ir.VectorGetElement(16, n, 1)};
    v.V_scalar(16, Vd, v.ir.IpaFPHalf(a, b, op));
    return true;
}

bool HalfReduce(TranslatorVisitor& v, bool Q, u8 op, Vec Vn, Vec Vd) {
    const IR::U128 result = v.ir.IpaFPVectorHalf(v.V(Q ? 128 : 64, Vn), v.ir.ZeroVector(),
                                                 static_cast<u8>(op | kHalfReduce | (Q ? kHalfEightLanes : 0)));
    v.V_scalar(16, Vd, IR::U16{v.ir.VectorGetElement(16, result, 0)});
    return true;
}

// By element: index H:L:M of V0-V15 (Vmlo).
bool HalfElementScalar(TranslatorVisitor& v, u8 op, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    const size_t index = concatenate(H, L, M).ZeroExtend();
    const IR::U16 element{v.ir.VectorGetElement(16, v.V(128, Vmlo.ZeroExtend<Vec>()), index)};
    v.V_scalar(16, Vd, v.ir.IpaFPHalf(HalfScalar(v, Vn), element, op));
    return true;
}

bool HalfElementVector(TranslatorVisitor& v, bool Q, u8 op, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    const size_t index = concatenate(H, L, M).ZeroExtend();
    const IR::U128 m = v.V(H == 1 ? 128 : 64, Vmlo.ZeroExtend<Vec>());
    const IR::U128 operand2 = Q ? v.ir.VectorBroadcastElement(16, m, index) : v.ir.VectorBroadcastElementLower(16, m, index);
    return HalfVector(v, Q, op, v.V(Q ? 128 : 64, Vn), operand2, Vd);
}

// Vpart[reg, part] of width 32 (Q = 0) or 64 (Q = 1), in the low bits.
IR::U128 HalfPart(TranslatorVisitor& v, bool Q, bool upper, Vec reg) {
    const size_t width = Q ? 64 : 32;
    return v.ir.ZeroExtendToQuad(v.ir.VectorGetElement(width, v.V(128, reg), upper ? 1 : 0));
}

// FMLAL{2} / FMLSL{2} (FEAT_FHM): Vd.2S/4S + Vpart[n, part] * (Vpart[m,
// part] or Vm.H[index]), each single lane FPMulAddH on the host. The host
// takes the first factors in lanes 0-3 of its second operand and the second
// factors in lanes 4-7.
bool HalfWidening(TranslatorVisitor& v, bool Q, bool sz, u8 op, bool upper, const IR::U128& factors2, Vec Vn, Vec Vd) {
    if (sz) return v.UnallocatedEncoding();
    const size_t datasize = Q ? 128 : 64;
    const IR::U128 factors = v.ir.VectorInterleaveLower(64, HalfPart(v, Q, upper, Vn), factors2);
    v.V(datasize, Vd, v.ir.IpaFPVectorHalf(v.V(datasize, Vd), factors, static_cast<u8>(op | (Q ? kHalfEightLanes : 0))));
    return true;
}

bool HalfWideningVector(TranslatorVisitor& v, bool Q, bool sz, u8 op, bool upper, Vec Vm, Vec Vn, Vec Vd) {
    return HalfWidening(v, Q, sz, op, upper, HalfPart(v, Q, upper, Vm), Vn, Vd);
}

bool HalfWideningElement(TranslatorVisitor& v, bool Q, bool sz, u8 op, bool upper, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    const size_t index = concatenate(H, L, M).ZeroExtend();
    return HalfWidening(v, Q, sz, op, upper, v.ir.VectorBroadcastElement(16, v.V(128, Vmlo.ZeroExtend<Vec>()), index), Vn, Vd);
}

// SQRSHL / UQRSHL: a shift by SInt(Vm<7:0>) per element. Left shifts do not
// round and right shifts cannot saturate, so lanes with a negative shift take
// SRSHL / URSHL and the others SQSHL / UQSHL (which also sets FPSR.QC).
IR::U128 SaturatingRoundingShift(TranslatorVisitor& v, size_t esize, const IR::U128& a, const IR::U128& b, bool is_signed) {
    auto& ir = v.ir;
    const IR::U128 left = is_signed ? ir.VectorSignedSaturatedShiftLeft(esize, a, b) : ir.VectorUnsignedSaturatedShiftLeft(esize, a, b);
    const IR::U128 right = is_signed ? ir.VectorRoundingShiftLeftSigned(esize, a, b) : ir.VectorRoundingShiftLeftUnsigned(esize, a, b);
    const IR::U128 low_byte = esize == 8 ? b : ir.VectorLogicalShiftLeft(esize, b, static_cast<u8>(esize - 8));
    const IR::U128 negative = ir.VectorArithmeticShiftRight(esize, low_byte, static_cast<u8>(esize - 1));
    return ir.VectorOr(ir.VectorAnd(negative, right), ir.VectorAndNot(left, negative));
}

bool SaturatingRoundingShiftVector(TranslatorVisitor& v, bool Q, Imm<2> size, Vec Vm, Vec Vn, Vec Vd, bool is_signed) {
    if (size == 0b11 && !Q) return v.ReservedValue();
    const size_t esize = 8 << size.ZeroExtend();
    const size_t datasize = Q ? 128 : 64;
    v.V(datasize, Vd, SaturatingRoundingShift(v, esize, v.V(datasize, Vn), v.V(datasize, Vm), is_signed));
    return true;
}

bool SaturatingRoundingShiftScalar(TranslatorVisitor& v, Imm<2> size, Vec Vm, Vec Vn, Vec Vd, bool is_signed) {
    const size_t esize = 8 << size.ZeroExtend();
    const IR::U128 a = v.ir.ZeroExtendToQuad(v.ir.VectorGetElement(esize, v.V(128, Vn), 0));
    const IR::U128 b = v.ir.ZeroExtendToQuad(v.ir.VectorGetElement(esize, v.V(128, Vm), 0));
    const IR::U128 result = SaturatingRoundingShift(v, esize, a, b, is_signed);
    v.V(128, Vd, v.ir.ZeroExtendToQuad(v.ir.VectorGetElement(esize, result, 0)));
    return true;
}
}  // namespace

// Entry points for the scalar forms dynarmic decodes itself (patched in by
// scripts/patch_dynarmic.py where those translators refuse 16-bit data).
bool IPAHalfScalar(TranslatorVisitor& v, u8 op, Vec Vm, Vec Vn, Vec Vd) {
    v.V_scalar(16, Vd, v.ir.IpaFPHalf(HalfScalar(v, Vn), HalfScalar(v, Vm), op));
    return true;
}

bool IPAHalfSelect(TranslatorVisitor& v, Cond cond, Vec Vm, Vec Vn, Vec Vd) {
    const IR::U32 a = v.ir.ZeroExtendHalfToWord(HalfScalar(v, Vn));
    const IR::U32 b = v.ir.ZeroExtendHalfToWord(HalfScalar(v, Vm));
    v.V_scalar(16, Vd, v.ir.LeastSignificantHalf(v.ir.ConditionalSelect(cond, a, b)));
    return true;
}

bool IPAFixedToHalf(TranslatorVisitor& v, size_t intsize, bool is_unsigned, size_t fbits, Reg Rn, Vec Vd) {
    const IR::U32U64 intval = v.X(intsize, Rn);
    const IR::U64 wide = intsize == 64 ? IR::U64{intval}
                         : is_unsigned ? v.ir.ZeroExtendWordToLong(IR::U32{intval})
                                       : v.ir.SignExtendWordToLong(IR::U32{intval});
    v.V_scalar(16, Vd, v.ir.IpaFPFixedToHalf(wide, static_cast<u8>(fbits), is_unsigned));
    return true;
}

// SCVTF, UCVTF, FCVTZS and FCVTZU (fixed-point) on half elements: the scalar
// Hd, Hn, #fbits and the vector 4H/8H forms of the shift by immediate group
// (immh = 001x, fbits = 32 - immh:immb, 1 to 16), which dynarmic leaves
// reserved. To fixed-point truncates (FPToFixed with FPRounding_ZERO); from
// fixed-point is FixedToFP with the FPCR rounding, one element at a time.
bool IPAHalfFixedScalar(TranslatorVisitor& v, size_t fbits, bool is_unsigned, bool to_fixed, Vec Vn, Vec Vd) {
    const IR::U16 operand = HalfScalar(v, Vn);
    if (to_fixed) {
        v.V_scalar(16, Vd, is_unsigned ? v.ir.FPToFixedU16(operand, fbits, FP::RoundingMode::TowardsZero)
                                       : v.ir.FPToFixedS16(operand, fbits, FP::RoundingMode::TowardsZero));
        return true;
    }
    const IR::U64 wide = is_unsigned ? v.ir.ZeroExtendToLong(operand) : v.ir.SignExtendToLong(operand);
    v.V_scalar(16, Vd, v.ir.IpaFPFixedToHalf(wide, static_cast<u8>(fbits), is_unsigned));
    return true;
}

bool IPAHalfFixedVector(TranslatorVisitor& v, bool Q, size_t fbits, bool is_unsigned, bool to_fixed, Vec Vn, Vec Vd) {
    const size_t datasize = Q ? 128 : 64;
    const IR::U128 operand = v.V(datasize, Vn);
    if (to_fixed) {
        // The upper lanes of a 4H operand are zero, which converts to zero without an exception.
        v.V(datasize, Vd, is_unsigned ? v.ir.FPVectorToUnsignedFixed(16, operand, fbits, FP::RoundingMode::TowardsZero)
                                      : v.ir.FPVectorToSignedFixed(16, operand, fbits, FP::RoundingMode::TowardsZero));
        return true;
    }
    IR::U128 result = v.ir.ZeroVector();
    for (size_t i = 0; i < datasize / 16; ++i) {
        const IR::U16 element{v.ir.VectorGetElement(16, operand, i)};
        const IR::U64 wide = is_unsigned ? v.ir.ZeroExtendToLong(element) : v.ir.SignExtendToLong(element);
        result = v.ir.VectorSetElement(16, result, i, v.ir.IpaFPFixedToHalf(wide, static_cast<u8>(fbits), is_unsigned));
    }
    v.V(datasize, Vd, result);
    return true;
}

// Scalar three same FP16.
bool TranslatorVisitor::FMULX_vec_1(Vec Vm, Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfMulX, Vm, Vn, Vd); }
bool TranslatorVisitor::FCMGE_reg_1(Vec Vm, Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfCmGe, Vm, Vn, Vd); }
bool TranslatorVisitor::FCMGT_reg_1(Vec Vm, Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfCmGt, Vm, Vn, Vd); }
bool TranslatorVisitor::FACGE_1(Vec Vm, Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfAcGe, Vm, Vn, Vd); }
bool TranslatorVisitor::FACGT_1(Vec Vm, Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfAcGt, Vm, Vn, Vd); }
bool TranslatorVisitor::FABD_1(Vec Vm, Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfAbd, Vm, Vn, Vd); }

// Scalar pairwise FP16: the two halves of Vn.
bool TranslatorVisitor::FADDP_pair_1(Vec Vn, Vec Vd) { return HalfPair(*this, kHalfAdd, Vn, Vd); }
bool TranslatorVisitor::FMAXP_pair_1(Vec Vn, Vec Vd) { return HalfPair(*this, kHalfMax, Vn, Vd); }
bool TranslatorVisitor::FMINP_pair_1(Vec Vn, Vec Vd) { return HalfPair(*this, kHalfMin, Vn, Vd); }
bool TranslatorVisitor::FMAXNMP_pair_1(Vec Vn, Vec Vd) { return HalfPair(*this, kHalfMaxNum, Vn, Vd); }
bool TranslatorVisitor::FMINNMP_pair_1(Vec Vn, Vec Vd) { return HalfPair(*this, kHalfMinNum, Vn, Vd); }

// Scalar by element FP16.
bool TranslatorVisitor::FMUL_elt_1(Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfElementScalar(*this, kHalfMul, L, M, Vmlo, H, Vn, Vd);
}
bool TranslatorVisitor::FMULX_elt_1(Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfElementScalar(*this, kHalfMulX, L, M, Vmlo, H, Vn, Vd);
}

// Scalar two register misc FP16: compares with zero.
bool TranslatorVisitor::FCMGT_zero_1(Vec Vn, Vec Vd) { return HalfScalarZero(*this, kHalfCmGt, false, Vn, Vd); }
bool TranslatorVisitor::FCMGE_zero_1(Vec Vn, Vec Vd) { return HalfScalarZero(*this, kHalfCmGe, false, Vn, Vd); }
bool TranslatorVisitor::FCMLE_1(Vec Vn, Vec Vd) { return HalfScalarZero(*this, kHalfCmGe, true, Vn, Vd); }
bool TranslatorVisitor::FCMLT_1(Vec Vn, Vec Vd) { return HalfScalarZero(*this, kHalfCmGt, true, Vn, Vd); }

// Vector three same FP16.
bool TranslatorVisitor::FADD_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfAdd, Vm, Vn, Vd); }
bool TranslatorVisitor::FSUB_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfSub, Vm, Vn, Vd); }
bool TranslatorVisitor::FMUL_vec_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMul, Vm, Vn, Vd); }
bool TranslatorVisitor::FDIV_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfDiv, Vm, Vn, Vd); }
bool TranslatorVisitor::FMAX_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMax, Vm, Vn, Vd); }
bool TranslatorVisitor::FMIN_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMin, Vm, Vn, Vd); }
bool TranslatorVisitor::FMAXNM_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMaxNum, Vm, Vn, Vd); }
bool TranslatorVisitor::FMINNM_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMinNum, Vm, Vn, Vd); }
bool TranslatorVisitor::FMULX_vec_3(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMulX, Vm, Vn, Vd); }
bool TranslatorVisitor::FABD_3(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfAbd, Vm, Vn, Vd); }
bool TranslatorVisitor::FCMGE_reg_3(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfCmGe, Vm, Vn, Vd); }
bool TranslatorVisitor::FCMGT_reg_3(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfCmGt, Vm, Vn, Vd); }
bool TranslatorVisitor::FACGE_3(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfAcGe, Vm, Vn, Vd); }
bool TranslatorVisitor::FACGT_3(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfAcGt, Vm, Vn, Vd); }
bool TranslatorVisitor::FADDP_vec_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfAdd | kHalfPairwise, Vm, Vn, Vd); }
bool TranslatorVisitor::FMAXP_vec_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMax | kHalfPairwise, Vm, Vn, Vd); }
bool TranslatorVisitor::FMINP_vec_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMin | kHalfPairwise, Vm, Vn, Vd); }
bool TranslatorVisitor::FMAXNMP_vec_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMaxNum | kHalfPairwise, Vm, Vn, Vd); }
bool TranslatorVisitor::FMINNMP_vec_1(bool Q, Vec Vm, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfMinNum | kHalfPairwise, Vm, Vn, Vd); }

// Vector by element FP16.
bool TranslatorVisitor::FMUL_elt_3(bool Q, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfElementVector(*this, Q, kHalfMul, L, M, Vmlo, H, Vn, Vd);
}
bool TranslatorVisitor::FMULX_elt_3(bool Q, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfElementVector(*this, Q, kHalfMulX, L, M, Vmlo, H, Vn, Vd);
}

// Vector two register misc FP16.
bool TranslatorVisitor::FSQRT_1(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfSqrt, Vn, Vn, Vd); }
bool TranslatorVisitor::FCMGT_zero_3(bool Q, Vec Vn, Vec Vd) { return HalfVectorZero(*this, Q, kHalfCmGt, false, Vn, Vd); }
bool TranslatorVisitor::FCMGE_zero_3(bool Q, Vec Vn, Vec Vd) { return HalfVectorZero(*this, Q, kHalfCmGe, false, Vn, Vd); }
bool TranslatorVisitor::FCMLE_3(bool Q, Vec Vn, Vec Vd) { return HalfVectorZero(*this, Q, kHalfCmGe, true, Vn, Vd); }
bool TranslatorVisitor::FCMLT_3(bool Q, Vec Vn, Vec Vd) { return HalfVectorZero(*this, Q, kHalfCmGt, true, Vn, Vd); }

// Same-size conversions FP16: scalar (Hd) and vector.
bool TranslatorVisitor::SCVTF_int_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfFromS16, Vn, Vn, Vd); }
bool TranslatorVisitor::UCVTF_int_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfFromU16, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTNS_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToS16N, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTPS_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToS16P, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTMS_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToS16M, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTZS_int_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToS16Z, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTAS_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToS16A, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTNU_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToU16N, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTPU_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToU16P, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTMU_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToU16M, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTZU_int_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToU16Z, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTAU_1(Vec Vn, Vec Vd) { return IPAHalfScalar(*this, kHalfToU16A, Vn, Vn, Vd); }
bool TranslatorVisitor::SCVTF_int_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfFromS16, Vn, Vn, Vd); }
bool TranslatorVisitor::UCVTF_int_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfFromU16, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTNS_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToS16N, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTPS_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToS16P, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTMS_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToS16M, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTZS_int_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToS16Z, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTAS_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToS16A, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTNU_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToU16N, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTPU_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToU16P, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTMU_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToU16M, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTZU_int_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToU16Z, Vn, Vn, Vd); }
bool TranslatorVisitor::FCVTAU_3(bool Q, Vec Vn, Vec Vd) { return HalfVector(*this, Q, kHalfToU16A, Vn, Vn, Vd); }

// Across lanes FP16.
bool TranslatorVisitor::FMAXV_1(bool Q, Vec Vn, Vec Vd) { return HalfReduce(*this, Q, kHalfMax, Vn, Vd); }
bool TranslatorVisitor::FMINV_1(bool Q, Vec Vn, Vec Vd) { return HalfReduce(*this, Q, kHalfMin, Vn, Vd); }
bool TranslatorVisitor::FMAXNMV_1(bool Q, Vec Vn, Vec Vd) { return HalfReduce(*this, Q, kHalfMaxNum, Vn, Vd); }
bool TranslatorVisitor::FMINNMV_1(bool Q, Vec Vn, Vec Vd) { return HalfReduce(*this, Q, kHalfMinNum, Vn, Vd); }

// --- FEAT_FHM: FMLAL, FMLAL2, FMLSL, FMLSL2 --------------------------------------
bool TranslatorVisitor::FMLAL_vec_1(bool Q, bool sz, Vec Vm, Vec Vn, Vec Vd) { return HalfWideningVector(*this, Q, sz, kHalfMlal, false, Vm, Vn, Vd); }
bool TranslatorVisitor::FMLSL_vec_1(bool Q, bool sz, Vec Vm, Vec Vn, Vec Vd) { return HalfWideningVector(*this, Q, sz, kHalfMlsl, false, Vm, Vn, Vd); }
bool TranslatorVisitor::FMLAL_vec_2(bool Q, bool sz, Vec Vm, Vec Vn, Vec Vd) { return HalfWideningVector(*this, Q, sz, kHalfMlal, true, Vm, Vn, Vd); }
bool TranslatorVisitor::FMLSL_vec_2(bool Q, bool sz, Vec Vm, Vec Vn, Vec Vd) { return HalfWideningVector(*this, Q, sz, kHalfMlsl, true, Vm, Vn, Vd); }
bool TranslatorVisitor::FMLAL_elt_1(bool Q, bool sz, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfWideningElement(*this, Q, sz, kHalfMlal, false, L, M, Vmlo, H, Vn, Vd);
}
bool TranslatorVisitor::FMLAL_elt_2(bool Q, bool sz, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfWideningElement(*this, Q, sz, kHalfMlal, true, L, M, Vmlo, H, Vn, Vd);
}
bool TranslatorVisitor::FMLSL_elt_1(bool Q, bool sz, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfWideningElement(*this, Q, sz, kHalfMlsl, false, L, M, Vmlo, H, Vn, Vd);
}
bool TranslatorVisitor::FMLSL_elt_2(bool Q, bool sz, Imm<1> L, Imm<1> M, Imm<4> Vmlo, Imm<1> H, Vec Vn, Vec Vd) {
    return HalfWideningElement(*this, Q, sz, kHalfMlsl, true, L, M, Vmlo, H, Vn, Vd);
}

// --- FEAT_BF16: BFCVT Hd, Sn and BFCVTN{2} Vd.4H/8H, Vn.4S --------------------------
bool TranslatorVisitor::BFCVT(Vec Vn, Vec Vd) {
    const IR::U128 result = ir.IpaFPVectorHalf(ir.ZeroExtendToQuad(V_scalar(32, Vn)), ir.ZeroVector(), kBFloatConvert);
    V_scalar(16, Vd, IR::U16{ir.VectorGetElement(16, result, 0)});
    return true;
}

bool TranslatorVisitor::BFCVTN(bool Q, Vec Vn, Vec Vd) {
    const IR::U128 result = ir.IpaFPVectorHalf(V(128, Vn), ir.ZeroVector(), static_cast<u8>(kBFloatConvert | kHalfEightLanes));
    if (Q) V(128, Vd, ir.VectorInterleaveLower(64, V(128, Vd), result));  // BFCVTN2: upper half, lower kept
    else V(64, Vd, result);
    return true;
}

// --- SQRSHL / UQRSHL (scalar and vector) ----------------------------------------
bool TranslatorVisitor::SQRSHL_1(Imm<2> size, Vec Vm, Vec Vn, Vec Vd) { return SaturatingRoundingShiftScalar(*this, size, Vm, Vn, Vd, true); }
bool TranslatorVisitor::UQRSHL_1(Imm<2> size, Vec Vm, Vec Vn, Vec Vd) { return SaturatingRoundingShiftScalar(*this, size, Vm, Vn, Vd, false); }
bool TranslatorVisitor::SQRSHL_2(bool Q, Imm<2> size, Vec Vm, Vec Vn, Vec Vd) { return SaturatingRoundingShiftVector(*this, Q, size, Vm, Vn, Vd, true); }
bool TranslatorVisitor::UQRSHL_2(bool Q, Imm<2> size, Vec Vm, Vec Vn, Vec Vd) { return SaturatingRoundingShiftVector(*this, Q, size, Vm, Vn, Vd, false); }

// --- FJCVTZS Wd, Dn (ARMv8.3 FEAT_JSCVT) ----------------------------------------
// Arm ARM: (result, Z) = FPToFixedJS(Dn, FPCR); PSTATE.NZCV = '0':Z:'00';
// Wd = result. The conversion and its FPSR exceptions run on the host
// (IpaFPDoubleToJSInt32 in emit_x64_floating_point.cpp).
bool TranslatorVisitor::FJCVTZS(Vec Vn, Reg Rd) {
    const IR::U64 packed = ir.IpaFPDoubleToJSInt32(IR::U64{V_scalar(64, Vn)});
    X(32, Rd, ir.LeastSignificantWord(packed));
    const IR::U32 z = ir.LeastSignificantWord(IR::U64{ir.LogicalShiftRight(packed, ir.Imm8(32))});
    ir.SetNZCVRaw(IR::U32{ir.LogicalShiftLeft(z, ir.Imm8(30))});
    return true;
}

// --- PAC, data-processing forms: no-ops with PAC disabled -------------------
bool TranslatorVisitor::PACIA_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::PACIB_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTIA_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTIB_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::PACDA(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::PACDB(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTDA(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTDB(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::XPAC_1(bool, Reg) { return true; }

// Generic authentication code: any deterministic function of (Xn, Xm|SP)
// keeps "compute twice and compare" users consistent. Low 32 bits are zero.
bool TranslatorVisitor::PACGA(Reg Rm, Reg Rn, Reg Rd) {
    const IR::U64 n = X(64, Rn);
    const IR::U64 m = Rm == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rm));
    const IR::U64 h = ir.Eor(ir.Mul(n, ir.Imm64(0x9E3779B97F4A7C15ULL)), ir.Mul(m, ir.Imm64(0xC2B2AE3D27D4EB4FULL)));
    X(64, Rd, ir.And(h, ir.Imm64(0xFFFFFFFF00000000ULL)));
    return true;
}

// --- PAC branches ------------------------------------------------------------
bool TranslatorVisitor::BRA(bool, bool, Reg Rn, Reg) {
    ir.SetPC(X(64, Rn));
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::BLRA(bool, bool, Reg Rn, Reg) {
    const auto target = X(64, Rn);
    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));
    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::RETA(bool) {
    ir.SetPC(X(64, Reg::R30));
    ir.SetTerm(IR::Term::PopRSBHint{});
    return false;
}

// LDRAA/LDRAB Xt, [Xn|SP, #simm10*8]{!}
bool TranslatorVisitor::LDRA(bool, bool S, Imm<9> imm9, bool W, Reg Rn, Reg Rt) {
    if (W && Rn == Rt && Rn != Reg::R31) return UnpredictableInstruction();
    const s64 offset = concatenate(Imm<1>{S ? 1u : 0u}, imm9).SignExtend<s64>() << 3;
    const IR::U64 base = Rn == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rn));
    const IR::U64 address = ir.Add(base, ir.Imm64(static_cast<u64>(offset)));
    X(64, Rt, Mem(address, 8, IR::AccType::NORMAL));
    if (W) {
        if (Rn == Reg::SP) SP(64, address);
        else X(64, Rn, address);
    }
    return true;
}

// --- LDAPR{B,H} (RCpc load-acquire, ARMv8.3): an ordered load is at least as strong.
// Added as one decoder entry over all sizes (upstream's per-size entries lack the size field).
bool TranslatorVisitor::IPA_LDAPR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const size_t dbytes = size_t(1) << size;
    const size_t regsize = size == 3 ? 64 : 32;
    const IR::U64 address = Rn == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rn));
    const IR::UAny data = Mem(address, dbytes, IR::AccType::ORDERED);
    X(regsize, Rt, ZeroExtend(data, regsize));
    return true;
}

// --- MSR (immediate): user-visible PSTATE fields -------------------------
bool TranslatorVisitor::MSR_imm(Imm<3> op1, Imm<4>, Imm<3> op2) {
    const u32 a = op1.ZeroExtend(), b = op2.ZeroExtend();
    // DIT (3,2), SSBS (3,1), TCO (3,4): no timing/speculation/tag state is emulated.
    if (a == 3 && (b == 1 || b == 2 || b == 4)) return true;
    return InterpretThisInstruction();
}

// --- LSE atomics ---------------------------------------------------------------
namespace {

IR::U64 AtomicAddress(TranslatorVisitor& v, Reg Rn) {
    return Rn == Reg::SP ? IR::U64(v.SP(64)) : IR::U64(v.X(64, Rn));
}

bool AtomicRMW(TranslatorVisitor& v, size_t bits, Reg Rs, Reg Rn, Reg Rt, u8 op) {
    const IR::U64 address = AtomicAddress(v, Rn);
    const IR::UAny old = v.ir.AtomicRMW(bits, address, v.X(bits, Rs), op);
    const size_t regsize = bits == 64 ? 64 : 32;
    v.X(regsize, Rt, v.ZeroExtend(old, regsize));
    return true;
}

bool AtomicCAS(TranslatorVisitor& v, size_t bits, Reg Rs, Reg Rn, Reg Rt) {
    const IR::U64 address = AtomicAddress(v, Rn);
    const IR::UAny old = v.ir.AtomicCAS(bits, address, v.X(bits, Rs), v.X(bits, Rt));
    const size_t regsize = bits == 64 ? 64 : 32;
    v.X(regsize, Rs, v.ZeroExtend(old, regsize));
    return true;
}

}  // namespace

bool TranslatorVisitor::CASP(bool, bool, Reg, bool, Reg, Reg) { return HostAtomic(*this); }
bool TranslatorVisitor::CASB(bool, Reg Rs, bool, Reg Rn, Reg Rt) { return AtomicCAS(*this, 8, Rs, Rn, Rt); }
bool TranslatorVisitor::CASH(bool, Reg Rs, bool, Reg Rn, Reg Rt) { return AtomicCAS(*this, 16, Rs, Rn, Rt); }
bool TranslatorVisitor::CAS(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt) { return AtomicCAS(*this, sz ? 64 : 32, Rs, Rn, Rt); }

#define IPA_LSE(name, op) \
    bool TranslatorVisitor::name##B(bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicRMW(*this, 8, Rs, Rn, Rt, IR::op); } \
    bool TranslatorVisitor::name##H(bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicRMW(*this, 16, Rs, Rn, Rt, IR::op); } \
    bool TranslatorVisitor::name(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicRMW(*this, sz ? 64 : 32, Rs, Rn, Rt, IR::op); }
IPA_LSE(LDADD, IpaAtomicAdd)
IPA_LSE(LDCLR, IpaAtomicClr)
IPA_LSE(LDEOR, IpaAtomicEor)
IPA_LSE(LDSET, IpaAtomicSet)
IPA_LSE(LDSMAX, IpaAtomicSMax)
IPA_LSE(LDSMIN, IpaAtomicSMin)
IPA_LSE(LDUMAX, IpaAtomicUMax)
IPA_LSE(LDUMIN, IpaAtomicUMin)
IPA_LSE(SWP, IpaAtomicSwp)
#undef IPA_LSE

}  // namespace Dynarmic::A64
