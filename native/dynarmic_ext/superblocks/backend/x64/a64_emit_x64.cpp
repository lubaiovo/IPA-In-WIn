// ipa-runner shared code
/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_emit_x64.h"

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <fmt/ranges.h>
#include <mcl/assert.hpp>
#include <mcl/scope_exit.hpp>
#include <mcl/stdint.hpp>
#include <mcl/type_traits/integer_of_size.hpp>

#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

#include <atomic>
#include <cstring>
#include <cstdlib>
extern "C" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

A64EmitContext::A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block)
        : EmitContext(reg_alloc, block), conf(conf) {}

A64::LocationDescriptor A64EmitContext::Location() const {
    return A64::LocationDescriptor{block.Location()};
}

bool A64EmitContext::IsSingleStep() const {
    return Location().SingleStepping();
}

FP::FPCR A64EmitContext::FPCR(bool fpcr_controlled) const {
    return fpcr_controlled ? Location().FPCR() : Location().FPCR().ASIMDStandardValue();
}

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, LinkFunction link, std::mutex* mutex)
        : EmitX64(code), trace_dispatch([] {
              const char* value = std::getenv("IPA_TRACE_DISPATCH");
              return value && std::strcmp(value, "1") == 0;
          }()), conf(conf), link(link), mutex(mutex) {
    ASSERT_MSG(code.HasHostFeature(HostFeature::SSE42), "SSE4.2 is required");
    GenMemory128Accessors();
    GenFastmemFallbacks();
    GenTerminalHandlers();
    code.PreludeComplete();

    exception_handler.SetFastmemCallback([this](u64 rip_) {
        return FastmemCallback(rip_);
    });
}

A64EmitX64::~A64EmitX64() = default;

/// BL and BLR write the return address to X30 and then push it as a
/// prediction: EmitPushRSB stores both from one constant.
static bool SetsLinkRegisterForPush(const IR::Inst& set, const IR::Inst& push) {
    return set.GetOpcode() == IR::Opcode::A64SetX && set.GetArg(0).GetA64RegRef() == A64::Reg::R30 && set.GetArg(1).IsImmediate()
        && push.GetOpcode() == IR::Opcode::PushRSB
        && A64::LocationDescriptor{IR::LocationDescriptor{push.GetArg(0).GetU64()}}.PC() == set.GetArg(1).GetU64();
}

/// Terminals that go to the function a PushRSB announced: they are emitted as host CALLs.
static bool IsCall(const IR::Terminal& terminal) {
    return boost::get<IR::Term::LinkBlock>(&terminal) || boost::get<IR::Term::LinkBlockFast>(&terminal)
        || boost::get<IR::Term::FastDispatchHint>(&terminal);
}

/// Instructions whose host code leaves the host flags alone.
static bool KeepsHostFlags(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::Void:
    case IR::Opcode::Identity:
    case IR::Opcode::A64GetW:
    case IR::Opcode::A64GetX:
    case IR::Opcode::A64GetS:
    case IR::Opcode::A64GetD:
    case IR::Opcode::A64GetQ:
    case IR::Opcode::A64GetSP:
    case IR::Opcode::A64SetW:
    case IR::Opcode::A64SetX:
    case IR::Opcode::A64SetS:
    case IR::Opcode::A64SetD:
    case IR::Opcode::A64SetQ:
    case IR::Opcode::A64SetSP:
    case IR::Opcode::A64SetNZCV:
    case IR::Opcode::A64ExitIf:
    case IR::Opcode::SelectIf32:
    case IR::Opcode::SelectIf64:
    case IR::Opcode::LeastSignificantWord:
    case IR::Opcode::ZeroExtendByteToWord:
    case IR::Opcode::ZeroExtendHalfToWord:
    case IR::Opcode::ZeroExtendByteToLong:
    case IR::Opcode::ZeroExtendHalfToLong:
    case IR::Opcode::ZeroExtendWordToLong:
        return true;
    default:
        return inst.IsSideExitStore();
    }
}

// CAS, lock release and key lookup: CMP followed by B.NE leaves a known NZCV
// on the success path. Pack the actual flags only on the unequal exit.
static void SplitMatchFlags(IR::Block& block, IR::Block::iterator flags) {
    using Op = IR::Opcode;
    if (flags->UseCount() != 2) return;
    auto set = std::next(flags);
    if (set == block.end() || set->GetOpcode() != Op::A64SetNZCV || set->GetArg(0).GetInst() != &*flags) return;
    auto branch = std::next(set);
    if (branch == block.end() || branch->GetOpcode() != Op::A64ExitIf ||
        branch->GetArg(0).GetCond() != IR::Cond::NE || branch->GetArg(1).GetInst() != &*flags) return;
    const auto* cmp = flags->GetArg(0).GetInst();
    if ((cmp->GetOpcode() != Op::Sub64 && cmp->GetOpcode() != Op::Sub32) ||
        !cmp->GetArg(2).IsImmediate() || !cmp->GetArg(2).GetU1()) return;
    const auto from_lookup = [](IR::Value value) {
        if (value.IsImmediate()) return false;
        const auto* source = value.GetInstRecursive();
        const auto op = source->GetOpcode();
        return op == Op::A64AtomicCAS64 || op == Op::A64AtomicCAS32 || op == Op::VectorGetElement64 ||
               (op == Op::A64AtomicRMW32 && source->GetArg(3).GetU8() == IR::IpaAtomicSwp);
    };
    if (!from_lookup(cmp->GetArg(0)) && !from_lookup(cmp->GetArg(1))) return;
    auto resume = std::next(branch);
    while (resume != block.end() && resume->IsSideExitStore()) ++resume;
    block.PrependNewInst(resume, Op::A64ExitSetNZCV, {IR::Value(&*flags)});
    block.PrependNewInst(resume, Op::A64SetNZCVRaw, {IR::Value(u32{0x60000000})});
    set->Invalidate();
}

// Fold only adjacent state reads used once, with nothing between the
// reads and the pack. Values forwarded within the block keep their GPRs.
static void FoldStorePair(IR::Block& block, IR::Value value) {
    using Op = IR::Opcode;
    if (value.IsImmediate() || value.GetInst()->GetOpcode() != Op::Pack2x64To1x128) return;
    auto pack = IR::Block::iterator(value.GetInst());
    if (pack == block.begin()) return;
    auto hi = std::prev(pack);
    if (hi == block.begin() || hi->GetOpcode() != Op::A64GetX || hi->UseCount() != 1) return;
    auto lo = std::prev(hi);
    if (lo->GetOpcode() != Op::A64GetX || lo->UseCount() != 1 ||
        pack->GetArg(0).IsImmediate() || pack->GetArg(0).GetInst() != &*lo ||
        pack->GetArg(1).IsImmediate() || pack->GetArg(1).GetInst() != &*hi) return;
    auto pair = block.PrependNewInst(pack, Op::A64GetXPair, {lo->GetArg(0), hi->GetArg(0)});
    pack->ReplaceUsesWith(IR::Value(&*pair));
    lo->Invalidate();
    hi->Invalidate();
}

// `LDR x1, [x0, #8]` was the sum, its low address bits, and the load: three
// instructions for each access, where the processor the code was written for
// needs one. The sum is not needed: the bits of the base are taken once,
// for all the accesses that go by it, and each adds its own constant in its
// host address. A base at the end of the window can now leave it by that
// constant, into memory that the embedder keeps reserved (fastmem_guard):
// that access faults, and its fallback gets the same sum.
void A64EmitX64::FoldAddresses(IR::Block& block, A64EmitContext& ctx) {
    using Op = IR::Opcode;
    if (!conf.fastmem_pointer || !conf.silently_mirror_fastmem || conf.check_halt_on_memory_access ||
        conf.fastmem_guard < 32 || !code.HasHostFeature(HostFeature::BMI2)) {
        return;
    }
    // The widest access is 16 bytes.
    const s64 limit = s64(conf.fastmem_guard) - 16;
    struct Base {
        IR::Inst* value;
        IR::Inst* masked;
    };
    boost::container::small_vector<Base, 4> bases;
    // The elimination pass leaves a second read of a register as an Identity of the first.
    const auto resolve = [](IR::Value value) {
        while (!value.IsImmediate() && value.GetInst()->GetOpcode() == Op::Identity) value = value.GetInst()->GetArg(0);
        return value;
    };
    for (auto iter = block.begin(); iter != block.end(); ++iter) {
        switch (iter->GetOpcode()) {
        case Op::A64SetX: {
            // The only use of a restored register is often the state
            // store. Keep it in its lane until that very store; in
            // particular do not move any state write across an access.
            const auto value = iter->GetArg(1);
            if (value.IsImmediate()) continue;
            auto* lane = value.GetInst();
            if (lane->GetOpcode() != Op::VectorGetElement64 || lane->UseCount() != 1 ||
                lane->GetArg(0).IsImmediate() || lane->GetArg(0).GetInst()->GetOpcode() != Op::A64ReadMemory128) continue;
            block.PrependNewInst(iter, Op::A64SetXFromPair, {iter->GetArg(0), lane->GetArg(0), lane->GetArg(1)});
            iter->Invalidate();
            lane->Invalidate();
            continue;
        }
        case Op::A64ReadMemory8:
        case Op::A64ReadMemory16:
        case Op::A64ReadMemory32:
        case Op::A64ReadMemory64:
        case Op::A64ReadMemory128:
        case Op::A64WriteMemory8:
        case Op::A64WriteMemory16:
        case Op::A64WriteMemory32:
        case Op::A64WriteMemory64:
        case Op::A64WriteMemory128:
            break;
        default:
            continue;
        }
        // One that kept faulting is a call with the address as the guest has it.
        if (!ShouldFastmem(ctx, &*iter)) continue;
        if (iter->GetOpcode() == Op::A64WriteMemory128) FoldStorePair(block, iter->GetArg(2));

        const IR::Value address = iter->GetArg(1);
        IR::Value base = resolve(address);
        u64 distance = 0;
        while (!base.IsImmediate()) {
            const IR::Inst* const sum = base.GetInst();
            const bool add = sum->GetOpcode() == Op::Add64, sub = sum->GetOpcode() == Op::Sub64;
            if ((!add && !sub) || !sum->GetArg(2).IsImmediate() || sum->GetArg(2).GetU1() != sub) break;
            if (sum->GetArg(1).IsImmediate()) {
                distance += add ? sum->GetArg(1).GetU64() : 0 - sum->GetArg(1).GetU64();
                base = resolve(sum->GetArg(0));
            } else if (add && sum->GetArg(0).IsImmediate()) {
                distance += sum->GetArg(0).GetU64();
                base = resolve(sum->GetArg(1));
            } else {
                break;
            }
        }
        if (base.IsImmediate() || s64(distance) < -limit || s64(distance) > limit) continue;

        IR::Inst* const value = base.GetInst();
        auto known = std::find_if(bases.begin(), bases.end(), [value](const Base& b) { return b.value == value; });
        if (known == bases.end()) {
            const auto masked = block.PrependNewInst(iter, Op::A64MaskAddress, {IR::Value(value)});
            bases.push_back({value, &*masked});
            known = std::prev(bases.end());
        }
        const auto displaced = block.PrependNewInst(iter, Op::A64Displace, {IR::Value(known->masked), IR::Value(distance)});
        iter->SetArg(1, IR::Value(&*displaced));
        // The sums that only this access needed.
        for (IR::Value old = address; !old.IsImmediate() && old.GetInst() != value && !old.GetInst()->HasUses();) {
            IR::Inst* const sum = old.GetInst();
            old = sum->GetOpcode() != Op::Identity && sum->GetArg(0).IsImmediate() ? sum->GetArg(1) : sum->GetArg(0);
            sum->Invalidate();
        }
    }
    // Most registers are read only to go by them: one instruction loads and masks.
    for (const auto& [value, masked] : bases) {
        const bool sp = value->GetOpcode() == Op::A64GetSP;
        if ((!sp && value->GetOpcode() != Op::A64GetX) || value->UseCount() != 1) continue;
        const IR::Block::iterator at{value};
        const auto loaded = sp ? block.PrependNewInst(at, Op::A64GetMaskedSP, {})
                               : block.PrependNewInst(at, Op::A64GetMaskedX, {value->GetArg(0)});
        masked->ReplaceUsesWith(IR::Value(&*loaded));
        value->Invalidate();
    }
}

void A64EmitX64::EmitA64GetMaskedX(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    code.bzhi(result, qword[code.State() + A64JitState::RegOffset(A64::RegNumber(inst->GetArg(0).GetA64RegRef()))], r14);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetMaskedSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    code.bzhi(result, qword[code.State() + offsetof(A64JitState, sp)], r14);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64MaskAddress(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 address = ctx.reg_alloc.UseGpr(args[0]);
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    code.bzhi(result, address, r14);  // r14b: number of address bits, set on entry
    ctx.reg_alloc.DefineValue(inst, result);
}

// The masked base itself: the access that reads this adds the constant, see EmitMemoryRead.
void A64EmitX64::EmitA64Displace(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.DefineValue(inst, args[0]);
}

/// Find comparisons whose NZCV never needs a packed register on the hot path.
static void FindFlagsOnly(IR::Block& block, A64EmitContext& ctx) {
    for (auto iter = block.begin(); iter != block.end(); ++iter) {
        if (iter->GetOpcode() != IR::Opcode::GetNZCVFromOp || !iter->HasUses()) continue;
        SplitMatchFlags(block, iter);
        const IR::Inst* const nzcv = &*iter;
        size_t uses = 0;
        const auto is_value = [&](const IR::Inst& inst, size_t arg) {
            const IR::Value value = inst.GetArg(arg);
            return !value.IsImmediate() && value.GetInst() == nzcv;
        };
        bool passed_le = false;
        auto next = std::next(iter);
        for (; next != block.end() && KeepsHostFlags(*next); ++next) {
            switch (next->GetOpcode()) {
            case IR::Opcode::A64ExitIf:
                if (is_value(*next, 1)) {
                    ++uses;
                    passed_le = passed_le || next->GetArg(0).GetCond() == IR::Cond::LE;
                }
                break;
            case IR::Opcode::SelectIf32:
            case IR::Opcode::SelectIf64: uses += is_value(*next, 3); break;
            case IR::Opcode::A64ExitSetNZCV: uses += is_value(*next, 0); break;
            default: break;
            }
            // The flags of another comparison are loaded into the host flags.
            if ((next->GetOpcode() == IR::Opcode::A64ExitIf && !is_value(*next, 1))
                || ((next->GetOpcode() == IR::Opcode::SelectIf32 || next->GetOpcode() == IR::Opcode::SelectIf64) && !is_value(*next, 3))) break;
        }
        // CMP #0 and ANDS cannot overflow. After a non-taken B.LE the
        // result is positive, with only C set for CMP, no bits for ANDS.
        // The branch's own stores above still use the actual host flags.
        if (passed_le && uses < nzcv->UseCount() && !nzcv->GetArg(0).IsImmediate()) {
            using Op = IR::Opcode;
            const auto* op = nzcv->GetArg(0).GetInst();
            const bool cmp = (op->GetOpcode() == Op::Sub32 || op->GetOpcode() == Op::Sub64) &&
                             op->GetArg(1).IsZero() && op->GetArg(2).IsUnsignedImmediate(1);
            if (!cmp && op->GetOpcode() != Op::And32 && op->GetOpcode() != Op::And64) continue;

            // Only later side-exit stores can use the constant. Other
            // consumers still need the ordinary packed value.
            const size_t before = ctx.constant_exit_flags.size();
            for (; next != block.end() && uses < nzcv->UseCount(); ++next) {
                if (next->GetOpcode() != Op::A64ExitSetNZCV || !is_value(*next, 0)) continue;
                ctx.constant_exit_flags.emplace_back(&*next, NZCV::ToX64(cmp ? 0x20000000 : 0));
                ++uses;
            }
            if (uses != nzcv->UseCount()) ctx.constant_exit_flags.resize(before);
        }
        if (uses == nzcv->UseCount()) ctx.flags_only.insert(nzcv);
    }
}

// UCOMI sets ZF/PF/CF to 111 for unordered. In particular, x86 ZF
// alone cannot implement ARM EQ. Use the original emitter for those cases.
struct FPCondition {
    u8 code;
    bool reverse;
};

static std::optional<FPCondition> DirectFPCondition(IR::Cond cond) {
    using C = IR::Cond;
    switch (cond) {
    case C::GT: return FPCondition{7, false}; // above
    case C::GE: return FPCondition{3, false}; // above or equal
    case C::LT: return FPCondition{2, false}; // below, including unordered
    case C::LE: return FPCondition{6, false}; // below or equal
    case C::VS: return FPCondition{10, false}; // parity (unordered)
    case C::VC: return FPCondition{11, false};
    case C::MI: case C::CC: return FPCondition{7, true};
    case C::LS: return FPCondition{3, true};
    case C::HI: return FPCondition{2, true};
    case C::PL: case C::CS: return FPCondition{6, true};
    default: return std::nullopt;
    }
}

void A64EmitX64::EmitFPCompare(A64EmitContext& ctx, IR::Inst* inst, bool single) {
    auto next = std::next(IR::Block::iterator(inst));
    for (; next != ctx.block.end() && KeepsHostFlags(*next); ++next) {
        const auto op = next->GetOpcode();
        const bool branch = op == IR::Opcode::A64ExitIf;
        if (!branch && op != IR::Opcode::SelectIf32 && op != IR::Opcode::SelectIf64) continue;
        const auto value = next->GetArg(branch ? 1 : 3);
        const auto condition = DirectFPCondition(next->GetArg(0).GetCond());
        if (value.IsImmediate() || value.GetInst() != inst || !condition) break;

        auto args = ctx.reg_alloc.GetArgumentInfo(inst);
        const auto lhs = ctx.reg_alloc.UseXmm(args[condition->reverse ? 1 : 0]);
        const auto rhs = ctx.reg_alloc.UseXmm(args[condition->reverse ? 0 : 1]);
        const bool signal_qnan = args[2].GetImmediateU1();
        if (single) {
            if (signal_qnan) code.comiss(lhs, rhs); else code.ucomiss(lhs, rhs);
        } else {
            if (signal_qnan) code.comisd(lhs, rhs); else code.ucomisd(lhs, rhs);
        }
        ctx.flags = {inst, false, &*next, condition->code};
        if (inst->UseCount() > 1) {
            // Preserve EFLAGS for the branch while producing the ordinary
            // packed NZCV value for state stores or subsequent consumers.
            const auto packed = ctx.reg_alloc.ScratchGpr().cvt32();
            code.mov(packed, condition->reverse ? 0x8000 : 0x0100);
            code.cmovb(packed, code.Constants().GetConstant(dword, condition->reverse ? 0x0100 : 0x8000));
            code.cmove(packed, code.Constants().GetConstant(dword, 0x4100));
            code.cmovp(packed, code.Constants().GetConstant(dword, 0x0101));
            ctx.reg_alloc.DefineValue(inst, packed.cvt64());
        }
        return;
    }
    if (single) EmitX64::EmitFPCompare32(ctx, inst);
    else EmitX64::EmitFPCompare64(ctx, inst);
}

/// A branch of the block goes back to its start.
static bool LoopsToItself(const IR::Block& block) {
    const u64 start = block.Location().Value();
    const auto terminal = block.GetTerminal();
    if (const auto* const link = boost::get<IR::Term::LinkBlock>(&terminal); link && link->next.Value() == start) return true;
    return std::any_of(block.begin(), block.end(), [start](const IR::Inst& inst) {
        size_t target;
        switch (inst.GetOpcode()) {
        case IR::Opcode::A64ExitIfFlags:
        case IR::Opcode::A64ExitIfZero32:
        case IR::Opcode::A64ExitIfZero64: target = 1; break;
        case IR::Opcode::A64ExitIf:
        case IR::Opcode::A64ExitIfBit32:
        case IR::Opcode::A64ExitIfBit64: target = 2; break;
        default: return false;
        }
        return inst.GetArg(target).GetU64() == start;
    });
}

/// What a block needs before its first host instruction to make that five bytes long,
/// or a no-op of five where it is not known. CoversEntryPatch looks at the result.
static size_t EntryPadding(const IR::Block& block, const BlockOfCode& code, bool trace_dispatch) {
    using Op = IR::Opcode;
    // MOV r, [r15 + disp8] has four bytes, without one (X30) three and with a disp32 seven.
    const auto load = [](size_t index) -> size_t {
        const s64 displacement = s64(A64JitState::RegOffset(index)) - s64(A64JitState::RegOffset(30));
        return !displacement ? 2 : displacement == s8(displacement) ? 1 : 0;
    };
    for (const auto& inst : block) {
        switch (inst.GetOpcode()) {
        case Op::Void: continue;
        case Op::A64GetX:
        case Op::A64GetW: return load(A64::RegNumber(inst.GetArg(0).GetA64RegRef()));
        case Op::A64GetSP: return 1;
        case Op::A64GetMaskedX:
        case Op::A64GetMaskedSP:
        case Op::A64GetXPair:
        case Op::A64GetS:
        case Op::A64GetD:
        case Op::A64GetQ: return 0;
        // A store of an immediate, or a load of one other than zero.
        case Op::A64SetX:
        case Op::A64SetW:
            // The link of a call may be left to the terminal (EmitPushRSB): it loads the same immediate.
            if (inst.GetArg(1).IsImmediate() && !trace_dispatch && !code.HasShortImmediate64(inst.GetArg(1).GetImmediateAsU64())) return 0;
            return 5;
        default: return 5;
        }
    }
    return 5;
}

/// The five bytes of a jump over `entry` leave no instruction boundary inside.
static bool CoversEntryPatch(const u8* p) {
    if (p[0] == 0x0F && p[1] == 0x1F && p[2] == 0x44) return true;  // the no-op
    if (p[0] == 0xC4) return true;  // three bytes of VEX, the opcode and the operand
    size_t length = 0;
    while (p[length] == 0x3E || p[length] == 0x66 || p[length] == 0xF3) ++length;
    const bool wide = (p[length] & 0xF8) == 0x48;
    if ((p[length] & 0xF0) == 0x40) ++length;
    const u8 opcode = p[length++];
    if ((opcode & 0xF8) == 0xB8) return length + (wide ? 8 : 4) >= 5;  // MOV r, imm
    size_t immediate = 0;
    switch (opcode) {
    case 0x0F: ++length; break;  // MOVAPS, MOVD and MOVQ
    case 0x8B: case 0x8D: break;
    case 0xFF: break;  // only with trace_dispatch: INC m
    case 0xC7: immediate = 4; break;  // also MOV r, simm32
    default: return false;
    }
    const u8 modrm = p[length++];
    if (modrm >> 6 == 3) return length + immediate >= 5;
    size_t displacement = modrm >> 6 == 1 ? 1 : modrm >> 6 == 2 ? 4 : 0;
    if ((modrm & 7) == 4) ++length;                         // SIB
    else if ((modrm & 0xC7) == 5) displacement = 4;         // RIP
    return length + displacement + immediate >= 5;
}

// Each deferred branch has just one user and a fixed rel32 encoding.
// The two regions share a non-moving buffer. Resolve before publication,
// under the emission lock. Unlike EmitLink these sites never change again.
static u32 DeferredBranch(BlockOfCode& code, std::initializer_list<u8> opcode) {
    for (u8 byte : opcode) code.db(byte);
    const u32 displacement = u32(code.getCurr() - code.getCode());
    code.dd(0);
    return displacement;
}

static void BindBranch(BlockOfCode& code, u32 displacement) {
    const auto delta = code.getCurr() - (code.getCode() + displacement + 4);
    ASSERT(delta == s32(delta));
    code.rewrite(displacement, u32(delta), 4);
}

std::optional<u64> A64EmitX64::NextLocation(const IR::Block& block) {
    const auto terminal = block.GetTerminal();
    if (!IsCall(terminal)) return std::nullopt;
    for (const auto& inst : block)
        if (inst.GetOpcode() == IR::Opcode::PushRSB) return inst.GetArg(0).GetU64();
    if (const auto* const link = boost::get<IR::Term::LinkBlockFast>(&terminal)) return link->next.Value();
    return std::nullopt;
}

A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block, std::optional<u64> next) {
    if (conf.very_verbose_debugging_output) {
        std::puts(IR::DumpBlock(block).c_str());
    }

    code.EnableWriting();
    SCOPE_EXIT {
        code.DisableWriting();
    };

    // Filter in the original preference order. R12 leads to the frame
    // of RunCode while RSP moves with the guest's calls.
    std::array<HostLoc, 16> gprs;
    ASSERT(any_gpr.size() <= gprs.size());
    const auto end = std::copy_if(any_gpr.begin(), any_gpr.end(), gprs.begin(), [&](HostLoc reg) {
        if (reg == HostLoc::R12 && conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) return false;
        if (reg == HostLoc::R14 && (conf.page_table || (conf.fastmem_pointer && conf.silently_mirror_fastmem))) return false;
        return reg != HostLoc::R13 || !conf.fastmem_pointer;
    });
    RegAlloc reg_alloc{code, {gprs.begin(), end}, any_xmm};
    A64EmitContext ctx{conf, reg_alloc, block};

    // Before anything is emitted: EntryPadding looks at the block that results.
    FoldAddresses(block, ctx);
    FindFlagsOnly(block, ctx);

    // Start emitting. RedirectRetiredBlock puts a five-byte jump here with one
    // store while other threads execute this: these bytes are in one aligned
    // qword and no instruction starts inside them. Most blocks begin with a
    // register load of four bytes, which a prefix that means nothing makes long
    // enough. Code this wide spends its time on fetching instructions, so only
    // small loops are aligned (they measured about 5% slower without).
    if (LoopsToItself(block)) code.align();
    if (const size_t offset = mcl::bit_cast<u64>(code.getCurr()) & 7; offset > 3) code.nop(8 - offset);
    const u8* const entrypoint = code.getCurr();
    switch (const size_t padding = EntryPadding(block, code, trace_dispatch)) {
    case 0: break;
    case 2: code.db(0x3E); [[fallthrough]];  // DS, the segment of every operand here
    case 1: code.db(0x3E); break;
    default:
        ASSERT(padding == 5);
        for (u8 byte : {0x0F, 0x1F, 0x44, 0x00, 0x00}) code.db(byte);
    }
    const u32 first_access = u32(accesses.size());
    pending_links.clear();
    pending_halts.clear();
    pending_stubs.clear();
    pending_return.reset();
    terminal_pc_in_rax = false;
    next_location = next;
    falls_through = false;
    ASSERT(block.GetCondition() == IR::Cond::AL);

    for (auto iter = block.begin(); iter != block.end(); ++iter) {
        IR::Inst* inst = &*iter;
        if (!KeepsHostFlags(*inst) && ctx.flags.nzcv != inst) ctx.flags = {};
        reg_alloc.keep_flags = ctx.flags.nzcv != nullptr;

        // Call the relevant Emit* member function.
        switch (inst->GetOpcode()) {
#define OPCODE(name, type, ...)            \
    case IR::Opcode::name:                 \
        A64EmitX64::Emit##name(ctx, inst); \
        break;
#define A32OPC(...)
#define A64OPC(name, type, ...)               \
    case IR::Opcode::A64##name:               \
        A64EmitX64::EmitA64##name(ctx, inst); \
        break;
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

        default:
            ASSERT_MSG(false, "Invalid opcode: {}", inst->GetOpcode());
            break;
        }

        if (ctx.flags.fp_consumer == inst) ctx.flags = {};
        ctx.reg_alloc.EndOfAllocScope();

        if (conf.very_verbose_debugging_output) {
            EmitVerboseDebuggingOutput(reg_alloc);
        }
    }

    reg_alloc.AssertNoMoreUses();

    if (conf.enable_cycle_counting) {
        EmitAddCycles(block.CycleCount());
    }
    EmitX64::EmitTerminal(block.GetTerminal(), ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());

    const size_t size = static_cast<size_t>(code.getCurr() - entrypoint);
    ASSERT_MSG(CoversEntryPatch(entrypoint), "{:02x}", fmt::join(entrypoint, entrypoint + 16, " "));
    code.UseColdRegion(true);
    const u8* const cold = code.getCurr();
    for (auto& deferred_emit : ctx.deferred_emits) {
        deferred_emit();
    }
    ASSERT(!pending_return);
    for (const auto& halt : pending_halts) {
        BindBranch(code, halt.displacement);
        code.LoadImmediate64(rax, A64::LocationDescriptor{IR::LocationDescriptor{halt.target}}.PC());
        code.jmp(terminal_handler_limit, code.T_NEAR);
    }
    for (const auto& pending : pending_stubs) {
        BindBranch(code, pending.displacement);
        if (pending.kind == PendingStub::Kind::CallLimit) {
            if (pending.target) code.LoadImmediate64(rax, A64::LocationDescriptor{IR::LocationDescriptor{*pending.target}}.PC());
            code.call(terminal_handler_call_limit);
        } else {
            // The handler leaves for the function; its return comes back here.
            code.call(terminal_handler_dispatch_miss);
        }
        code.jmp(pending.back, code.T_NEAR);
    }
    EmitLinkStubs();
    const size_t cold_size = static_cast<size_t>(code.getCurr() - cold);

    const u32 offset = u32(entrypoint - code.getCode());
    blocks.push_back({block.Location().Value(), 0, offset, u32(size), 0, u32(cold - code.getCode()), u32(cold_size), first_access, u32(accesses.size()) - first_access, 0});
    blocks.back().falls_through = falls_through;
    if (const auto hook = ipa_block_hook.load(std::memory_order_relaxed); hook && !discarding) {
        hook(entrypoint, entrypoint + size, block.Location().Value());
        if (cold_size) hook(cold, cold + cold_size, block.Location().Value());
    }
    code.UseColdRegion(false);
    return BlockDescriptor{entrypoint, size};
}

void A64EmitX64::AccessRecorder::emplace(u64 location, FastmemPatchInfo info) {
    const u64 base = mcl::bit_cast<u64>(emitter.code.getCode());
    emitter.accesses.push_back({u32(location - base), u32(info.resume_rip - base), u32(info.callback - base),
                                std::get<1>(info.marker), info.recompile});
}

/// `opcode` and a 32-bit displacement within eight aligned bytes, so that it can be
/// changed with a single store while other threads execute it.
void A64EmitX64::EmitLink(std::initializer_list<u8> opcode, IR::LocationDescriptor target) {
    const size_t offset = (mcl::bit_cast<u64>(code.getCurr()) + opcode.size()) & 7;
    if (offset > 4) code.nop(8 - offset);
    for (u8 byte : opcode) code.db(byte);
    pending_links.push_back({u32(code.getCurr() - code.getCode()), target.Value()});
    code.dd(0);
}

void A64EmitX64::EmitLastLink(IR::LocationDescriptor target) {
    falls_through = next_location == target.Value();
    if (!falls_through) EmitLink({0xE9}, target);  // jmp
}

void A64EmitX64::EmitLinkUnlessHalted(IR::LocationDescriptor target) {
    code.cmp(rsp, qword[code.State() + offsetof(A64JitState, return_limit)]);
    EmitLink({0x0F, 0x87}, target);  // ja
    pending_halts.push_back({DeferredBranch(code, {0xE9}), target.Value()});
}

static void EmitConditionalJump(BlockOfCode& code, u8 condition, Xbyak::Label& label, Xbyak::CodeGenerator::LabelType type) {
    switch (condition) {
    case 0x0: code.jo(label, type); break;
    case 0x1: code.jno(label, type); break;
    case 0x2: code.jc(label, type); break;
    case 0x3: code.jnc(label, type); break;
    case 0x4: code.jz(label, type); break;
    case 0x5: code.jnz(label, type); break;
    case 0x6: code.jna(label, type); break;
    case 0x7: code.ja(label, type); break;
    case 0x8: code.js(label, type); break;
    case 0x9: code.jns(label, type); break;
    case 0xA: code.jp(label, type); break;
    case 0xB: code.jnp(label, type); break;
    case 0xC: code.jl(label, type); break;
    case 0xD: code.jge(label, type); break;
    case 0xE: code.jle(label, type); break;
    case 0xF: code.jg(label, type); break;
    default: UNREACHABLE();
    }
}

void A64EmitX64::EmitExit(A64EmitContext& ctx, IR::Inst* inst, u8 condition, u64 target, bool back) {
    const auto next = std::next(IR::Block::iterator(inst));
    if (next != ctx.block.end() && next->IsSideExitStore()) {
        ctx.side_exit = std::make_shared<A64EmitContext::SideExit>();
        ctx.side_exit->target = target;
        ctx.side_exit->back = back;
        ASSERT(condition < 16);
        ctx.side_exit->displacement = DeferredBranch(code, {0x0F, u8(0x80 | condition)});
        ctx.deferred_emits.emplace_back([this, exit = ctx.side_exit, &reg_alloc = ctx.reg_alloc] {
            BindBranch(code, exit->displacement);
            EmitExitStores(*exit, reg_alloc);
            if (exit->back) {
                EmitLinkUnlessHalted(IR::LocationDescriptor{exit->target});
            } else {
                EmitLink({0xE9}, IR::LocationDescriptor{exit->target});
            }
        });
    } else if (back) {
        Xbyak::Label stay;
        EmitConditionalJump(code, condition ^ 1, stay, code.T_SHORT);
        EmitLinkUnlessHalted(IR::LocationDescriptor{target});
        code.L(stay);
    } else {
        EmitLink({0x0F, u8(0x80 | condition)}, IR::LocationDescriptor{target});
    }
}

void A64EmitX64::EmitExitStores(const A64EmitContext::SideExit& exit, RegAlloc& reg_alloc) {
    using Op = IR::Opcode;
    const auto is_vector = [](const auto& store) { return store.op == Op::A64ExitSetS || store.op == Op::A64ExitSetD || store.op == Op::A64ExitSetQ; };
    const auto address = [&](const auto& store) -> size_t {
        if (is_vector(store)) return offsetof(A64JitState, vec) + sizeof(u64) * 2 * store.index;
        if (store.op == Op::A64ExitSetSP) return offsetof(A64JitState, sp);
        if (store.op == Op::A64ExitSetNZCV) return offsetof(A64JitState, cpsr_nzcv);
        return A64JitState::RegOffset(store.index);
    };

    // Nothing up to the flags changes them, and a register is free once all
    // values in it are stored: whole registers, then parts of them.
    for (const auto& store : exit.stores) {
        if (store.immediate) {
            if (store.op == Op::A64ExitSetNZCV) {
                code.mov(dword[code.State() + address(store)], u32(*store.immediate));
            } else if (*store.immediate == u64(s64(s32(*store.immediate)))) {
                code.mov(qword[code.State() + address(store)], *store.immediate);
            }
        } else if (store.op == Op::A64ExitSetX || store.op == Op::A64ExitSetSP) {
            if (HostLocIsGPR(store.location)) code.mov(qword[code.State() + address(store)], HostLocToReg64(store.location));
            if (HostLocIsXMM(store.location)) code.movq(qword[code.State() + address(store)], HostLocToXmm(store.location));
        } else if (store.op == Op::A64ExitSetNZCV) {
            if (HostLocIsGPR(store.location)) code.mov(dword[code.State() + address(store)], HostLocToReg64(store.location).cvt32());
            if (HostLocIsXMM(store.location)) code.movd(dword[code.State() + address(store)], HostLocToXmm(store.location));
        } else if (store.op == Op::A64ExitSetQ) {
            if (HostLocIsXMM(store.location)) code.movaps(xword[code.State() + address(store)], HostLocToXmm(store.location));
        }
    }
    for (const auto& store : exit.stores) {
        if (store.immediate || HostLocIsSpill(store.location)) continue;
        if (store.op == Op::A64ExitSetW) {
            if (HostLocIsGPR(store.location)) {
                const Xbyak::Reg64 value = HostLocToReg64(store.location);
                code.mov(value.cvt32(), value.cvt32());
                code.mov(qword[code.State() + address(store)], value);
            } else {
                code.pxor(xmm0, xmm0);
                code.movss(xmm0, HostLocToXmm(store.location));
                code.movq(qword[code.State() + address(store)], xmm0);
            }
        } else if (store.op == Op::A64ExitSetD) {
            code.movq(xmm0, HostLocToXmm(store.location));
            code.movaps(xword[code.State() + address(store)], xmm0);
        } else if (store.op == Op::A64ExitSetS) {
            code.pxor(xmm0, xmm0);
            code.movss(xmm0, HostLocToXmm(store.location));
            code.movaps(xword[code.State() + address(store)], xmm0);
        }
    }
    if (exit.flags) {
        code.mov(eax, 0);
        if (exit.carry_inverted) code.cmc();
        code.lahf();
        code.seto(al);
        code.mov(dword[code.State() + offsetof(A64JitState, cpsr_nzcv)], eax);
    }
    for (const auto& store : exit.stores) {
        if (store.immediate) {
            if (*store.immediate != u64(s64(s32(*store.immediate)))) {
                code.LoadImmediate64(rax, *store.immediate);
                code.mov(qword[code.State() + address(store)], rax);
            }
        } else if (HostLocIsSpill(store.location)) {
            Xbyak::Address from = reg_alloc.SpillAddress(store.location);
            if (is_vector(store)) {
                if (store.op == Op::A64ExitSetQ) {
                    code.movaps(xmm0, from);
                } else {
                    from.setBit(store.op == Op::A64ExitSetD ? 64 : 32);
                    if (store.op == Op::A64ExitSetD) code.movq(xmm0, from);
                    else code.movss(xmm0, from);
                }
                code.movaps(xword[code.State() + address(store)], xmm0);
            } else {
                const bool word = store.op == Op::A64ExitSetW || store.op == Op::A64ExitSetNZCV;
                from.setBit(word ? 32 : 64);
                if (word) code.mov(eax, from);
                else code.mov(rax, from);
                if (store.op == Op::A64ExitSetNZCV) code.mov(dword[code.State() + address(store)], eax);
                else code.mov(qword[code.State() + address(store)], rax);
            }
        }
    }
}

void A64EmitX64::EmitExitStore(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const size_t last = inst->NumArgs() - 1;
    size_t index = 0;
    if (last) {
        const IR::Value reg = inst->GetArg(0);
        index = reg.GetType() == IR::Type::A64Reg ? A64::RegNumber(reg.GetA64RegRef()) : A64::VecNumber(reg.GetA64VecRef());
    }
    const IR::Value value = inst->GetArg(last);
    auto& exit = *ctx.side_exit;
    if (value.IsImmediate()) {
        exit.stores.push_back({inst->GetOpcode(), index, value.GetImmediateAsU64(), {}});
    } else if (ctx.flags_only.count(value.GetInst())) {
        for (const auto& [store, flags] : ctx.constant_exit_flags) {
            if (store != inst) continue;
            exit.stores.push_back({inst->GetOpcode(), index, flags, {}});
            return;
        }
        ASSERT(ctx.flags.nzcv == value.GetInst());
        exit.flags = true;
        exit.carry_inverted = ctx.flags.carry_inverted;
    } else {
        exit.stores.push_back({inst->GetOpcode(), index, std::nullopt, ctx.reg_alloc.LocationOf(value.GetInst())});
    }
}

void A64EmitX64::EmitA64ExitSetW(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetX(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetS(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetD(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetQ(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetSP(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetNZCV(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }

void A64EmitX64::EmitA64ExitIfFlags(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 condition = ctx.UseCondition(code, args[0].GetImmediateCond(), nullptr, args[0]);
    EmitExit(ctx, inst, condition, args[1].GetImmediateU64(), args[2].GetImmediateU8() & 2);
}

void A64EmitX64::EmitA64ExitIfHalted(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto pc = A64::LocationDescriptor{IR::LocationDescriptor{args[0].GetImmediateU64()}}.PC();
    auto exit = ctx.side_exit = std::make_shared<A64EmitContext::SideExit>();
    code.cmp(dword[code.State() + offsetof(A64JitState, halt_reason)], 0);
    exit->displacement = DeferredBranch(code, {0x0F, 0x85});  // jne
    ctx.deferred_emits.emplace_back([this, exit, pc, &reg_alloc = ctx.reg_alloc] {
        BindBranch(code, exit->displacement);
        EmitExitStores(*exit, reg_alloc);
        code.LoadImmediate64(rax, pc);
        code.mov(qword[code.State() + offsetof(A64JitState, pc)], rax);
        code.jmp(code.GetForceReturnFromRunCodeAddress());
    });
}

void A64EmitX64::EmitA64ExitIf(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 condition = ctx.UseCondition(code, args[0].GetImmediateCond(), inst->GetArg(1).GetInst(), args[1]);
    EmitExit(ctx, inst, condition, args[2].GetImmediateU64(), args[3].GetImmediateU8() & 2);
}

template<size_t bitsize>
void A64EmitX64::EmitExitIfZero(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg value = ctx.reg_alloc.UseGpr(args[0]).changeBit(bitsize);
    const u8 mode = args[2].GetImmediateU8();
    code.test(value, value);
    EmitExit(ctx, inst, mode & 1 ? 0x5 : 0x4, args[1].GetImmediateU64(), mode & 2);
}

void A64EmitX64::EmitA64ExitIfZero32(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfZero<32>(ctx, inst); }
void A64EmitX64::EmitA64ExitIfZero64(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfZero<64>(ctx, inst); }

template<size_t bitsize>
void A64EmitX64::EmitExitIfBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(args[0]);
    const u8 bit = args[1].GetImmediateU8(), mode = args[3].GetImmediateU8();
    u8 condition;
    if (bit < 8) {
        code.test(value.cvt8(), u8(1 << bit));
        condition = 0x5;
    } else if (bit < 32) {
        code.test(value.cvt32(), u32(1) << bit);
        condition = 0x5;
    } else {
        code.bt(value, bit);
        condition = 0x2;
    }
    EmitExit(ctx, inst, mode & 1 ? condition ^ 1 : condition, args[2].GetImmediateU64(), mode & 2);
}

void A64EmitX64::EmitA64ExitIfBit32(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfBit<32>(ctx, inst); }
void A64EmitX64::EmitA64ExitIfBit64(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfBit<64>(ctx, inst); }

void A64EmitX64::EmitLinkStubs() {
    for (const auto& pending : pending_links) {
        const u32 stub = u32(code.getCurr() - code.getCode());
        code.mov(eax, u32(link_sites.size()));
        // Only the index is site-specific. Share the last near jump while
        // it is in rel8 range. Retirement replaces a hot entry, never this
        // cold tail. A loaded block brings in only its own pages. Require
        // the tail to start on the page of this jump.
        if (link_tail && code.getCurr() - link_tail <= 128 - 2 &&
            (code.getCurr() - code.getCode()) / kStoredPage == (link_tail - code.getCode()) / kStoredPage) {
            code.jmp(link_tail, code.T_SHORT);
        } else {
            // Loading can rewind code emitted to reconstruct the host table.
            if (!discarding) link_tail = code.getCurr();
            code.jmp(terminal_handler_link, code.T_NEAR);
        }
        link_sites.push_back({pending.displacement, stub, pending.target});
        const CodePtr known = find_block ? find_block(IR::LocationDescriptor{pending.target}) : nullptr;
        const u8* const target = known ? static_cast<const u8*>(known) : code.getCode() + stub;
        const s32 displacement = static_cast<s32>(target - (code.getCode() + pending.displacement + 4));
        std::memcpy(const_cast<u8*>(code.getCode()) + pending.displacement, &displacement, 4);
    }
}

void A64EmitX64::RedirectRetiredBlock(const BlockRecord& block) {
    code.UseColdRegion(true);
    SCOPE_EXIT { code.UseColdRegion(false); };
    code.EnsureMemoryCommitted(64);
    const u8* const stub = code.getCurr();
    code.LoadImmediate64(rax, A64::LocationDescriptor{IR::LocationDescriptor{block.location}}.PC());
    // Not the table of the thread: it can still have this very block.
    code.jmp(terminal_handler_process, code.T_NEAR);
    // See the entry point in Emit. The rest of the qword can belong to the link
    // at the end of the block before, which changes under the same lock.
    u8* const entry = const_cast<u8*>(code.getCode()) + block.code;
    const size_t offset = block.code & 7;
    ASSERT(offset <= 3);
    const s32 displacement = static_cast<s32>(stub - (entry + 5));
    const std::atomic_ref<u64> word{*reinterpret_cast<u64*>(entry - offset)};
    u64 patched = word.load(std::memory_order_relaxed);
    u8* const jump = reinterpret_cast<u8*>(&patched) + offset;
    jump[0] = 0xE9;
    std::memcpy(jump + 1, &displacement, sizeof displacement);
    word.store(patched);
}

void A64EmitX64::ClearCache() {
    ASSERT_FALSE("shared code is invalidated by address range");
}

/// The PC of a return or an indirect branch, in RAX: where EmitA64SetPC left
/// it without a store, or from the state.
void A64EmitX64::EmitTerminalPC() {
    if (!terminal_pc_in_rax) code.mov(rax, qword[code.State() + offsetof(A64JitState, pc)]);
}

/// Looks for the PC in RAX among the destinations of this thread
/// (A64JitState::targets) and goes there, or to `miss` with RAX as it was.
void A64EmitX64::EmitTargetLookup(const void* miss) {
    code.mov(rdx, qword[code.State() + offsetof(A64JitState, targets)]);
    code.mov(ebp, eax);
    code.and_(ebp, A64JitState::kTargetIndexMask);
    code.cmp(rax, qword[rdx + rbp * 4 + offsetof(A64JitState::Target, pc)]);
    code.jne(miss);
    code.jmp(qword[rdx + rbp * 4 + offsetof(A64JitState::Target, code)]);
}

// Every indirect branch of the guest has its own copy, so that the host
// predicts each from its own history. rax: the PC.
void A64EmitX64::EmitDispatch() {
    // Direct branches only look for a halt request on the way back.
    code.cmp(rsp, qword[code.State() + offsetof(A64JitState, return_limit)]);
    code.jbe(terminal_handler_limit);
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, indirect)]);
    EmitTargetLookup(terminal_handler_dispatch_miss);
}

void A64EmitX64::GenTerminalHandlers() {
    static_assert(sizeof(A64JitState::Target) == 16);
    // The PC of a return or an indirect branch is only in RAX until one of these stores it.
    code.align();
    terminal_handler_halt = code.getCurr<const void*>();
    code.mov(qword[code.State() + offsetof(A64JitState, pc)], rax);
    code.ForceReturnFromRunCode();

    // RSP is not above return_limit. Either a halt was requested, or the guest is
    // as many calls deep as the stack has room for: then the older callers return
    // without a prediction. RAX: the PC to go to. (A64JitState::Halt)
    Xbyak::Label process, slow, elsewhere;
    const auto check_limit = [this] {
        code.lea(rbx, ptr[r12 - 16 * (1 + A64JitState::kHostReturns)]);
        code.xchg(qword[code.State() + offsetof(A64JitState, return_limit)], rbx);
        code.cmp(dword[code.State() + offsetof(A64JitState, halt_reason)], 0);
        code.jne(terminal_handler_halt);
        code.lea(rsp, ptr[r12 - 16]);
    };
    code.align();
    terminal_handler_limit = code.getCurr<const void*>();
    check_limit();
    code.jmp(elsewhere, code.T_NEAR);

    // The same for a call, which goes on where this was called. RCX: its return address.
    code.align();
    terminal_handler_call_limit = code.getCurr<const void*>();
    code.pop(rdx);
    check_limit();
    code.jmp(rdx);

    // The destination is in neither of the thread's tables: look in the one
    // of the process, by location descriptor (UniqueHash), then ask.
    code.align();
    terminal_handler_dispatch_miss = code.getCurr<const void*>();
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, indirect_miss)]);
    code.L(process);
    terminal_handler_process = code.getCurr<const void*>();
    code.mov(qword[code.State() + offsetof(A64JitState, pc)], rax);
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, return_lookup)]);
    code.mov(rbx, A64::LocationDescriptor::pc_mask);
    code.and_(rbx, rax);
    code.or_(rbx, qword[code.State() + offsetof(A64JitState, dispatch_fpcr)]);
    code.mov(rdx, qword[code.State() + offsetof(A64JitState, dispatch_table)]);
    code.xor_(ebp, ebp);
    code.crc32(rbp, rbx);
    code.and_(ebp, dword[code.State() + offsetof(A64JitState, dispatch_mask)]);
    code.shl(ebp, 4);
    code.add(rbx, 1);
    // An empty entry never matches: rbx is not 0 here.
    if (code.HasHostFeature(HostFeature::AVX)) {
        code.movdqa(xmm0, xword[rdx + rbp]);
        code.movq(rax, xmm0);
        code.cmp(rbx, rax);
        code.jne(slow);
        code.pextrq(rax, xmm0, 1);
    } else {
        // SSE4.2 alone does not guarantee an atomic MOVDQA. Compare
        // zero with zero so even a successful exchange changes nothing.
        code.lea(rbp, ptr[rdx + rbp]);
        code.mov(rsi, rbx);
        code.xor_(eax, eax);
        code.xor_(edx, edx);
        code.xor_(ebx, ebx);
        code.xor_(ecx, ecx);
        code.lock();
        code.cmpxchg16b(ptr[rbp]);
        code.cmp(rsi, rax);
        code.jne(slow);
        code.mov(rax, rdx);
    }
    // The thread finds it by itself from now on.
    code.mov(rcx, qword[code.State() + offsetof(A64JitState, pc)]);
    code.mov(rdx, qword[code.State() + offsetof(A64JitState, targets)]);
    code.mov(ebp, ecx);
    code.and_(ebp, A64JitState::kTargetIndexMask);
    code.mov(qword[rdx + rbp * 4 + offsetof(A64JitState::Target, pc)], rcx);
    code.mov(qword[rdx + rbp * 4 + offsetof(A64JitState::Target, code)], rax);
    code.jmp(rax);
    code.L(slow);
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, return_slow)]);
    code.LookupBlock();  // remembers it as well, see Jit::Impl::GetCurrentBlock
    code.jmp(rax);

    // A return to somewhere else than the newest call. After a longjmp or an
    // exception the calls that were abandoned are still above the right one:
    // look a few entries up, as far as the bottom one, and return from there.
    Xbyak::Label scan, unknown, found;
    code.align();
    terminal_handler_rsb_miss = code.getCurr<const void*>();
    // Returns that match do not look for a halt request. Without these, ways back and
    // indirect branches every call only goes to a higher address, and what follows
    // a return is after its call: no loop can be made of them.
    code.cmp(rsp, qword[code.State() + offsetof(A64JitState, return_limit)]);
    code.jbe(terminal_handler_limit);
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, return_miss)]);
    code.mov(rdx, rsp);
    code.mov(ecx, 16);
    code.L(scan);
    code.mov(rbx, qword[rdx + 8]);
    code.cmp(rbx, rax);
    code.je(found);
    code.cmp(rbx, u32(-1));
    code.je(unknown);
    code.add(rdx, 16);
    code.dec(ecx);
    code.jnz(scan);
    code.L(unknown);
    code.L(elsewhere);
    code.mov(rdx, qword[code.State() + offsetof(A64JitState, targets)]);
    code.mov(ebp, eax);
    code.and_(ebp, A64JitState::kTargetIndexMask);
    code.cmp(rax, qword[rdx + rbp * 4 + offsetof(A64JitState::Target, pc)]);
    code.jne(process);
    code.jmp(qword[rdx + rbp * 4 + offsetof(A64JitState::Target, code)]);
    code.L(found);
    code.mov(rsp, rdx);
    code.ret(8);  // the address, then the guest's

    if (code.returns_on_stack) {
        // Either RET path can match the sentinel with an all-ones PC.
        // RET 8 has consumed it; rebuild it before dispatching RAX.
        code.L(code.return_sentinel);
        code.PushReturnSentinel();
        code.jmp(process, code.T_NEAR);
    }

    // eax: index into link_sites. The link function stores the PC, and returns
    // the dispatcher's exit when a halt was requested.
    code.align();
    terminal_handler_link = code.getCurr<const void*>();
    code.mov(code.ABI_PARAM2.cvt32(), eax);
    code.mov(code.ABI_PARAM1, qword[code.State() + offsetof(A64JitState, jit)]);
    code.CallFunction(link);
    code.jmp(rax);
}

void A64EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::LocationDescriptor target{args[0].GetImmediateU64()};
    const auto iter = IR::Block::iterator(inst);
    const bool link_register = iter != ctx.block.begin() && SetsLinkRegisterForPush(*std::prev(iter), *inst);
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, pushes)]);
    if (IsCall(ctx.block.GetTerminal())) {
        // The terminal is a host CALL (TakeReturn, EmitPushReturn): the guest's
        // return is then a RET that the host predicts from its return stack,
        // which an indirect jump shared by every caller of a function has no use of.
        pending_return = PendingReturn{target.Value(), link_register};
    } else if (link_register) {
        const Xbyak::Reg64 return_address = ctx.reg_alloc.ScratchGpr();
        code.LoadImmediate64(return_address, A64::LocationDescriptor{target}.PC());
        code.mov(qword[code.State() + A64JitState::RegOffset(30)], return_address);
    }
}

std::optional<IR::LocationDescriptor> A64EmitX64::TakeReturn() {
    if (!pending_return) return std::nullopt;
    const PendingReturn pending = *pending_return;
    pending_return.reset();
    const IR::LocationDescriptor target{pending.target};
    // What the return will have in X30; the block there is of this block's FPCR mode.
    // No value of the block is in a host register any more, except the PC in RAX.
    code.LoadImmediate64(rcx, A64::LocationDescriptor{target}.PC());
    if (pending.link_register) code.mov(qword[code.State() + A64JitState::RegOffset(30)], rcx);
    return target;
}

void A64EmitX64::EmitPushReturn() {
    // With the CALL the entry is 16 bytes: RSP is aligned again in the function.
    code.push(rcx);
}

/// Before a call that can be part of a loop. `target` unless the PC of the function is in RAX.
void A64EmitX64::EmitCallLimit(std::optional<u64> target) {
    code.cmp(rsp, qword[code.State() + offsetof(A64JitState, return_limit)]);
    const u32 limit = DeferredBranch(code, {0x0F, 0x86});  // jbe
    pending_stubs.push_back({PendingStub::Kind::CallLimit, limit, code.getCurr(), target});
}

/// After a host call that can change the FPCR mode: the return addresses lead to blocks of the old one.
void A64EmitX64::EmitDropStaleReturns(A64EmitContext& ctx) {
    if (!code.returns_on_stack) return;
    code.cmp(code.byte[code.State() + offsetof(A64JitState, returns_stale)], u8(0));
    const u32 stale = DeferredBranch(code, {0x0F, 0x85});  // jne
    ctx.deferred_emits.emplace_back([this, stale, fresh = code.getCurr()] {
        BindBranch(code, stale);
        code.mov(code.byte[code.State() + offsetof(A64JitState, returns_stale)], u8(0));
        code.lea(rsp, ptr[r12 - 16]);
        code.jmp(fresh, code.T_NEAR);
    });
}

void A64EmitX64::EmitA64SetCheckBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg8 to_store = ctx.reg_alloc.UseGpr(args[0]).cvt8();
    code.mov(code.byte[code.Frame() + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], to_store);
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[code.State() + offsetof(A64JitState, cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(nzcv_raw, dword[code.State() + offsetof(A64JitState, cpsr_nzcv)]);

    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pext(nzcv_raw, nzcv_raw, tmp);
        code.shl(nzcv_raw, 28);
    } else {
        code.and_(nzcv_raw, NZCV::x64_mask);
        code.imul(nzcv_raw, nzcv_raw, NZCV::from_x64_multiplier);
        code.and_(nzcv_raw, NZCV::arm_mask);
    }

    ctx.reg_alloc.DefineValue(inst, nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    if (args[0].IsImmediate()) {
        code.mov(dword[code.State() + offsetof(A64JitState, cpsr_nzcv)], NZCV::ToX64(args[0].GetImmediateU32()));
        return;
    }
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.UseScratchGpr(args[0]).cvt32();

    code.shr(nzcv_raw, 28);
    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv_raw, nzcv_raw, tmp);
    } else {
        code.imul(nzcv_raw, nzcv_raw, NZCV::to_x64_multiplier);
        code.and_(nzcv_raw, NZCV::x64_mask);
    }
    code.mov(dword[code.State() + offsetof(A64JitState, cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 to_store = ctx.reg_alloc.UseGpr(args[0]).cvt32();
    code.mov(dword[code.State() + offsetof(A64JitState, cpsr_nzcv)], to_store);
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(result, dword[code.State() + A64JitState::RegOffset(static_cast<size_t>(reg))]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();

    code.mov(result, qword[code.State() + A64JitState::RegOffset(static_cast<size_t>(reg))]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetXPair(A64EmitContext& ctx, IR::Inst* inst) {
    const auto lo = static_cast<size_t>(inst->GetArg(0).GetA64RegRef());
    const auto hi = static_cast<size_t>(inst->GetArg(1).GetA64RegRef());
    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    // Even adjacent registers (FP, LR) were last written separately.
    // A wide state read would move the forwarding stall to the prologue.
    code.movq(result, qword[code.State() + A64JitState::RegOffset(lo)]);
    code.movhps(result, qword[code.State() + A64JitState::RegOffset(hi)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.State() + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[code.State() + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.State() + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    code.mov(result, qword[code.State() + offsetof(A64JitState, sp)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[code.State() + offsetof(A64JitState, fpcr)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(inst);
    code.lea(code.ABI_PARAM1, code.ptr[code.State()]);
    code.stmxcsr(code.dword[code.State() + offsetof(A64JitState, guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

// The emitters of these write a 32-bit GPR unconditionally, the two memory
// reads on a fault too. Moving a register or reloading a spill preserves
// those upper zeros. Do not infer this from the IR width alone.
static bool WritesWord(const IR::Value& value) {
    if (value.IsImmediate()) return false;
    switch (value.GetInst()->GetOpcode()) {
    case IR::Opcode::A64ReadMemory32:
    case IR::Opcode::A64AtomicCAS32:
    case IR::Opcode::A64GetW:
    case IR::Opcode::Add32:
    case IR::Opcode::Sub32:
    case IR::Opcode::Mul32:
    case IR::Opcode::And32:
    case IR::Opcode::Eor32:
    case IR::Opcode::Or32:
    case IR::Opcode::Not32:
        return true;
    default:
        return false;
    }
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.State() + A64JitState::RegOffset(static_cast<size_t>(reg))];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (WritesWord(inst->GetArg(1)) && args[1].IsInGpr()) {
        // Keeps a live result in its register for a following compare as well.
        code.mov(addr, ctx.reg_alloc.UseGpr(args[1]));
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(args[1]);
        code.mov(to_store.cvt32(), to_store.cvt32());
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    if (conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        const auto next = std::next(IR::Block::iterator(inst));
        if (next != ctx.block.end() && SetsLinkRegisterForPush(*inst, *next)) return;  // see EmitPushRSB
    }
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[code.State() + A64JitState::RegOffset(static_cast<size_t>(reg))];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm()) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(args[1]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetXFromPair(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto reg = static_cast<size_t>(inst->GetArg(0).GetA64RegRef());
    const auto addr = qword[code.State() + A64JitState::RegOffset(reg)];
    const Xbyak::Xmm pair = ctx.reg_alloc.UseXmm(args[1]);
    if (args[2].GetImmediateU8() == 0) {
        code.movq(addr, pair);
    } else {
        code.movhps(addr, pair);
    }
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.State() + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm();
    // TODO: Optimize
    code.pxor(tmp, tmp);
    code.movss(tmp, to_store);
    code.movaps(addr, tmp);
}

void A64EmitX64::EmitA64SetD(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.State() + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(args[1]);
    code.movq(to_store, to_store);  // TODO: Remove when able
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[code.State() + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.State() + offsetof(A64JitState, sp)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm()) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(args[0]);
        code.mov(addr, to_store);
    }
}

static void SetFPCRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpcr(value);
}

void A64EmitX64::EmitA64SetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0]);
    code.lea(code.ABI_PARAM1, code.ptr[code.State()]);
    // Changing FPCR must retain exceptions accumulated in the live MXCSR.
    code.stmxcsr(code.dword[code.State() + offsetof(A64JitState, guest_MXCSR)]);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.State() + offsetof(A64JitState, guest_MXCSR)]);
    EmitDropStaleReturns(ctx);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0]);
    code.lea(code.ABI_PARAM1, code.ptr[code.State()]);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.State() + offsetof(A64JitState, guest_MXCSR)]);
}

void A64EmitX64::EmitA64SetPC(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[code.State() + offsetof(A64JitState, pc)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm()) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[0]);
        code.movq(addr, to_store);
    } else {
        // A return or an indirect branch that follows at once finds its
        // destination by the register alone, most of the time. The PC is
        // stored where that fails: on a halt, and on a miss before the lookup.
        if (std::next(IR::Block::iterator(inst)) == ctx.block.end() && !conf.enable_cycle_counting &&
            !conf.very_verbose_debugging_output) {
            const auto term = ctx.block.GetTerminal();
            if ((boost::get<IR::Term::FastDispatchHint>(&term) && conf.HasOptimization(OptimizationFlag::FastDispatch)) ||
                (boost::get<IR::Term::PopRSBHint>(&term) && conf.HasOptimization(OptimizationFlag::ReturnStackBuffer))) {
                ctx.reg_alloc.Use(args[0], HostLoc::RAX);
                terminal_pc_in_rax = true;
                return;
            }
        }
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(args[0]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64CallSupervisor(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u32 imm = args[0].GetImmediateU32();
    // The kernel can inspect or replace ARM_NEON_STATE64 (xnu-10002.81.5,
    // bsd/dev/arm/unix_signal.c, sigreturn). Save live exception flags and
    // run the callback with host rounding, including nested guest calls.
    code.SwitchMxcsrOnExit();
    if (trace_dispatch) {
        code.lea(code.ABI_PARAM1, code.ptr[code.State()]);
        code.CallFunction(A64JitState::ReportDispatch);
    }
    Devirtualize<&A64::UserCallbacks::CallSVC>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], imm);
    });
    // Resume with the possibly restored FPCR/FPSR even on the halt path.
    code.ldmxcsr(code.dword[code.State() + offsetof(A64JitState, guest_MXCSR)]);
    // The kernel would have to execute ERET to get here, which would clear exclusive state.
    code.mov(code.byte[code.State() + offsetof(A64JitState, exclusive_state)], u8(0));
    EmitDropStaleReturns(ctx);
}

void A64EmitX64::EmitA64ExceptionRaised(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate() && args[1].IsImmediate());
    const u64 pc = args[0].GetImmediateU64();
    const u64 exception = args[1].GetImmediateU64();
    Devirtualize<&A64::UserCallbacks::ExceptionRaised>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.LoadImmediate64(param[0], pc);
        code.mov(param[1], exception);
    });
    EmitDropStaleReturns(ctx);  // the handler can replace the thread state
}

void A64EmitX64::EmitA64DataCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    if (!conf.hook_data_cache_operations) {
        // A64CallbackConfigPass leaves only DC ZVA here. A 64-byte aligned
        // block cannot wrap inside the mirrored window or cross a page.
        ASSERT(args[1].GetImmediateU64() == static_cast<u64>(A64::DataCacheOperation::ZeroByVA));
        const auto marker = ShouldFastmem(ctx, inst);
        const auto source = ctx.reg_alloc.UseGpr(args[2]);
        const auto line = ctx.reg_alloc.ScratchGpr();
        const auto address = ctx.reg_alloc.ScratchGpr();
        const auto zero = ctx.reg_alloc.ScratchXmm();
        const auto fallback = write_fallbacks.at(std::make_tuple(false, 128, address.getIdx(), zero.getIdx()));
        const bool wide = marker && code.HasHostFeature(HostFeature::AVX);
        if (wide)
            code.vpxor(zero, zero, zero); // VEX.128 clears the upper half too
        else
            code.pxor(zero, zero);
        if (marker) {
            code.mov(line, (u64{1} << conf.fastmem_address_space_bits) - 64);
            code.and_(line, source);
        }
        for (u32 offset = 0; offset < 64; offset += wide ? 32 : 16) {
            // On a fault rebuild the unmirrored guest address without touching
            // the index needed by the remaining stores. The wrapper preserves
            // the GPRs and the low 128 bits of each vector.
            const auto prepare = [=, this] {
                code.mov(address, u64{0x00ffffffffffffc0});
                code.and_(address, source);
                if (offset) code.add(address, offset);
            };
            if (!marker) {
                prepare();
                code.call(fallback);
                continue;
            }
            const u64 access = mcl::bit_cast<u64>(code.getCurr());
            if (wide)
                code.vmovups(yword[r13 + line + offset], Xbyak::Ymm{zero.getIdx()});
            else
                code.movups(xword[r13 + line + offset], zero);
            const u64 resume = mcl::bit_cast<u64>(code.getCurr());
            ctx.deferred_emits.emplace_back([=, this] {
                const u64 thunk = mcl::bit_cast<u64>(code.getCurr());
                if (wide) code.vzeroupper();
                prepare();
                code.jmp(fallback, code.T_NEAR);
                // The first wrapper returns here with normal JIT stack alignment.
                // Keep both checked 16-byte writes and restore the volatile high
                // half before the next fast store.
                const u64 continuation = wide ? mcl::bit_cast<u64>(code.getCurr()) : resume;
                if (wide) {
                    code.add(address, 16);
                    code.call(fallback);
                    code.vpxor(zero, zero, zero);
                    code.jmp(mcl::bit_cast<const void*>(resume), code.T_NEAR);
                }
                fastmem_patch_info.emplace(access, FastmemPatchInfo{continuation, thunk, *marker, conf.recompile_on_fastmem_failure});
            });
        }
        if (wide) code.vzeroupper();
        return;
    }
    ctx.reg_alloc.HostCall(nullptr, {}, args[1], args[2]);
    Devirtualize<&A64::UserCallbacks::DataCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64InstructionCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0], args[1]);
    Devirtualize<&A64::UserCallbacks::InstructionCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64DataSynchronizationBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
    code.lfence();
}

void A64EmitX64::EmitA64DataMemoryBarrier(A64EmitContext&, IR::Inst*) {
    // A locked RMW orders even Store -> Load. The aligned JIT stack slot is
    // private to this host thread and OR with zero leaves its contents intact.
    code.lock();
    code.or_(dword[rsp], 0);
}

void A64EmitX64::EmitA64InstructionSynchronizationBarrier(A64EmitContext& ctx, IR::Inst*) {
    if (!conf.hook_isb) {
        return;
    }

    ctx.reg_alloc.HostCall(nullptr);
    Devirtualize<&A64::UserCallbacks::InstructionSynchronizationBarrierRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCNTFRQ(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.cntfrq_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetCNTPCT(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(inst);
    if (!conf.wall_clock_cntpct) {
        code.UpdateTicks();
    }
    Devirtualize<&A64::UserCallbacks::GetCNTPCT>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCTR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.ctr_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetDCZID(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.dczid_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidr_el0) {
        code.mov(result, qword[code.State() + offsetof(A64JitState, tpidr)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetTPIDRRO(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidrro_el0) {
        code.mov(result, qword[code.State() + offsetof(A64JitState, tpidrro)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64SetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(args[0]);
    const Xbyak::Reg64 addr = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidr_el0) {
        code.mov(addr, qword[code.State() + offsetof(A64JitState, tpidr)]);
        code.mov(qword[addr], value);
    }
}

std::string A64EmitX64::LocationDescriptorToFriendlyName(const IR::LocationDescriptor& ir_descriptor) const {
    const A64::LocationDescriptor descriptor{ir_descriptor};
    return fmt::format("a64_{:016X}_fpcr{:08X}",
                       descriptor.PC(),
                       descriptor.FPCR().Value());
}

void A64EmitX64::EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor, bool) {
    code.SwitchMxcsrOnExit();
    Devirtualize<&A64::UserCallbacks::InterpreterFallback>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.LoadImmediate64(param[0], A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[code.State() + offsetof(A64JitState, pc)], param[0]);
        code.mov(param[1].cvt32(), terminal.num_instructions);
    });
    code.ReturnFromRunCode(true);  // TODO: Check cycles
}

void A64EmitX64::EmitTerminalImpl(IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    code.ReturnFromRunCode();
}

void A64EmitX64::EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor, bool is_single_step) {
    const auto return_to = TakeReturn();
    if (!conf.HasOptimization(OptimizationFlag::BlockLinking) || is_single_step) {
        code.LoadImmediate64(rax, A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[code.State() + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
        return;
    }

    ASSERT(!conf.enable_cycle_counting);
    if (!return_to) {
        EmitLinkUnlessHalted(terminal.next);
        return;
    }
    EmitCallLimit(terminal.next.Value());
    EmitPushReturn();
    EmitLink({0xE8}, terminal.next);  // call
    EmitLastLink(*return_to);  // where the function returns to
}

void A64EmitX64::EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor, bool is_single_step) {
    const auto return_to = TakeReturn();
    if (!conf.HasOptimization(OptimizationFlag::BlockLinking) || is_single_step) {
        code.LoadImmediate64(rax, A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[code.State() + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
        return;
    }

    if (!return_to) {
        EmitLastLink(terminal.next);
        return;
    }
    EmitPushReturn();
    EmitLink({0xE8}, terminal.next);  // call
    EmitLastLink(*return_to);  // where the function returns to
}

void A64EmitX64::EmitTerminalImpl(IR::Term::PopRSBHint, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) || is_single_step) {
        if (terminal_pc_in_rax) code.mov(qword[code.State() + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
        return;
    }

    EmitTerminalPC();
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, returns)]);
    // The address the call left in X30, above the address after the host's CALL: see EmitPushReturn.
    code.cmp(rax, qword[rsp + sizeof(u64)]);
    code.jne(terminal_handler_rsb_miss);
    code.ret(8);  // the address, then the guest's
}

void A64EmitX64::EmitTerminalImpl(IR::Term::FastDispatchHint, IR::LocationDescriptor, bool is_single_step) {
    const auto return_to = TakeReturn();
    if (!conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        if (terminal_pc_in_rax) code.mov(qword[code.State() + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
        return;
    }

    EmitTerminalPC();
    if (!return_to) {
        EmitDispatch();
        return;
    }
    // EmitDispatch as a call.
    EmitCallLimit(std::nullopt);
    if (trace_dispatch) code.inc(qword[code.State() + offsetof(A64JitState, indirect)]);
    EmitPushReturn();
    code.mov(rdx, qword[code.State() + offsetof(A64JitState, targets)]);
    code.mov(ebp, eax);
    code.and_(ebp, A64JitState::kTargetIndexMask);
    code.cmp(rax, qword[rdx + rbp * 4 + offsetof(A64JitState::Target, pc)]);
    const u32 miss = DeferredBranch(code, {0x0F, 0x85});  // jne
    code.call(qword[rdx + rbp * 4 + offsetof(A64JitState::Target, code)]);
    pending_stubs.push_back({PendingStub::Kind::DispatchMiss, miss, code.getCurr()});
    EmitLastLink(*return_to);  // where the function returns to
}

void A64EmitX64::EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    switch (terminal.if_) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        EmitTerminal(terminal.then_, initial_location, is_single_step);
        break;
    default:
        Xbyak::Label pass = EmitCond(terminal.if_);
        EmitTerminal(terminal.else_, initial_location, is_single_step);
        code.L(pass);
        EmitTerminal(terminal.then_, initial_location, is_single_step);
        break;
    }
}

void A64EmitX64::EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Xbyak::Label fail;
    code.cmp(code.byte[code.Frame() + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], u8(0));
    code.jz(fail);
    EmitTerminal(terminal.then_, initial_location, is_single_step);
    code.L(fail);
    EmitTerminal(terminal.else_, initial_location, is_single_step);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    code.cmp(dword[code.State() + offsetof(A64JitState, halt_reason)], 0);
    code.jne(code.GetForceReturnFromRunCodeAddress());
    EmitTerminal(terminal.else_, initial_location, is_single_step);
}

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE("see EmitLink"); }
void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE("see EmitLink"); }
void A64EmitX64::EmitPatchJmp(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE("see EmitLink"); }
void A64EmitX64::EmitPatchMovRcx(CodePtr) { ASSERT_FALSE("see EmitLink"); }

}  // namespace Dynarmic::Backend::X64
