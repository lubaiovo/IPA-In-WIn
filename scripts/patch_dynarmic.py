"""Applies the ipa-runner extensions to .build/native-deps/dynarmic-a41c380.

Idempotent. Changes:
  1. decoder/a64.inc: enable the PAC, LSE and MSR (immediate) entries that are
     commented out upstream (hint-space PAC forms stay with HINT = NOP).
     Build the A64 decoder table by enumerating matching indices.
  2. translate/impl/system.cpp: MRS of CNTVCT_EL0, CNTVCTSS_EL0 and the Apple
     counter registers S3_4_C15_C10_5/6 read the same counter as CNTPCT_EL0.
  3. Copies native/dynarmic_ext/ipa_a64_ext.cpp into the translator and adds it
     to dynarmic's CMake source list.
  4. Routes scalar half-precision FCMP/FCMPE through the extended translator,
     and the other scalar FP16 data processing dynarmic refuses (FADD, FMUL,
     FDIV, FSQRT, FCSEL, SCVTF/UCVTF ...) to ipa_a64_ext.cpp, which also
     implements the vector FP16 forms enabled in the decoder.
  5. Adds IR opcodes and inline x64 code for the LSE atomics, loads acquire with
     a plain move and drops the host fence of one-direction DMBs.
  6. Replaces the per-Jit code cache with code shared by all threads of a process
     that can be stored on disk (native/dynarmic_ext/shared_code_patch.py).
  7. Copies native/dynarmic_ext/superblocks over the result: blocks that go on
     after conditional branches, host flags from compare to branch, rarely used
     code apart from the rest. These are complete files; edit them there and in
     the tree alike. Checked by tests/verify_translator.py.
Run scripts/build_native.ps1 afterwards. To undo, re-extract the pristine
archive from .build/native-deps/dl/.
"""
from __future__ import annotations

import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = ROOT / ".build" / "native-deps" / "dynarmic-a41c380" / "src" / "dynarmic"
EXT = ROOT / "native" / "dynarmic_ext" / "ipa_a64_ext.cpp"
MARK = "ipa-runner patch"

ENABLE = [
    "XPAC_1", "PACIA_1", "PACIB_1", "AUTIA_1", "AUTIB_1", "PACDA", "PACDB", "AUTDA", "AUTDB", "PACGA",
    "BLRA", "BRA", "RETA", "LDRA", "MSR_imm",
    "CASP", "CASB", "CASH", "CAS",
    "FJCVTZS",
    # FEAT_FP16 (ipa_a64_ext.cpp)
    "FMULX_vec_1", "FCMGE_reg_1", "FCMGT_reg_1", "FACGE_1", "FACGT_1", "FABD_1",
    "FADDP_pair_1", "FMAXP_pair_1", "FMINP_pair_1", "FMAXNMP_pair_1", "FMINNMP_pair_1",
    "FMUL_elt_1", "FMULX_elt_1", "FCMGT_zero_1", "FCMGE_zero_1", "FCMLE_1", "FCMLT_1",
    "FADD_1", "FSUB_1", "FMUL_vec_1", "FDIV_1", "FMAX_1", "FMIN_1", "FMAXNM_1", "FMINNM_1",
    "FMULX_vec_3", "FABD_3", "FCMGE_reg_3", "FCMGT_reg_3", "FACGE_3", "FACGT_3",
    "FADDP_vec_1", "FMAXP_vec_1", "FMINP_vec_1", "FMAXNMP_vec_1", "FMINNMP_vec_1",
    "FMUL_elt_3", "FMULX_elt_3", "FSQRT_1", "FCMGT_zero_3", "FCMGE_zero_3", "FCMLE_3", "FCMLT_3",
    "FMAXV_1", "FMINV_1", "FMAXNMV_1", "FMINNMV_1",
    "SCVTF_int_1", "UCVTF_int_1", "SCVTF_int_3", "UCVTF_int_3",
    "FCVTNS_1", "FCVTPS_1", "FCVTMS_1", "FCVTZS_int_1", "FCVTAS_1",
    "FCVTNU_1", "FCVTPU_1", "FCVTMU_1", "FCVTZU_int_1", "FCVTAU_1",
    "FCVTNS_3", "FCVTPS_3", "FCVTMS_3", "FCVTZS_int_3", "FCVTAS_3",
    "FCVTNU_3", "FCVTPU_3", "FCVTMU_3", "FCVTZU_int_3", "FCVTAU_3",
    # FEAT_FHM, FEAT_BF16 conversions, SQRSHL/UQRSHL (ipa_a64_ext.cpp)
    "FMLAL_vec_1", "FMLSL_vec_1", "FMLAL_vec_2", "FMLSL_vec_2",
    "FMLAL_elt_1", "FMLAL_elt_2", "FMLSL_elt_1", "FMLSL_elt_2",
    "BFCVT", "BFCVTN",
    "SQRSHL_1", "UQRSHL_1", "SQRSHL_2", "UQRSHL_2",
    *[f"{op}{size}" for op in ("LDADD", "LDCLR", "LDEOR", "LDSET", "LDSMAX", "LDSMIN", "LDUMAX", "LDUMIN", "SWP")
      for size in ("B", "H", "")],
]

MRS_CASES = f"""    // {MARK}: virtual counter and Apple counter registers read the host counter.
    case static_cast<SystemRegisterEncoding>(0b11'1110'011'010'0000):  // CNTVCT_EL0
    case static_cast<SystemRegisterEncoding>(0b11'1110'011'110'0000):  // CNTVCTSS_EL0
    case static_cast<SystemRegisterEncoding>(0b11'1111'100'101'1010):  // S3_4_C15_C10_5
    case static_cast<SystemRegisterEncoding>(0b11'1111'100'110'1010):  // S3_4_C15_C10_6
        X(64, Rt, ir.GetCNTPCT());
        return true;
    case static_cast<SystemRegisterEncoding>(0b11'0100'011'101'0010):  // DIT: data-independent timing is off
        X(64, Rt, ir.Imm64(0));
        return true;
"""


def patch_decoder() -> int:
    # GetDecodeTable scans every matcher for each of 4096 buckets. Only
    # copy the matching entries into their final, owning vectors.
    header = DYN / "frontend" / "A64" / "decoder" / "a64.h"
    text = header.read_text(encoding="utf-8")
    old, new = "for (auto matcher : list)", "for (const auto& matcher : list)"
    if new not in text:
        if text.count(old) != 1:
            sys.exit("unexpected A64 decode table builder")
        header.write_text(text.replace(old, new), encoding="utf-8")

    path = DYN / "frontend" / "A64" / "decoder" / "a64.inc"
    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
    enabled = 0
    for i, line in enumerate(lines):
        m = re.match(r"//INST\((\w+),", line)
        if m and m.group(1) in ENABLE:
            lines[i] = line[2:]
            enabled += 1
    if enabled:
        path.write_text("".join(lines), encoding="utf-8")
    present = sum(1 for l in lines if re.match(r"INST\((\w+),", l) and re.match(r"INST\((\w+),", l).group(1) in ENABLE)
    if present != len(ENABLE):
        sys.exit(f"decoder: expected {len(ENABLE)} enabled entries, found {present}")
    table = path.with_suffix(".h")
    text = table.read_text(encoding="utf-8")
    if "const size_t wildcards" not in text:
        start = text.index("    for (size_t i = 0; i < table.size(); ++i) {")
        end = text.index("    return table;", start)
        table.write_text(text[:start] + """    // Keep matcher priority in every bucket. Only the unmasked index
    // bits vary, so enumerate their subsets instead of copying each
    // matcher (including its std::function) for all 4096 buckets.
    for (const auto& matcher : list) {
        const size_t expect = detail::ToFastLookupIndex(matcher.GetExpected());
        const size_t wildcards = (table.size() - 1) & ~detail::ToFastLookupIndex(matcher.GetMask());
        for (size_t bits = wildcards;; bits = (bits - 1) & wildcards) {
            table[expect | bits].push_back(matcher);
            if (!bits) break;
        }
    }
""" + text[end:], encoding="utf-8")
    return enabled


def patch_mrs() -> bool:
    path = DYN / "frontend" / "A64" / "translate" / "impl" / "system.cpp"
    text = path.read_text(encoding="utf-8")
    if "CNTVCT_EL0" in text and "DIT: data-independent" in text:
        return False
    if MARK in text:  # older patch without the DIT case: add just that case
        dit = MRS_CASES[MRS_CASES.index("    case static_cast<SystemRegisterEncoding>(0b11'0100"):]
        anchor = "    case SystemRegisterEncoding::CTR_EL0:\n"
        text = text.replace(anchor, dit + anchor, 1)
        path.write_text(text, encoding="utf-8")
        return True
    anchor = "    case SystemRegisterEncoding::CTR_EL0:\n        X(32, Rt, ir.GetCTR());"
    if text.count(anchor) != 1:
        sys.exit("system.cpp: MRS anchor not found")
    text = text.replace(anchor, MRS_CASES + anchor)
    path.write_text(text, encoding="utf-8")
    return True


def patch_ldapr() -> bool:
    """One LDAPR entry for all sizes (upstream LDAPR/LDAPRB/LDAPRH lack the size field)."""
    inc = DYN / "frontend" / "A64" / "decoder" / "a64.inc"
    hdr = DYN / "frontend" / "A64" / "translate" / "impl" / "impl.h"
    text, header = inc.read_text(encoding="utf-8"), hdr.read_text(encoding="utf-8")
    if "IPA_LDAPR" in text and "IPA_LDAPR" in header:
        return False
    anchor = "//INST(LDAPR,"
    line = 'INST(IPA_LDAPR,              "LDAPR (all sizes)",                         "zz11100010111111110000nnnnnttttt")\n'
    idx = text.index(anchor)
    text = text[:idx] + line + text[idx:]
    decl_anchor = "    bool LDAPR(Reg Rn, Reg Rt);\n"
    if header.count(decl_anchor) != 1:
        sys.exit("impl.h: LDAPR declaration not found")
    header = header.replace(decl_anchor, decl_anchor + "    bool IPA_LDAPR(Imm<2> sz, Reg Rn, Reg Rt);  // " + MARK + "\n")
    inc.write_text(text, encoding="utf-8")
    hdr.write_text(header, encoding="utf-8")
    return True


# Put callers and small IR helpers in the same translation unit so MSVC
# can inline across the frontend, passes and register allocation without
# requiring link-time code generation in every executable using dynarmic.
TRANSLATION_GROUP = """
# ipa-runner: inline the IR helpers in the hot parts of the translator.
if(MSVC AND "x86_64" IN_LIST ARCHITECTURE AND NOT DYNARMIC_MULTIARCH_BUILD)
    set(translation_sources
        common/memory_pool.cpp
        ir/basic_block.cpp ir/ir_emitter.cpp ir/microinstruction.cpp
        ir/opcodes.cpp ir/type.cpp ir/value.cpp
        ir/opt/dead_code_elimination_pass.cpp
        ir/opt/a64_get_set_elimination_pass.cpp
        frontend/A64/a64_ir_emitter.cpp
        backend/x64/hostloc.cpp backend/x64/reg_alloc.cpp
        backend/x64/emit_x64_data_processing.cpp
        backend/x64/a64_emit_x64_memory.cpp
    )
    # Make each .cpp an explicit input even with localized /showIncludes.
    set(translation_unit "${CMAKE_CURRENT_BINARY_DIR}/translation.cpp")
    set(translation_includes "")
    foreach(src IN LISTS translation_sources)
        string(APPEND translation_includes "#include \\"dynarmic/${src}\\"\\n")
    endforeach()
    file(GENERATE OUTPUT "${translation_unit}" CONTENT "${translation_includes}")
    set_source_files_properties(${translation_sources} PROPERTIES HEADER_FILE_ONLY ON)
    list(TRANSFORM translation_sources PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
    set_source_files_properties("${translation_unit}" PROPERTIES OBJECT_DEPENDS "${translation_sources}")
    target_sources(dynarmic PRIVATE "${translation_unit}")
endif()
"""


def patch_ir_pool() -> None:
    # Pool sizes are instruction counts, not byte counts. Most A64 blocks
    # fit in a small slab. Longer blocks keep the normal growth path.
    path = DYN / "ir" / "basic_block.cpp"
    text = path.read_text(encoding="utf-8")
    old = "std::make_unique<Common::Pool>(sizeof(Inst), 4096)"
    new = "std::make_unique<Common::Pool>(sizeof(Inst), 128)"
    if new not in text:
        if text.count(old) != 1:
            sys.exit("unexpected IR instruction pool")
        path.write_text(text.replace(old, new), encoding="utf-8")


def install_ext() -> bool:
    dst = DYN / "frontend" / "A64" / "translate" / "impl" / "ipa_a64_ext.cpp"
    if not dst.exists() or dst.read_bytes() != EXT.read_bytes():
        shutil.copyfile(EXT, dst)
    cmake = DYN / "CMakeLists.txt"
    text = cmake.read_text(encoding="utf-8")
    entry = "frontend/A64/translate/impl/ipa_a64_ext.cpp"
    # A localized /showIncludes leaves Ninja without any header dependency
    # (`ninja -t deps` lists none), and a stale object then disagrees with
    # the others about a structure. Any header edit rebuilds the library.
    dependency = """
# ipa-runner: explicit header inputs.
file(GLOB_RECURSE ipa_headers CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.h" "${CMAKE_CURRENT_SOURCE_DIR}/*.inc")
get_target_property(ipa_sources dynarmic SOURCES)
list(FILTER ipa_sources INCLUDE REGEX "\\\\.cpp$")
set_property(SOURCE ${ipa_sources} APPEND PROPERTY OBJECT_DEPENDS "${ipa_headers}")
"""
    updated = text if TRANSLATION_GROUP in text else text + TRANSLATION_GROUP
    if dependency not in updated:
        updated += dependency
    if entry in updated:
        if updated != text:
            cmake.write_text(updated, encoding="utf-8")
        return False
    text = updated
    anchor = "        frontend/A64/translate/impl/impl.cpp\n"
    if text.count(anchor) != 1:
        sys.exit("dynarmic CMakeLists.txt: anchor not found")
    text = text.replace(anchor, anchor + f"        {entry}\n")
    cmake.write_text(text, encoding="utf-8")
    return True


def patch_user_data_tbi() -> bool:
    # xnu-10002.81.5 osfmk/arm64/proc_reg.h: the iPhone TCR has TBI0
    # and TBID0. Strip only the top byte of a data access at translation,
    # before fastmem and the exclusive monitor; keep the base register intact.
    path = DYN / "frontend/A64/a64_ir_emitter.cpp"
    text = path.read_text(encoding="utf-8")
    operand = "ImmCurrentLocationDescriptor(), vaddr,"
    masked = "ImmCurrentLocationDescriptor(), And(vaddr, Imm64(0x00ffffffffffffffULL)),"
    if text.count(masked) == 20 and operand not in text:
        return False
    if text.count(operand) != 20:
        sys.exit("A64 IR emitter: expected 20 ordinary/exclusive data accesses")
    path.write_text(text.replace(operand, masked), encoding="utf-8")
    return True


def patch_half_compare() -> bool:
    path = DYN / "frontend/A64/translate/impl/floating_point_compare.cpp"
    text = path.read_text(encoding="utf-8")
    if "IPAHalfComparisonOperand" in text:
        return False
    guard = "    if (!datasize || *datasize == 16) {"
    namespace = "namespace Dynarmic::A64 {\n"
    if text.count(guard) != 1 or text.count(namespace) != 1:
        sys.exit("floating_point_compare.cpp: expected FCMP/FCMPE translator")
    text = text.replace(namespace, namespace + "IR::U32 IPAHalfComparisonOperand(TranslatorVisitor&, Vec);\n")
    text = text.replace(guard, """    if (datasize && *datasize == 16) {
        const auto lhs = IPAHalfComparisonOperand(v, Vn);
        const auto rhs = cmp_with_zero ? v.ir.Imm32(0) : IPAHalfComparisonOperand(v, Vm);
        v.ir.SetNZCV(v.ir.FPCompare(lhs, rhs, exc_on_qnan));
        return true;
    }
    if (!datasize) {""")
    path.write_text(text, encoding="utf-8")
    return True


HALF_DECLS = """// ipa-runner patch: FEAT_FP16 (ipa_a64_ext.cpp)
bool IPAHalfScalar(TranslatorVisitor&, u8, Vec, Vec, Vec);
bool IPAHalfSelect(TranslatorVisitor&, Cond, Vec, Vec, Vec);
bool IPAFixedToHalf(TranslatorVisitor&, size_t, bool, size_t, Reg, Vec);
"""
# file, function, text in the function to replace, its replacement. The
# operation numbers are ipa_a64_ext.cpp's (add 0, sub 1, mul 2, div 3, max 4,
# min 5, maxnm 6, minnm 7, nmul 10, sqrt 11).
_GUARD = "    const auto datasize = FPGetDataSize(type);\n"
HALF_ROUTES = [
    *[("floating_point_data_processing_two_register.cpp", name, _GUARD,
       _GUARD + f"    if (datasize && *datasize == 16) return IPAHalfScalar(*this, {op}, Vm, Vn, Vd);  // ipa-runner patch\n")
      for name, op in (("FMUL_float", 2), ("FDIV_float", 3), ("FADD_float", 0), ("FSUB_float", 1), ("FMAX_float", 4),
                       ("FMIN_float", 5), ("FMAXNM_float", 6), ("FMINNM_float", 7), ("FNMUL_float", 10))],
    ("floating_point_data_processing_one_register.cpp", "FSQRT_float", _GUARD,
     _GUARD + "    if (datasize && *datasize == 16) return IPAHalfScalar(*this, 11, Vn, Vn, Vd);  // ipa-runner patch\n"),
    ("floating_point_conditional_select.cpp", "FCSEL_float", _GUARD,
     _GUARD + "    if (datasize && *datasize == 16) return IPAHalfSelect(*this, cond, Vm, Vn, Vd);  // ipa-runner patch\n"),
    *[("floating_point_conversion_integer.cpp", name, "    const auto fltsize = FPGetDataSize(type);\n",
       "    const auto fltsize = FPGetDataSize(type);\n"
       f"    if (fltsize && *fltsize == 16) return IPAFixedToHalf(*this, intsize, {flag}, 0, Rn, Vd);  // ipa-runner patch\n")
      for name, flag in (("SCVTF_float_int", "false"), ("UCVTF_float_int", "true"))],
    *[("floating_point_conversion_fixed_point.cpp", name, "    if (!fltsize || *fltsize == 16) {\n",
       "    if (!fltsize) {  // ipa-runner patch: FP16 below\n")
      for name in ("SCVTF_float_fix", "UCVTF_float_fix")],
    *[("floating_point_conversion_fixed_point.cpp", name, "    const u8 fracbits = 64 - scale.ZeroExtend<u8>();\n",
       "    const u8 fracbits = 64 - scale.ZeroExtend<u8>();\n"
       f"    if (*fltsize == 16) return IPAFixedToHalf(*this, intsize, {flag}, fracbits, Rn, Vd);  // ipa-runner patch\n")
      for name, flag in (("SCVTF_float_fix", "false"), ("UCVTF_float_fix", "true"))],
]


def patch_half_arith() -> int:
    """Routes the scalar FP16 forms dynarmic refuses to ipa_a64_ext.cpp."""
    changed = 0
    impl = DYN / "frontend/A64/translate/impl"
    for file in sorted({route[0] for route in HALF_ROUTES}):
        path = impl / file
        text = path.read_text(encoding="utf-8")
        if "IPAHalfScalar(TranslatorVisitor&" in text:
            continue
        namespace = "namespace Dynarmic::A64 {\n"
        if text.count(namespace) != 1:
            sys.exit(f"{file}: expected one A64 namespace")
        text = text.replace(namespace, namespace + "\n" + HALF_DECLS)
        for _, name, old, new in (route for route in HALF_ROUTES if route[0] == file):
            start = text.find(f"bool TranslatorVisitor::{name}(")
            end = text.find("\n}\n", start)
            if start < 0 or end < 0 or text.count(old, start, end) != 1:
                sys.exit(f"{file}: {name}: anchor not found: {old.strip()}")
            body = text[start:end].replace(old, new, 1)
            text = text[:start] + body + text[end:]
        path.write_text(text, encoding="utf-8")
        changed += 1
    return changed


HALF_FIXED_DECLS = """// ipa-runner patch: FEAT_FP16 fixed-point conversions (ipa_a64_ext.cpp)
bool IPAHalfFixedScalar(TranslatorVisitor&, size_t, bool, bool, Vec, Vec);
bool IPAHalfFixedVector(TranslatorVisitor&, bool, size_t, bool, bool, Vec, Vec);
"""
# file, the refusal of immh = 001x in its fixed-point conversion, the replacement.
HALF_FIXED_ROUTES = [
    ("simd_scalar_shift_by_immediate.cpp",
     """    // TODO: We currently don't handle FP16, so bail like the ARM reference manual allows.
    if ((immh_value & 0b1110) == 0b0010) {
        return v.ReservedValue();
    }
""",
     """    if ((immh_value & 0b1110) == 0b0010) {  // ipa-runner patch: FEAT_FP16
        return IPAHalfFixedScalar(v, 32 - concatenate(immh, immb).ZeroExtend(), sign == Signedness::Unsigned,
                                  direction == FloatConversionDirection::FloatToFixed, Vn, Vd);
    }
"""),
    ("simd_shift_by_immediate.cpp",
     """    if (immh == 0b0001 || immh == 0b0010 || immh == 0b0011) {
        return v.ReservedValue();
    }
""",
     """    if (immh == 0b0010 || immh == 0b0011) {  // ipa-runner patch: FEAT_FP16
        return IPAHalfFixedVector(v, Q, 32 - concatenate(immh, immb).ZeroExtend(), signedness == Signedness::Unsigned,
                                  direction == FloatConversionDirection::FloatToFixed, Vn, Vd);
    }
    if (immh == 0b0001) {
        return v.ReservedValue();
    }
"""),
]


def patch_half_fixed() -> int:
    """Routes SCVTF/UCVTF/FCVTZS/FCVTZU (fixed-point) on half elements to ipa_a64_ext.cpp."""
    changed = 0
    for file, old, new in HALF_FIXED_ROUTES:
        path = DYN / "frontend/A64/translate/impl" / file
        text = path.read_text(encoding="utf-8")
        if "IPAHalfFixed" in text:
            continue
        namespace = "namespace Dynarmic::A64 {\n"
        if text.count(namespace) != 1 or text.count(old) != 1:
            sys.exit(f"{file}: expected the fixed-point conversion that refuses half elements")
        text = text.replace(namespace, namespace + HALF_FIXED_DECLS).replace(old, new)
        path.write_text(text, encoding="utf-8")
        changed += 1
    return changed


def patch_unsigned_fixed() -> bool:
    """FPToFixed to an unsigned integer: a negative value that rounds to zero is inexact, not invalid."""
    path = DYN / "common/fp/op/FPToFixed.cpp"
    text = path.read_text(encoding="utf-8")
    if MARK in text:
        return False
    early = """    if (sign && unsigned_) {
        FPProcessException(FPExc::InvalidOp, fpcr, fpsr);
        return 0;
    }

"""
    rounded = """    if (round_up) {
        int_result++;
    }
"""
    if text.count(early) != 1 or text.count(rounded) != 1:
        sys.exit("FPToFixed.cpp: expected the early refusal of negative values")
    text = text.replace(early, "").replace(rounded, rounded + f"""
    // {MARK}: Arm ARM FPToFixed rounds first and saturates after (SatQ), so
    // a negative value is invalid for an unsigned result unless it rounds to
    // zero, which is inexact. With exponent >= 0 the magnitude is 2^62 or more.
    if (sign && unsigned_) {{
        FPProcessException(exponent >= 0 || int_result != 0 ? FPExc::InvalidOp : FPExc::Inexact, fpcr, fpsr);
        return 0;
    }}
""")
    path.write_text(text, encoding="utf-8")
    return True


def patch_half_scalar_equal() -> bool:
    """FCMEQ Hd, Hn, Hm compares lane 0 alone: a signalling NaN in the lanes above raises nothing."""
    path = DYN / "frontend/A64/translate/impl/simd_scalar_three_same.cpp"
    text = path.read_text(encoding="utf-8")
    old = """bool TranslatorVisitor::FCMEQ_reg_1(Vec Vm, Vec Vn, Vec Vd) {
    const IR::U128 lhs = V(128, Vn);
    const IR::U128 rhs = V(128, Vm);
"""
    new = f"""bool TranslatorVisitor::FCMEQ_reg_1(Vec Vm, Vec Vn, Vec Vd) {{
    // {MARK}: the lanes above the operands are zero, which compare equal in silence.
    const IR::U128 lhs = ir.ZeroExtendToQuad(V_scalar(16, Vn));
    const IR::U128 rhs = ir.ZeroExtendToQuad(V_scalar(16, Vm));
"""
    if new in text:
        return False
    if text.count(old) != 1:
        sys.exit("simd_scalar_three_same.cpp: expected FCMEQ_reg_1 over whole registers")
    path.write_text(text.replace(old, new), encoding="utf-8")
    return True


def patch_short_divide() -> bool:
    """FDIV on a 64-bit vector (2S): the absent upper lanes divide by one. They read as zero, and 0/0 is invalid."""
    path = DYN / "frontend/A64/translate/impl/simd_three_same.cpp"
    text = path.read_text(encoding="utf-8")
    old = """    const IR::U128 operand1 = V(datasize, Vn);
    const IR::U128 operand2 = V(datasize, Vm);
    IR::U128 result = ir.FPVectorDiv(esize, operand1, operand2);
"""
    new = f"""    const IR::U128 operand1 = V(datasize, Vn);
    // {MARK}: the absent upper lanes of a 64-bit vector read as zero, and 0/0
    // would set FPSR.IOC; they divide by one instead, which raises nothing.
    const IR::U128 operand2 = Q ? V(128, Vm) : ir.VectorSetElement(64, V(64, Vm), 1, ir.Imm64(0x3f8000003f800000));
    IR::U128 result = ir.FPVectorDiv(esize, operand1, operand2);
"""
    if new in text:
        return False
    if text.count(old) != 1:
        sys.exit("simd_three_same.cpp: expected FDIV_2 over whole registers")
    path.write_text(text.replace(old, new), encoding="utf-8")
    return True


def replace_once(path: Path, old: str, new: str, done: str) -> bool:
    text = path.read_text(encoding="utf-8")
    if done in text:
        return False
    if text.count(old) != 1:
        sys.exit(f"{path.name}: anchor not found: {old.strip()[:60]}")
    path.write_text(text.replace(old, new), encoding="utf-8")
    return True


def install_atomic_emitter() -> int:
    target = DYN / "backend/x64/ipa_a64_atomics.inc"
    source = ROOT / "native/dynarmic_ext/ipa_a64_atomics.inc"
    if target.exists() and target.read_bytes() == source.read_bytes():
        return 0
    shutil.copyfile(source, target)
    (target.parent / "a64_emit_x64_memory.cpp").touch()
    return 1


def patch_inline_atomics() -> int:
    """LSE atomics as IR instructions (native/dynarmic_ext/ipa_a64_atomics.inc)."""
    changed = 0
    # Decoder: capture the size bit of the word/doubleword forms.
    inc = DYN / "frontend/A64/decoder/a64.inc"
    text = inc.read_text(encoding="utf-8")
    sized = re.sub(r'(?m)^(INST\((?:LDADD|LDCLR|LDEOR|LDSET|LDSMAX|LDSMIN|LDUMAX|LDUMIN|SWP),.*")1-111000AR1', r"\g<1>1z111000AR1", text)
    if sized != text:
        inc.write_text(sized, encoding="utf-8")
        changed += 1
    hdr = DYN / "frontend/A64/translate/impl/impl.h"
    text = hdr.read_text(encoding="utf-8")
    sized = re.sub(r"(?m)^(    bool (?:LDADD|LDCLR|LDEOR|LDSET|LDSMAX|LDSMIN|LDUMAX|LDUMIN|SWP)\()bool A,", r"\g<1>bool sz, bool A,", text)
    if sized != text:
        hdr.write_text(sized, encoding="utf-8")
        changed += 1
    # IR opcodes: (location, vaddr, operand, operation) and (location, vaddr, expected, desired) -> old value.
    opcodes = "".join(f"A64OPC(AtomicRMW{n}, U{n}, U64, U64, U{n}, U8)\nA64OPC(AtomicCAS{n}, U{n}, U64, U64, U{n}, U{n})\n" for n in (8, 16, 32, 64))
    changed += replace_once(DYN / "ir/opcodes.inc", "// A64 Memory access\n", "// A64 Memory access\n" + opcodes, "A64OPC(AtomicRMW8,")
    changed += replace_once(DYN / "ir/opcodes.h", "enum class Opcode {",
        "// " + MARK + ": operation operand of the A64AtomicRMW opcodes.\n"
        "enum IpaAtomicOperation : u8 {\n    IpaAtomicAdd, IpaAtomicClr, IpaAtomicEor, IpaAtomicSet, IpaAtomicSMax, IpaAtomicSMin,\n"
        "    IpaAtomicUMax, IpaAtomicUMin, IpaAtomicSwp\n};\n\nenum class Opcode {", "IpaAtomicOperation")
    cases = "".join(f"    case Opcode::A64AtomicRMW{n}:\n    case Opcode::A64AtomicCAS{n}:\n" for n in (8, 16, 32, 64))
    changed += replace_once(DYN / "ir/microinstruction.cpp", "    case Opcode::A64WriteMemory8:\n",
                            cases + "    case Opcode::A64WriteMemory8:\n", "A64AtomicRMW8")
    anchor = "    IR::U32 ExclusiveWriteMemory128(const IR::U64& vaddr, const IR::U128& value, IR::AccType acc_type);\n"
    changed += replace_once(DYN / "frontend/A64/a64_ir_emitter.h", anchor, anchor +
        "    IR::UAny AtomicRMW(size_t bitsize, const IR::U64& vaddr, const IR::UAny& operand, u8 operation);  // " + MARK + "\n"
        "    IR::UAny AtomicCAS(size_t bitsize, const IR::U64& vaddr, const IR::UAny& expected, const IR::UAny& desired);\n", "AtomicRMW")
    def emitter(name: str, third: str, fourth: str, fourth_value: str) -> str:
        rows = "".join(f"    case {n}: return Inst<IR::U{n}>(Opcode::A64{name}{n}, ImmCurrentLocationDescriptor(), address, IR::U{n}{{{third}}}, "
                       + (f"IR::U{n}{{{fourth_value}}}" if name == "AtomicCAS" else fourth_value) + ");\n" for n in (8, 16, 32))
        last = f"IR::U64{{{fourth_value}}}" if name == "AtomicCAS" else fourth_value
        return (f"IR::UAny IREmitter::{name}(size_t bitsize, const IR::U64& vaddr, const IR::UAny& {third}, {fourth}) {{\n"
                "    const IR::U64 address = And(vaddr, Imm64(0x00ffffffffffffffULL));\n    switch (bitsize) {\n" + rows +
                f"    default: return Inst<IR::U64>(Opcode::A64{name}64, ImmCurrentLocationDescriptor(), address, IR::U64{{{third}}}, {last});\n    }}\n}}\n\n")
    anchor = "IR::U32 IREmitter::GetW(Reg reg) {"
    body = (emitter("AtomicRMW", "operand", "u8 operation", "Imm8(operation)") +
            emitter("AtomicCAS", "expected", "const IR::UAny& desired", "desired"))
    changed += replace_once(DYN / "frontend/A64/a64_ir_emitter.cpp", anchor, body + anchor, "IREmitter::AtomicRMW")
    # Emitter.
    memory = DYN / "backend/x64/a64_emit_x64_memory.cpp"
    changed += install_atomic_emitter()
    anchor = "}  // namespace Dynarmic::Backend::X64"
    changed += replace_once(memory, anchor, '#include "dynarmic/backend/x64/ipa_a64_atomics.inc"  // ' + MARK + "\n\n" + anchor,
                            "ipa_a64_atomics.inc")
    anchor = '#include "dynarmic/backend/x64/perf_map.h"\n'
    changed += replace_once(memory, anchor, anchor + '#include "dynarmic/common/atomic.h"\n#include "dynarmic/interface/halt_reason.h"\n#include "dynarmic/ir/opcodes.h"\n',
                            'dynarmic/ir/opcodes.h')
    anchor = "    // Memory access helpers\n"
    changed += replace_once(DYN / "backend/x64/a64_emit_x64.h", anchor, anchor +
        "    template<std::size_t bitsize>\n    void EmitAtomicRMW(A64EmitContext& ctx, IR::Inst* inst);\n"
        "    template<std::size_t bitsize>\n    void EmitAtomicCAS(A64EmitContext& ctx, IR::Inst* inst);\n", "EmitAtomicRMW")
    return changed


def patch_host_ordering() -> int:
    """x86-TSO already provides acquire loads, load-load, load-store and store-store order.
    Store-release stays a locked exchange, so LDAR after STLR remains ordered; DMB LD/ST
    need no host instruction. A locked RMW load would also demand write permission."""
    changed = replace_once(DYN / "backend/x64/emit_x64_memory.h",
        "const void* EmitReadMemoryMov(BlockOfCode& code, int value_idx, const Xbyak::RegExp& addr, bool ordered) {\n    if (ordered) {",
        "const void* EmitReadMemoryMov(BlockOfCode& code, int value_idx, const Xbyak::RegExp& addr, bool ordered) {\n"
        "    if (ordered && bitsize == 128) {  // " + MARK + ": mov is a load-acquire on x64", "mov is a load-acquire")
    changed += replace_once(DYN / "frontend/A64/translate/impl/system.cpp",
        "bool TranslatorVisitor::DMB(Imm<4> /*CRm*/) {\n    ir.DataMemoryBarrier();",
        "bool TranslatorVisitor::DMB(Imm<4> CRm) {\n    // " + MARK + ": CRm<1:0> 01 = LD, 10 = ST.\n"
        "    const u32 types = CRm.ZeroExtend() & 3;\n    if (types == 1 || types == 2) return true;\n    ir.DataMemoryBarrier();",
        "CRm<1:0> 01 = LD")
    return changed


def patch_block_hook() -> int:
    """Report emitted blocks to the profiler instead of formatting perf-map names."""
    return replace_once(DYN / "backend/x64/emit_x64.cpp",
        "    PerfMapRegister(entrypoint, code.getCurr(), LocationDescriptorToFriendlyName(descriptor));\n",
        "    if (const auto hook = ipa_block_hook.load(std::memory_order_relaxed)) hook(entrypoint, code.getCurr(), descriptor.Value());  // " + MARK + "\n",
        "ipa_block_hook.load") + replace_once(DYN / "backend/x64/emit_x64.cpp",
        "namespace Dynarmic::Backend::X64 {\n",
        "#include <atomic>\nextern \"C\" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;\n"
        "std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook{nullptr};\n\nnamespace Dynarmic::Backend::X64 {\n",
        'extern "C" std::atomic')


def patch_windows_unwind() -> int:
    """Match GenRunCode's stack frame and reserve shadow space in the exception thunk."""
    path = DYN / "backend/x64/exception_handler_windows.cpp"
    changed = replace_once(path, '#include "dynarmic/backend/x64/block_of_code.h"',
        '#include "dynarmic/backend/x64/block_of_code.h"\n#include "dynarmic/backend/x64/stack_layout.h"',
        'dynarmic/backend/x64/stack_layout.h')
    changed += replace_once(path, "static_cast<USHORT>(frame_offset / 16)",
        "static_cast<USHORT>((frame_offset + sizeof(StackLayout)) / 16)", "frame_offset + sizeof(StackLayout)")
    changed += replace_once(path, "alloc_large(19, 0xC8);      // +00C  48 81 EC C8 00 00 00        sub     rsp,0C8h",
        "// GenRunCode passes the spill frame to ABI_PushCalleeSaveRegistersAndAdjustStack.\n"
        "    alloc_large(19, 0xC8 + sizeof(StackLayout));", "0xC8 + sizeof(StackLayout)")
    for op in ("sub", "add"):
        changed += replace_once(path, f"code.{op}(code.rsp, 8);", f"code.{op}(code.rsp, 8 + 32);",
                                f"code.{op}(code.rsp, 8 + 32);")
    return changed


def patch_shared_code() -> int:
    sys.path.insert(0, str(ROOT / "native/dynarmic_ext"))
    import shared_code_patch
    return shared_code_patch.apply(DYN, ROOT / "native/dynarmic_ext")


def patch_exclusive_versions() -> int:
    """Step 8: LDXR and STXR without one lock for the whole process (exclusive_versions)."""
    sys.path.insert(0, str(ROOT / "native/dynarmic_ext"))
    import shared_code_patch
    return shared_code_patch.exclusive_versions(DYN)


def copy_shared_code() -> int:
    """The files of step 6 that are ours alone; the superblock files have the rest of it."""
    changed = 0
    for name, target in (("a64_interface.cpp", "backend/x64"), ("ipa_shared_code.h", "interface/A64"),
                         ("ipa_a64_atomics.inc", "backend/x64")):
        source = ROOT / "native/dynarmic_ext" / name
        if (DYN / target / name).read_bytes() != source.read_bytes():
            shutil.copyfile(source, DYN / target / name)
            changed += 1
    return changed


def install_superblocks() -> int:
    source = ROOT / "native" / "dynarmic_ext" / "superblocks"
    changed = int(replace_once(DYN / "interface/A64/config.h",
        "    // Reads through these callbacks may not be aligned.",
        """    // Read executable words for the persistent block hash, with the same permissions as MemoryReadCode.
    virtual bool MemoryReadCodeWords(VAddr address, std::uint32_t* out, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const auto word = MemoryReadCode(address + i * sizeof(*out));
            if (!word) return false;
            out[i] = *word;
        }
        return true;
    }

    // Reads through these callbacks may not be aligned.""", "virtual bool MemoryReadCodeWords("))
    changed += int(replace_once(DYN / "interface/A64/config.h",
        "    bool silently_mirror_fastmem = true;\n",
        """    bool silently_mirror_fastmem = true;
    /// With silently_mirror_fastmem: this many bytes before and after the fastmem
    /// arena are reserved and fault on any access. An access may then add a constant
    /// of the instruction after the address was reduced to the arena, instead of before.
    size_t fastmem_guard = 0;
""", "size_t fastmem_guard = 0;"))
    # These shared emitters are outside the overlays. Keep their field
    # offsets relative to the same base as the A64-specific emitters.
    for name in ("callback.cpp", "emit_x64_memory.h", "emit_x64_saturation.cpp", "emit_x64_vector_saturation.cpp"):
        path = DYN / "backend" / "x64" / name
        text = path.read_text(encoding="utf-8")
        updated = text.replace("code.r15 + ", "code.State() + ").replace("r15 + ", "code.State() + ")
        if updated != text:
            path.write_text(updated, encoding="utf-8")
            changed += 1
    # Patch tools may leave backups next to the overlays.
    for file in sorted(f for f in source.rglob("*") if f.is_file() and f.suffix not in {".orig", ".rej"}):
        target = DYN / file.relative_to(source)
        if not target.exists() or target.read_bytes() != file.read_bytes():
            shutil.copyfile(file, target)
            changed += 1
    interface = EXT.parent / "a64_interface.cpp"
    target = DYN / "backend" / "x64" / "a64_interface.cpp"
    if target.read_bytes() != interface.read_bytes():
        shutil.copyfile(interface, target)
        changed += 1
    return changed


def main() -> None:
    if not DYN.exists():
        sys.exit(f"missing {DYN}")
    patch_ir_pool()
    print(f"Windows unwind and callback frame: {patch_windows_unwind()} edit(s)")
    # The complete files of step 7 contain the results of the steps before.
    if "IsSideExit" in (DYN / "ir" / "microinstruction.h").read_text(encoding="utf-8"):
        # Decoder entries and the extension source are not part of the
        # superblock files; both steps are idempotent, so refresh them too.
        print(f"decoder entries newly enabled: {patch_decoder()} (total wanted {len(ENABLE)})")
        print(f"extension source registered: {install_ext()} (file copied)")
        print(f"inline LSE emitter: {install_atomic_emitter()} file(s)")
        print(f"scalar FP16 arithmetic: {patch_half_arith()} file(s)")
        print(f"FP16 fixed-point conversions: {patch_half_fixed()} file(s)")
        print(f"FPToFixed of negative values to unsigned: {patch_unsigned_fixed()}")
        print(f"scalar FP16 equality on lane 0: {patch_half_scalar_equal()}")
        print(f"FDIV on 64-bit vectors: {patch_short_divide()}")
        print(f"code shared by threads and launches: {copy_shared_code()} file(s)")
        print(f"blocks with side exits: {install_superblocks()} file(s)")
        print(f"versions of exclusives: {patch_exclusive_versions()} file(s)")
        return
    print(f"decoder entries newly enabled: {patch_decoder()} (total wanted {len(ENABLE)})")
    print(f"MRS counter cases added: {patch_mrs()}")
    print(f"LDAPR entry added: {patch_ldapr()}")
    print(f"extension source registered: {install_ext()} (file copied)")
    print(f"EL0 top-byte ignore for data accesses: {patch_user_data_tbi()}")
    print(f"scalar FP16 compare: {patch_half_compare()}")
    print(f"scalar FP16 arithmetic: {patch_half_arith()} file(s)")
    print(f"FP16 fixed-point conversions: {patch_half_fixed()} file(s)")
    print(f"FPToFixed of negative values to unsigned: {patch_unsigned_fixed()}")
    print(f"scalar FP16 equality on lane 0: {patch_half_scalar_equal()}")
    print(f"FDIV on 64-bit vectors: {patch_short_divide()}")
    print(f"inline LSE atomics: {patch_inline_atomics()} file(s)")
    print(f"emitted block hook: {patch_block_hook()} file(s)")
    print(f"host memory ordering: {patch_host_ordering()} file(s)")
    print(f"code shared by threads and launches: {patch_shared_code()} file(s)")
    print(f"blocks with side exits: {install_superblocks()} file(s)")
    print(f"versions of exclusives: {patch_exclusive_versions()} file(s)")


if __name__ == "__main__":
    main()
