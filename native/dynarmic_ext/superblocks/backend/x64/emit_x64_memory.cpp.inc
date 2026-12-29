// ipa-runner shared code
/* This file is part of the dynarmic project.
 * Copyright (c) 2022 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <mcl/macro/concatenate_tokens.hpp>

#define AxxEmitX64 CONCATENATE_TOKENS(Axx, EmitX64)
#define AxxEmitContext CONCATENATE_TOKENS(Axx, EmitContext)
#define AxxJitState CONCATENATE_TOKENS(Axx, JitState)
#define AxxUserConfig Axx::UserConfig

namespace {
using Vector = std::array<u64, 2>;
}

#ifdef _WIN32
std::vector<u64> FaultDetails();
#endif

std::optional<AxxEmitX64::DoNotFastmemMarker> AxxEmitX64::ShouldFastmem(AxxEmitContext& ctx, IR::Inst* inst) const {
    if (!conf.fastmem_pointer || !exception_handler.SupportsFastmem()) {
        return std::nullopt;
    }

    const auto marker = std::make_tuple(ctx.Location(), inst->GetName());
    const auto faults = fastmem_faults.find(marker);
    if (faults != fastmem_faults.end() && faults->second >= fastmem_fault_limit) {
        return std::nullopt;
    }
    return marker;
}

FakeCall AxxEmitX64::FastmemCallback(u64 rip_) {
    std::lock_guard lock{*mutex};
    const u64 base = mcl::bit_cast<u64>(code.getCode());
    const u32 rip = u32(rip_ - base);
    const size_t index = blocks.Covering(rip);
    const BlockRecord block = index < blocks.size() ? blocks[index] : BlockRecord{};
    if (index < blocks.size()) {
        for (u32 i = 0; i < block.accesses; ++i) {
            const AccessRecord access = accesses[block.first_access + i];
            if (access.rip != rip) continue;
            if (access.recompile) {
                // The current access always takes the checked callback below.
                // Only retire the block if that instruction keeps faulting.
                auto& faults = fastmem_faults[{IR::LocationDescriptor{block.location}, unsigned(access.name)}];
                if (faults < fastmem_fault_limit && ++faults == fastmem_fault_limit)
                    invalidate(IR::LocationDescriptor{block.location});
            }
            if (need_fallback) need_fallback(access.callback);
            return FakeCall{.call_rip = base + access.callback, .ret_rip = base + access.resume};
        }
    }
    // To stderr, which has no buffer that is lost when this ends the process.
    fmt::print(stderr, "dynarmic: fault at rip {:016x} (code+{:x}), which is not a fastmem access\n", rip_, rip);
    if (stored_pages.Damaged()) fmt::print(stderr, "the stored translations are damaged; the next launch checks all of them\n");
    if (index < blocks.size()) {
        fmt::print(stderr, "block {:016x} of {} instructions at +{:x}, {:x} bytes, {} accesses:", block.location,
                   block.guest_bytes / 4, block.code, block.code_bytes, block.accesses);
        for (u32 i = 0; i < block.accesses; ++i) fmt::print(stderr, " {:x}", accesses[block.first_access + i].rip);
        fmt::print(stderr, "\n");
    }
    const auto* bytes = reinterpret_cast<const u8*>(rip_);
    fmt::print(stderr, "before {:02x}\nat {:02x}\n", fmt::join(bytes - 48, bytes, ""), fmt::join(bytes, bytes + 32, ""));
#ifdef _WIN32
    fmt::print(stderr, "exception and registers {:x}\n", fmt::join(FaultDetails(), " "));
#endif
    ASSERT_FALSE("not a fastmem access");
}

u64 AxxEmitX64::DisplacedFallback(Xbyak::Reg64 address, s32 displacement, const void* fallback) {
    // The fallback itself selects read/write, width, ordering and data
    // register. The faulting RIP, retry count and return RIP stay per access.
    const u64 base = mcl::bit_cast<u64>(code.getCode());
    const u32 target = u32(mcl::bit_cast<u64>(fallback) - base);
    const u32 reg = u32(address.getIdx());
    const u32 hash = ((target >> 4) ^ (reg * 0x9e3779b9u) ^ (u32(displacement) * 0x85ebca6bu)) * 0x9e3779b9u;
    auto& slot = displaced_stubs[hash >> (32 - kStubBits)];
    if (slot.offset && slot.fallback == target && slot.reg == reg && slot.displacement == displacement)
        return base + slot.offset;

    // The emission lock protects the table. Cold code survives retirement
    // and loading a saved segment requires all its predecessors. Never put
    // temporary code from host call replay into the table.
    const u32 offset = u32(code.getCurr() - code.getCode());
    code.lea(r14, ptr[address + displacement]);
    code.jmp(fallback, code.T_NEAR);
    if (!discarding) slot = {target, reg, displacement, offset};
    return base + offset;
}

/// The constant of an access whose address is a masked base that other accesses share (A64EmitX64::FoldAddresses).
static std::optional<s32> Displacement(const IR::Inst* inst) {
    const IR::Value address = inst->GetArg(1);
    if (address.IsImmediate() || address.GetInst()->GetOpcode() != IR::Opcode::A64Displace) return std::nullopt;
    return static_cast<s32>(address.GetInst()->GetArg(1).GetU64());
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryRead(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.HostCall(nullptr, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            code.CallFunction(memory_read_128);
            ctx.reg_alloc.DefineValue(inst, xmm1);
        } else {
            ctx.reg_alloc.HostCall(inst, {}, args[1]);
            if (ordered) {
                code.mfence();
            }
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
            code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm().getIdx() : ctx.reg_alloc.ScratchGpr().getIdx();

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];
    const auto displacement = Displacement(inst);

    // A mirrored fastmem fault resumes directly from its access record.
    // Only a branch to deferred code needs labels that outlive this call.
    const bool direct = fastmem_marker && conf.silently_mirror_fastmem && !conf.check_halt_on_memory_access;
    Xbyak::Label unused;
    const SharedLabel abort = direct ? nullptr : GenSharedLabel();
    const SharedLabel end = direct ? nullptr : GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto src_ptr = displacement ? r13 + vaddr + *displacement
                                          : EmitFastmemVAddr(code, ctx, direct ? unused : *abort, vaddr, require_abort_handling);

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        if (displacement) {
            // A fault leads to the fallback that takes the address in R14, and is told the sum.
            ASSERT(direct);
            const u64 resume = mcl::bit_cast<u64>(code.getCurr());
            const auto fallback = read_fallbacks[std::make_tuple(ordered, bitsize, 14, value_idx)];
            ctx.deferred_emits.emplace_back([=, this] {
                const u64 stub = DisplacedFallback(vaddr, *displacement, mcl::bit_cast<const void*>(fallback));
                fastmem_patch_info.emplace(
                    mcl::bit_cast<u64>(location),
                    FastmemPatchInfo{
                        resume,
                        stub,
                        *fastmem_marker,
                        conf.recompile_on_fastmem_failure,
                    });
            });
        } else if (!require_abort_handling && !conf.check_halt_on_memory_access) {
            // Only a fault leads to the slow path, see FastmemCallback.
            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    mcl::bit_cast<u64>(code.getCurr()),
                    mcl::bit_cast<u64>(wrapped_fn),
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });
        } else
        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);

            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    mcl::bit_cast<u64>(code.getCurr()),
                    mcl::bit_cast<u64>(wrapped_fn),
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });

            EmitCheckMemoryAbort(ctx, inst, end.get());
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto src_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end.get());
            code.jmp(*end, code.T_NEAR);
        });
    }
    if (end) code.L(*end);

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Reg64{value_idx});
    }
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitMemoryWrite(AxxEmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());
    const auto fastmem_marker = ShouldFastmem(ctx, inst);

    if (!conf.page_table && !fastmem_marker) {
        // Neither fastmem nor page table: Use callbacks
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.Use(args[1], ABI_PARAM2);
            ctx.reg_alloc.Use(args[2], HostLoc::XMM1);
            ctx.reg_alloc.EndOfAllocScope();
            ctx.reg_alloc.HostCall(nullptr);
            code.CallFunction(memory_write_128);
        } else {
            ctx.reg_alloc.HostCall(nullptr, {}, args[1], args[2]);
            Devirtualize<callback>(conf.callbacks).EmitCall(code);
        }
        if (ordered) {
            code.mfence();
        }
        EmitCheckMemoryAbort(ctx, inst);
        return;
    }

    if (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const int value_idx = bitsize == 128
                            ? ctx.reg_alloc.UseXmm(args[2]).getIdx()
                            : (ordered ? ctx.reg_alloc.UseScratchGpr(args[2]).getIdx() : ctx.reg_alloc.UseGpr(args[2]).getIdx());

    const auto wrapped_fn = write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];
    const auto displacement = Displacement(inst);

    // A mirrored fastmem fault resumes directly from its access record.
    // Only a branch to deferred code needs labels that outlive this call.
    const bool direct = fastmem_marker && conf.silently_mirror_fastmem && !conf.check_halt_on_memory_access;
    Xbyak::Label unused;
    const SharedLabel abort = direct ? nullptr : GenSharedLabel();
    const SharedLabel end = direct ? nullptr : GenSharedLabel();

    if (fastmem_marker) {
        // Use fastmem
        bool require_abort_handling = false;
        const auto dest_ptr = displacement ? r13 + vaddr + *displacement
                                           : EmitFastmemVAddr(code, ctx, direct ? unused : *abort, vaddr, require_abort_handling);

        const auto location = EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);

        if (displacement) {
            // A fault leads to the fallback that takes the address in R14, and is told the sum.
            ASSERT(direct);
            const u64 resume = mcl::bit_cast<u64>(code.getCurr());
            const auto fallback = write_fallbacks[std::make_tuple(ordered, bitsize, 14, value_idx)];
            ctx.deferred_emits.emplace_back([=, this] {
                const u64 stub = DisplacedFallback(vaddr, *displacement, mcl::bit_cast<const void*>(fallback));
                fastmem_patch_info.emplace(
                    mcl::bit_cast<u64>(location),
                    FastmemPatchInfo{
                        resume,
                        stub,
                        *fastmem_marker,
                        conf.recompile_on_fastmem_failure,
                    });
            });
        } else if (!require_abort_handling && !conf.check_halt_on_memory_access) {
            // Only a fault leads to the slow path, see FastmemCallback.
            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    mcl::bit_cast<u64>(code.getCurr()),
                    mcl::bit_cast<u64>(wrapped_fn),
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });
        } else
        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);

            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    mcl::bit_cast<u64>(code.getCurr()),
                    mcl::bit_cast<u64>(wrapped_fn),
                    *fastmem_marker,
                    conf.recompile_on_fastmem_failure,
                });

            EmitCheckMemoryAbort(ctx, inst, end.get());
            code.jmp(*end, code.T_NEAR);
        });
    } else {
        // Use page table
        ASSERT(conf.page_table);
        const auto dest_ptr = EmitVAddrLookup(code, ctx, bitsize, *abort, vaddr);
        EmitWriteMemoryMov<bitsize>(code, dest_ptr, value_idx, ordered);

        ctx.deferred_emits.emplace_back([=, this, &ctx] {
            code.L(*abort);
            code.call(wrapped_fn);
            EmitCheckMemoryAbort(ctx, inst, end.get());
            code.jmp(*end, code.T_NEAR);
        });
    }
    if (end) code.L(*end);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[2].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        ctx.reg_alloc.HostCall(inst, {}, args[1]);

        code.mov(code.byte[code.State() + offsetof(AxxJitState, exclusive_state)], u8(1));
        code.mov(code.ABI_PARAM1, qword[code.State() + offsetof(AxxJitState, user_config)]);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr) -> T {
                return conf.global_monitor->ReadAndMark<T>(conf.processor_id, vaddr, [&]() -> T {
                    return (conf.callbacks->*callback)(vaddr);
                });
            });
        code.ZeroExtendFrom(bitsize, code.ABI_RETURN);
    } else {
        const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
        ctx.reg_alloc.Use(args[1], ABI_PARAM2);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(nullptr);

        code.mov(code.byte[code.State() + offsetof(AxxJitState, exclusive_state)], u8(1));
        code.mov(code.ABI_PARAM1, qword[code.State() + offsetof(AxxJitState, user_config)]);
        ctx.reg_alloc.AllocStackSpace(16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        if (ordered) {
            code.mfence();
        }
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& ret) {
                ret = conf.global_monitor->ReadAndMark<Vector>(conf.processor_id, vaddr, [&]() -> Vector {
                    return (conf.callbacks->*callback)(vaddr);
                });
            });
        code.movups(result, xword[rsp + ABI_SHADOW_SPACE]);
        ctx.reg_alloc.ReleaseStackSpace(16 + ABI_SHADOW_SPACE);

        ctx.reg_alloc.DefineValue(inst, result);
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemory(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor != nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const bool ordered = IsOrdered(args[3].GetImmediateAccType());

    if constexpr (bitsize != 128) {
        ctx.reg_alloc.HostCall(inst, {}, args[1], args[2]);
    } else {
        ctx.reg_alloc.Use(args[1], ABI_PARAM2);
        ctx.reg_alloc.Use(args[2], HostLoc::XMM1);
        ctx.reg_alloc.EndOfAllocScope();
        ctx.reg_alloc.HostCall(inst);
    }

    Xbyak::Label end;

    code.mov(code.ABI_RETURN, u32(1));
    code.cmp(code.byte[code.State() + offsetof(AxxJitState, exclusive_state)], u8(0));
    code.je(end);
    code.mov(code.byte[code.State() + offsetof(AxxJitState, exclusive_state)], u8(0));
    code.mov(code.ABI_PARAM1, qword[code.State() + offsetof(AxxJitState, user_config)]);
    if constexpr (bitsize != 128) {
        using T = mcl::unsigned_integer_of_size<bitsize>;

        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr, T value) -> u32 {
                return conf.global_monitor->DoExclusiveOperation<T>(conf.processor_id, vaddr,
                                                                    [&](T expected) -> bool {
                                                                        return (conf.callbacks->*callback)(vaddr, value, expected);
                                                                    })
                         ? 0
                         : 1;
            });
        if (ordered) {
            code.mfence();
        }
    } else {
        ctx.reg_alloc.AllocStackSpace(16 + ABI_SHADOW_SPACE);
        code.lea(code.ABI_PARAM3, ptr[rsp + ABI_SHADOW_SPACE]);
        code.movaps(xword[code.ABI_PARAM3], xmm1);
        code.CallLambda(
            [](AxxUserConfig& conf, Axx::VAddr vaddr, Vector& value) -> u32 {
                return conf.global_monitor->DoExclusiveOperation<Vector>(conf.processor_id, vaddr,
                                                                         [&](Vector expected) -> bool {
                                                                             return (conf.callbacks->*callback)(vaddr, value, expected);
                                                                         })
                         ? 0
                         : 1;
            });
        if (ordered) {
            code.mfence();
        }
        ctx.reg_alloc.ReleaseStackSpace(16 + ABI_SHADOW_SPACE);
    }
    code.L(end);

    EmitCheckMemoryAbort(ctx, inst);
}

/// The version of the 16 bytes at vaddr: 256 of them, 64 bytes apart.
template<typename JitState>
void EmitExclusiveVersion(BlockOfCode& code, Xbyak::Reg64 vaddr, Xbyak::Reg64 pointer) {
    code.lea(pointer, ptr[vaddr * 4]);
    code.and_(pointer.cvt32(), 0x3FC0);
    code.add(pointer, qword[code.State() + offsetof(JitState, exclusive_versions)]);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveReadMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveReadMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    if constexpr (ordered && bitsize == 128) {
        // Required for atomic 128-bit loads/stores
        ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
        ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
    }

    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const int value_idx = bitsize == 128 ? ctx.reg_alloc.ScratchXmm().getIdx() : ctx.reg_alloc.ScratchGpr().getIdx();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 tmp2 = ctx.reg_alloc.ScratchGpr();

    const auto wrapped_fn = read_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value_idx)];

    code.mov(code.byte[code.State() + offsetof(AxxJitState, exclusive_state)], u8(1));
    // First the version, then the value: see exclusive_versions in shared_code_patch.py.
    code.mov(qword[code.State() + offsetof(AxxJitState, exclusive_address)], vaddr);
    EmitExclusiveVersion<AxxJitState>(code, vaddr, tmp);
    code.mov(tmp2, qword[tmp]);
    code.mov(qword[code.State() + offsetof(AxxJitState, exclusive_version)], tmp2);

    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    if (fastmem_marker) {
        SharedLabel abort = GenSharedLabel(), end = GenSharedLabel();
        bool require_abort_handling = false;

        const auto src_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);

        const auto location = EmitReadMemoryMov<bitsize>(code, value_idx, src_ptr, ordered);

        fastmem_patch_info.emplace(
            mcl::bit_cast<u64>(location),
            FastmemPatchInfo{
                mcl::bit_cast<u64>(code.getCurr()),
                mcl::bit_cast<u64>(wrapped_fn),
                *fastmem_marker,
                conf.recompile_on_exclusive_fastmem_failure,
            });

        code.L(*end);

        if (require_abort_handling) {
            ctx.deferred_emits.emplace_back([=, this] {
                code.L(*abort);
                code.call(wrapped_fn);
                code.jmp(*end, code.T_NEAR);
            });
        }
    } else {
        code.call(wrapped_fn);
    }

    EmitWriteMemoryMov<bitsize>(code, code.State() + offsetof(AxxJitState, exclusive_value), value_idx, false);

    if constexpr (bitsize == 128) {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Xmm{value_idx});
    } else {
        ctx.reg_alloc.DefineValue(inst, Xbyak::Reg64{value_idx});
    }

    EmitCheckMemoryAbort(ctx, inst);
}

template<std::size_t bitsize, auto callback>
void AxxEmitX64::EmitExclusiveWriteMemoryInline(AxxEmitContext& ctx, IR::Inst* inst) {
    ASSERT(conf.global_monitor && conf.fastmem_pointer);
    if (!exception_handler.SupportsFastmem()) {
        EmitExclusiveWriteMemory<bitsize, callback>(ctx, inst);
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    constexpr bool ordered = true;

    const auto value = [&] {
        if constexpr (bitsize == 128) {
            ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RBX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
            ctx.reg_alloc.ScratchGpr(HostLoc::RDX);
            return ctx.reg_alloc.UseXmm(args[2]);
        } else {
            ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
            return ctx.reg_alloc.UseGpr(args[2]);
        }
    }();
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg32 status = ctx.reg_alloc.ScratchGpr().cvt32();
    const Xbyak::Reg64 tmp = ctx.reg_alloc.ScratchGpr();

    const auto wrapped_fn = exclusive_write_fallbacks[std::make_tuple(ordered, bitsize, vaddr.getIdx(), value.getIdx())];

    SharedLabel end = GenSharedLabel(), unlock = GenSharedLabel();

    code.mov(status, u32(1));
    code.cmp(code.byte[code.State() + offsetof(AxxJitState, exclusive_state)], u8(0));
    code.je(*end, code.T_NEAR);
    code.cmp(qword[code.State() + offsetof(AxxJitState, exclusive_address)], vaddr);
    code.jne(*end, code.T_NEAR);
    code.mov(code.byte[code.State() + offsetof(AxxJitState, exclusive_state)], u8(0));

    // Even to odd: this thread alone goes on, and every other reservation is lost.
    code.mov(rax, qword[code.State() + offsetof(AxxJitState, exclusive_version)]);
    code.test(al, 1);
    code.jnz(*end, code.T_NEAR);
    EmitExclusiveVersion<AxxJitState>(code, vaddr, tmp);
    code.lea(status.cvt64(), ptr[rax + 1]);
    code.lock();
    code.cmpxchg(qword[tmp], status.cvt64());
    code.mov(status, u32(1));
    code.jne(*end, code.T_NEAR);

    if constexpr (bitsize == 128) {
        code.mov(rax, qword[code.State() + offsetof(AxxJitState, exclusive_value) + 0]);
        code.mov(rdx, qword[code.State() + offsetof(AxxJitState, exclusive_value) + 8]);
        if (code.HasHostFeature(HostFeature::SSE41)) {
            code.movq(rbx, value);
            code.pextrq(rcx, value, 1);
        } else {
            code.movaps(xmm0, value);
            code.movq(rbx, xmm0);
            code.punpckhqdq(xmm0, xmm0);
            code.movq(rcx, xmm0);
        }
    } else {
        EmitReadMemoryMov<bitsize>(code, rax.getIdx(), code.State() + offsetof(AxxJitState, exclusive_value), false);
    }

    const auto fastmem_marker = ShouldFastmem(ctx, inst);
    if (fastmem_marker) {
        SharedLabel abort = GenSharedLabel();
        bool require_abort_handling = false;

        const auto dest_ptr = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling, tmp);

        const auto location = code.getCurr();

        if constexpr (bitsize == 128) {
            code.lock();
            code.cmpxchg16b(ptr[dest_ptr]);
        } else {
            switch (bitsize) {
            case 8:
                code.lock();
                code.cmpxchg(code.byte[dest_ptr], value.cvt8());
                break;
            case 16:
                code.lock();
                code.cmpxchg(word[dest_ptr], value.cvt16());
                break;
            case 32:
                code.lock();
                code.cmpxchg(dword[dest_ptr], value.cvt32());
                break;
            case 64:
                code.lock();
                code.cmpxchg(qword[dest_ptr], value.cvt64());
                break;
            default:
                UNREACHABLE();
            }
        }

        code.setnz(status.cvt8());

        ctx.deferred_emits.emplace_back([=, this] {
            code.L(*abort);
            code.call(wrapped_fn);

            fastmem_patch_info.emplace(
                mcl::bit_cast<u64>(location),
                FastmemPatchInfo{
                    mcl::bit_cast<u64>(code.getCurr()),
                    mcl::bit_cast<u64>(wrapped_fn),
                    *fastmem_marker,
                    conf.recompile_on_exclusive_fastmem_failure,
                });

            code.cmp(al, 0);
            code.setz(status.cvt8());
            code.movzx(status.cvt32(), status.cvt8());
            code.jmp(*unlock, code.T_NEAR);
        });
    } else {
        code.call(wrapped_fn);
        code.cmp(al, 0);
        code.setz(status.cvt8());
        code.movzx(status.cvt32(), status.cvt8());
    }

    // Only the thread that made it odd writes it: a plain add will do, and a store is a release.
    code.L(*unlock);
    EmitExclusiveVersion<AxxJitState>(code, vaddr, tmp);
    code.add(qword[tmp], 1);

    code.L(*end);

    ctx.reg_alloc.DefineValue(inst, status);

    EmitCheckMemoryAbort(ctx, inst);
}

#undef AxxEmitX64
#undef AxxEmitContext
#undef AxxJitState
#undef AxxUserConfig
