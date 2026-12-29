/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <optional>

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {

static bool SharedDecodeAndOperation(TranslatorVisitor& v, bool wback, IR::MemOp memop, bool Q, std::optional<Reg> Rm, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    const size_t datasize = Q ? 128 : 64;
    const size_t esize = 8 << size.ZeroExtend<size_t>();
    const size_t elements = datasize / esize;
    const size_t ebytes = esize / 8;

    size_t rpt, selem;
    switch (opcode.ZeroExtend()) {
    case 0b0000:
        rpt = 1;
        selem = 4;
        break;
    case 0b0010:
        rpt = 4;
        selem = 1;
        break;
    case 0b0100:
        rpt = 1;
        selem = 3;
        break;
    case 0b0110:
        rpt = 3;
        selem = 1;
        break;
    case 0b0111:
        rpt = 1;
        selem = 1;
        break;
    case 0b1000:
        rpt = 1;
        selem = 2;
        break;
    case 0b1010:
        rpt = 2;
        selem = 1;
        break;
    default:
        return v.UnallocatedEncoding();
    }
    ASSERT(rpt == 1 || selem == 1);

    if ((size == 0b11 && !Q) && selem != 1) {
        return v.ReservedValue();
    }

    IR::U64 address;
    if (Rn == Reg::SP) {
        // TODO: Check SP Alignment
        address = v.SP(64);
    } else {
        address = v.X(64, Rn);
    }

    IR::U64 offs = v.ir.Imm64(0);
    if (selem == 1) {
        for (size_t r = 0; r < rpt; r++) {
            const Vec tt = static_cast<Vec>((VecNumber(Vt) + r) % 32);
            if (memop == IR::MemOp::LOAD) {
                const IR::UAnyU128 vec = v.Mem(v.ir.Add(address, offs), ebytes * elements, IR::AccType::VEC);
                v.V_scalar(datasize, tt, vec);
            } else {
                const IR::UAnyU128 vec = v.V_scalar(datasize, tt);
                v.Mem(v.ir.Add(address, offs), ebytes * elements, IR::AccType::VEC, vec);
            }
            offs = v.ir.Add(offs, v.ir.Imm64(ebytes * elements));
        }
    } else if (selem == 2 || selem == 4) {
        // The elements of the registers alternate in memory: ZIP for a store and UZP for a load, in pieces of
        // 16 bytes, not one access for each element. WebKit widens its strings with ST2.
        std::array<Vec, 4> tt{};
        for (size_t s = 0; s < selem; s++) {
            tt[s] = static_cast<Vec>((VecNumber(Vt) + s) % 32);
        }
        const size_t pieces = selem * datasize / 128;
        const auto at = [&](size_t piece) -> IR::U64 {
            return piece == 0 ? address : IR::U64{v.ir.Add(address, v.ir.Imm64(piece * 16))};
        };

        std::array<IR::U128, 4> m;
        if (memop == IR::MemOp::LOAD) {
            // Without Q the missing pieces are zero, and so are the upper halves of the results.
            for (size_t p = 0; p < selem; p++) {
                m[p] = p < pieces ? IR::U128{v.Mem(at(p), 16, IR::AccType::VEC)} : v.ir.ZeroVector();
            }
            if (selem == 2) {
                v.V(128, tt[0], v.ir.VectorDeinterleaveEven(esize, m[0], m[1]));
                v.V(128, tt[1], v.ir.VectorDeinterleaveOdd(esize, m[0], m[1]));
            } else if (esize == 64) {
                // One element of a register in each half of a piece.
                v.V(128, tt[0], v.ir.VectorInterleaveLower(64, m[0], m[2]));
                v.V(128, tt[1], v.ir.VectorInterleaveUpper(64, m[0], m[2]));
                v.V(128, tt[2], v.ir.VectorInterleaveLower(64, m[1], m[3]));
                v.V(128, tt[3], v.ir.VectorInterleaveUpper(64, m[1], m[3]));
            } else {
                const IR::U128 even01 = v.ir.VectorDeinterleaveEven(esize, m[0], m[1]);  // of registers 0 and 2 in turn
                const IR::U128 odd01 = v.ir.VectorDeinterleaveOdd(esize, m[0], m[1]);    // of registers 1 and 3 in turn
                const IR::U128 even23 = Q ? v.ir.VectorDeinterleaveEven(esize, m[2], m[3]) : m[2];
                const IR::U128 odd23 = Q ? v.ir.VectorDeinterleaveOdd(esize, m[2], m[3]) : m[2];
                v.V(128, tt[0], v.ir.VectorDeinterleaveEven(esize, even01, even23));
                v.V(128, tt[1], v.ir.VectorDeinterleaveEven(esize, odd01, odd23));
                v.V(128, tt[2], v.ir.VectorDeinterleaveOdd(esize, even01, even23));
                v.V(128, tt[3], v.ir.VectorDeinterleaveOdd(esize, odd01, odd23));
            }
        } else {
            // Without Q only the lower halves of the registers are used.
            std::array<IR::U128, 4> r;
            for (size_t s = 0; s < selem; s++) {
                r[s] = v.V(128, tt[s]);
            }
            if (selem == 2) {
                m[0] = v.ir.VectorInterleaveLower(esize, r[0], r[1]);
                if (Q) {
                    m[1] = v.ir.VectorInterleaveUpper(esize, r[0], r[1]);
                }
            } else if (esize == 64) {
                m[0] = v.ir.VectorInterleaveLower(64, r[0], r[1]);
                m[1] = v.ir.VectorInterleaveLower(64, r[2], r[3]);
                m[2] = v.ir.VectorInterleaveUpper(64, r[0], r[1]);
                m[3] = v.ir.VectorInterleaveUpper(64, r[2], r[3]);
            } else {
                const IR::U128 even = v.ir.VectorInterleaveLower(esize, r[0], r[2]);
                const IR::U128 odd = v.ir.VectorInterleaveLower(esize, r[1], r[3]);
                m[0] = v.ir.VectorInterleaveLower(esize, even, odd);
                m[1] = v.ir.VectorInterleaveUpper(esize, even, odd);
                if (Q) {
                    const IR::U128 even_upper = v.ir.VectorInterleaveUpper(esize, r[0], r[2]);
                    const IR::U128 odd_upper = v.ir.VectorInterleaveUpper(esize, r[1], r[3]);
                    m[2] = v.ir.VectorInterleaveLower(esize, even_upper, odd_upper);
                    m[3] = v.ir.VectorInterleaveUpper(esize, even_upper, odd_upper);
                }
            }
            for (size_t p = 0; p < pieces; p++) {
                v.Mem(at(p), 16, IR::AccType::VEC, m[p]);
            }
        }
        offs = v.ir.Imm64(pieces * 16);
    } else {
        for (size_t e = 0; e < elements; e++) {
            for (size_t s = 0; s < selem; s++) {
                const Vec tt = static_cast<Vec>((VecNumber(Vt) + s) % 32);
                if (memop == IR::MemOp::LOAD) {
                    const IR::UAny elem = v.Mem(v.ir.Add(address, offs), ebytes, IR::AccType::VEC);
                    const IR::U128 vec = v.ir.VectorSetElement(esize, v.V(datasize, tt), e, elem);
                    v.V(datasize, tt, vec);
                } else {
                    const IR::UAny elem = v.ir.VectorGetElement(esize, v.V(datasize, tt), e);
                    v.Mem(v.ir.Add(address, offs), ebytes, IR::AccType::VEC, elem);
                }
                offs = v.ir.Add(offs, v.ir.Imm64(ebytes));
            }
        }
    }

    if (wback) {
        if (*Rm != Reg::SP) {
            offs = v.X(64, *Rm);
        }

        if (Rn == Reg::SP) {
            v.SP(64, v.ir.Add(address, offs));
        } else {
            v.X(64, Rn, v.ir.Add(address, offs));
        }
    }

    return true;
}

bool TranslatorVisitor::STx_mult_1(bool Q, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    const bool wback = false;
    const auto memop = IR::MemOp::STORE;
    return SharedDecodeAndOperation(*this, wback, memop, Q, {}, opcode, size, Rn, Vt);
}

bool TranslatorVisitor::STx_mult_2(bool Q, Reg Rm, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    const bool wback = true;
    const auto memop = IR::MemOp::STORE;
    return SharedDecodeAndOperation(*this, wback, memop, Q, Rm, opcode, size, Rn, Vt);
}

bool TranslatorVisitor::LDx_mult_1(bool Q, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    const bool wback = false;
    const auto memop = IR::MemOp::LOAD;
    return SharedDecodeAndOperation(*this, wback, memop, Q, {}, opcode, size, Rn, Vt);
}

bool TranslatorVisitor::LDx_mult_2(bool Q, Reg Rm, Imm<4> opcode, Imm<2> size, Reg Rn, Vec Vt) {
    const bool wback = true;
    const auto memop = IR::MemOp::LOAD;
    return SharedDecodeAndOperation(*this, wback, memop, Q, Rm, opcode, size, Rn, Vt);
}

}  // namespace Dynarmic::A64
