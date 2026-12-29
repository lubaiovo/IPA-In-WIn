/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>

#include <mcl/iterator/reverse.hpp>

#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"

namespace Dynarmic::Optimization {

void DeadCodeElimination(IR::Block& block) {
    // MayHaveSideEffects and all its predicates depend only on the opcode.
    // Keep a table derived from that definition, including faulting reads.
    static const auto discardable = [] {
        std::array<bool, IR::OpcodeCount> result{};
        for (size_t i = 0; i < result.size(); ++i) {
            const auto op = static_cast<IR::Opcode>(i);
            result[i] = op != IR::Opcode::Void && !IR::Inst(op).MayHaveSideEffects();
        }
        return result;
    }();

    // We iterate over the instructions in reverse order.
    // This is because removing an instruction reduces the number of uses for earlier instructions.
    for (auto& inst : mcl::iterator::reverse(block)) {
        if (!inst.HasUses() && discardable.at(static_cast<size_t>(inst.GetOpcode()))) {
            inst.Invalidate();
        }
    }
}

}  // namespace Dynarmic::Optimization
