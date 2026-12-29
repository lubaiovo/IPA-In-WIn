// ipa-runner shared code
/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <intrin.h>
#include <iterator>
#include <map>
#include <mutex>
#include <memory>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <vector>

#include <mcl/assert.hpp>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

class RegAlloc;

struct A64EmitContext final : public EmitContext {
    A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block);

    A64::LocationDescriptor Location() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A64::UserConfig& conf;

    /// A branch out of the middle of the block. Its code stores the guest state
    /// that the rest of the block keeps in host registers.
    struct SideExit {
        u32 displacement;
        u64 target;
        bool back;
        struct Store {
            IR::Opcode op;
            size_t index;
            std::optional<u64> immediate;
            HostLoc location;
        };
        std::vector<Store> stores;
        bool flags = false, carry_inverted = false;  // NZCV is in the host flags
    };
    std::shared_ptr<SideExit> side_exit;
    std::vector<std::pair<const IR::Inst*, u32>> constant_exit_flags;
};

/// Address space whose pages are charged when they are committed.
void* ReserveRecords(size_t bytes);
void CommitRecords(void* at, size_t bytes);
void ReleaseRecords(void* base);

/// The records of a code buffer: like a std::vector, but it never moves and takes memory only for what it holds. Every
/// guest process has three of these; a service needs a few hundred KiB, a large App 100 MiB and more.
template<typename T, size_t kCapacity>
class RecordArray {
public:
    RecordArray() : data_(static_cast<T*>(ReserveRecords(kCapacity * sizeof(T)))) {}
    ~RecordArray() { ReleaseRecords(data_); }
    RecordArray(const RecordArray&) = delete;
    RecordArray& operator=(const RecordArray&) = delete;

    size_t size() const { return size_; }
    bool empty() const { return !size_; }
    T* data() { return data_; }
    const T* data() const { return data_; }
    T& operator[](size_t i) { return data_[i]; }
    const T& operator[](size_t i) const { return data_[i]; }
    T& back() { return data_[size_ - 1]; }
    void push_back(const T& value) {
        const T copy = value;
        Commit(size_ + 1);
        data_[size_++] = copy;
    }
    /// Grows only; the new records are zero.
    void resize(size_t count) {
        Commit(count);
        size_ = count;
    }

private:
    static_assert(std::is_trivially_copyable_v<T>);
    void Commit(size_t count) {
        constexpr size_t kStep = size_t(256) << 10;
        const size_t bytes = count * sizeof(T);
        if (bytes <= committed_) return;
        if (count > kCapacity) throw std::bad_alloc();
        const size_t wanted = std::min((bytes + kStep - 1) / kStep * kStep, kCapacity * sizeof(T));
        CommitRecords(reinterpret_cast<u8*>(data_) + committed_, wanted - committed_);
        committed_ = wanted;
    }
    T* data_;
    size_t size_ = 0, committed_ = 0;
};

/// The part of a mapped file of translations that the index beside it describes (a64_interface.cpp). The index has a
/// hash of each page, taken when the whole file was compared with its checksums. A launch compares a page when it uses
/// something of it for the first time: it reads no others, and takes nothing that has changed since.
class StoredPages {
public:
    static constexpr u64 kPage = 4096;
    /// `damaged` is called once, by the first thread that finds a page changed.
    void Set(const u8* base, u64 bytes, const u32* hashes, std::function<void()> damaged) {
        known_ = std::make_unique<std::atomic<u64>[]>(size_t(bytes / kPage / 64 + 1));
        base_ = base, bytes_ = bytes, hashes_ = hashes, damaged_ = std::move(damaged);
    }
    void Clear() { base_ = nullptr, bytes_ = 0, hashes_ = nullptr, known_.reset(), damaged_ = {}; }
    /// The same bytes at another address.
    void Move(const u8* base) { base_ = base; }
    /// Whether [at, at + size) can be used. What is not in the described part was compared as a whole before.
    bool Good(const u8* at, size_t size) const {
        const u64 begin = u64(at - base_);
        if (begin >= bytes_ || !size) return true;
        const u64 last = std::min(begin + size, bytes_) - 1;
        for (u64 page = begin / kPage; page <= last / kPage; ++page)
            if (!(known_[size_t(page / 64)].load(std::memory_order_relaxed) >> (page % 64) & 1) && !Check(page)) return false;
        return true;
    }
    bool Damaged() const { return found_.load(std::memory_order_relaxed); }
    static u32 Hash(u64 page, const u8* data, size_t size);

private:
    bool Check(u64 page) const;
    const u8* base_ = nullptr;
    u64 bytes_ = 0;
    const u32* hashes_ = nullptr;
    std::unique_ptr<std::atomic<u64>[]> known_;  // a bit for each page that was compared
    std::function<void()> damaged_;
    mutable std::atomic<bool> found_{false};
};

/// Records that never change. Those of stored translations stay where they are, in the mapped file.
template<typename T, size_t kCapacity>
class StoredRecords {
public:
    explicit StoredRecords(const StoredPages& pages) : pages_(pages) {}
    size_t size() const { return stored_ + own_.size(); }
    bool empty() const { return !size(); }
    /// Those in the file; they come first.
    size_t stored() const { return stored_; }
    T& back() { return own_.back(); }
    void push_back(const T& value) { own_.push_back(value); }
    void resize(size_t count) { own_.resize(count - stored_); }
    /// `count` more records at `data`, which needs no alignment. Before any push_back.
    void Attach(const u8* data, size_t count) {
        if (!count) return;
        parts_.push_back({stored_, data});
        stored_ += count;
        while (near_.size() * kNear < stored_) near_.push_back(u32(parts_.size() - 1));
    }
    /// All zero when that page of the file is damaged.
    T operator[](size_t i) const {
        if (i >= stored_) return own_[i - stored_];
        T value{};
        if (const u8* const at = At(i); pages_.Good(at, sizeof(T))) std::memcpy(&value, at, sizeof(T));
        return value;
    }
    /// Whether the stored ones of [first, last) can be used.
    bool Good(size_t first, size_t last) const {
        for (last = std::min(last, stored_); first < last;) {
            const Part& part = PartOf(first);
            const size_t next = &part == &parts_.back() ? stored_ : (&part + 1)->first;
            const size_t n = std::min(last, next) - first;
            if (!pages_.Good(part.data + (first - part.first) * sizeof(T), n * sizeof(T))) return false;
            first += n;
        }
        return true;
    }
    /// The records from `first` on, none of them stored ones.
    const T* From(size_t first) const { return own_.data() + (first - stored_); }

protected:
    struct Part {
        size_t first;
        const u8* data;
    };
    const Part& PartOf(size_t i) const {
        // A large file has some hundred segments, but few of them meet in one place.
        const size_t slot = i / kNear;
        const Part* part = &parts_[near_[slot]];
        const Part* const last = slot + 1 < near_.size() ? &parts_[near_[slot + 1]] : &parts_.back();
        if (part != last) part = std::upper_bound(part, last + 1, i, [](size_t at, const Part& p) { return at < p.first; }) - 1;
        return *part;
    }
    const u8* At(size_t i) const {
        const Part& part = PartOf(i);
        return part.data + (i - part.first) * sizeof(T);
    }
    const StoredPages& pages_;
    static constexpr size_t kNear = 4096;
    std::vector<Part> parts_;
    std::vector<u32> near_;  // the part of each record whose number is a multiple of kNear
    size_t stored_ = 0;
    RecordArray<T, kCapacity> own_;
};

/// The blocks. `retired` is all that changes about one after it is complete: for a stored block that is kept here, not
/// in the file. Reading a record gives a copy, whose `retired` is as of then.
template<typename T, size_t kCapacity>
class BlockRecords : public StoredRecords<T, kCapacity> {
    using Base = StoredRecords<T, kCapacity>;

public:
    using Base::Base;
    /// A damaged one counts as retired: no code is at offset 0.
    T operator[](size_t i) const {
        T block = Base::operator[](i);
        if (i < this->stored_ && (!block.code || (retired_ && retired_[i / 64].load(std::memory_order_relaxed) >> (i % 64) & 1))) block.retired = 1;
        return block;
    }
    void Attach(const u8* data, size_t count) = delete;
    void Attach(const std::vector<std::pair<const u8*, size_t>>& parts) {
        for (const auto& [data, count] : parts) Base::Attach(data, count);
        if (this->stored_) retired_ = std::make_unique<std::atomic<u64>[]>(this->stored_ / 64 + 1);
    }
    /// Under the emission lock, like everything that changes a record.
    void Retire(size_t i) {
        if (i < this->stored_) retired_[i / 64].fetch_or(u64(1) << (i % 64), std::memory_order_relaxed);
        else this->own_[i - this->stored_].retired = 1;
    }
    /// The block whose hot code has this offset. They are recorded in the order of their code. size() when there is none.
    size_t Covering(u32 offset) const {
        const auto covers = [&](size_t i) {
            const T block = (*this)[i];
            return block.code && offset - block.code < block.code_bytes;
        };
        size_t low = 0, high = this->size();
        while (low < high) {
            const size_t middle = low + (high - low) / 2;
            if ((*this)[middle].code <= offset) low = middle + 1;
            else high = middle;
        }
        if (low && covers(low - 1)) return low - 1;
        // A damaged record on the way can lead astray. Without one, this is the end of the process anyway.
        for (size_t i = this->size(); i--;)
            if (covers(i)) return i;
        return this->size();
    }

private:
    std::unique_ptr<std::atomic<u64>[]> retired_;  // a bit for each stored block
};

class A64EmitX64 final : public EmitX64 {
public:
    struct BlockRecord {
        u64 location, guest_hash;
        u32 code, code_bytes, guest_bytes;
        u32 cold_code, cold_bytes;
        u32 first_access, accesses;
        u32 retired;
        s32 guest_start_delta = 0; // a nearby inlined leaf can precede the block entry
        u32 falls_through = 0;     // into the block of the next record, without a jump
    };
    struct AccessRecord {  // a host instruction that may fault, as offsets from the start of the buffer
        u32 rip, resume, callback;
        u32 name : 31, recompile : 1;
    };
    struct LinkSite {  // a 32-bit displacement that leads to `stub` until `target` is compiled
        u32 displacement, stub;
        u64 target;
    };
    // Read and replaced by all threads without a lock, always both halves at once: cmpxchg16b, and an aligned 16-byte
    // load, which is atomic on processors with AVX (Intel SDM volume 3, 9.1.1). Two loads can
    // straddle a replacement, and comparing the location before and after the pointer misses one that came back.
    struct alignas(16) FastDispatchEntry {
        u64 key;  // location descriptor + 1; both 0 when empty
        const void* code_ptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
    static size_t DispatchIndex(u64 location, u32 mask) { return size_t(_mm_crc32_u64(0, location)) & mask; }

    using LinkFunction = CodePtr (*)(void* jit, u32 site);
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, LinkFunction link, std::mutex* mutex);

    // Guarded by the owner's mutex, which Emit's caller holds.
    // The code buffer is full long before any of them.
    StoredPages stored_pages;
    BlockRecords<BlockRecord, size_t(1) << 25> blocks{stored_pages};
    StoredRecords<AccessRecord, size_t(1) << 27> accesses{stored_pages};
    StoredRecords<LinkSite, size_t(1) << 26> link_sites{stored_pages};
    std::function<CodePtr(IR::LocationDescriptor)> find_block;
    static constexpr u64 kStoredPage = 4096;
    std::function<void(IR::LocationDescriptor)> invalidate;
    std::function<void(u32)> need_fallback;
    void RedirectRetiredBlock(const BlockRecord& block);
    ~A64EmitX64() override;

    /**
     * Emit host machine code for a basic block with intermediate representation `block`.
     * @note block is modified.
     */
    /// `next`: the location that the caller emits directly after this block, where the block goes to at its end.
    BlockDescriptor Emit(IR::Block& block, std::optional<u64> next = {});
    /// The one location that the end of a block leads to: after a jump forward, or after the function that it calls returned.
    static std::optional<u64> NextLocation(const IR::Block& block);
    const bool trace_dispatch;
    bool discarding = false;  // what is emitted now is taken back
    bool terminal_pc_in_rax = false;  // the last SetPC left the PC there instead of storing it; until the terminal
    /// The accesses of the block at `location` that kept faulting and are emitted as calls (FastmemCallback).
    std::vector<unsigned> CheckedAccesses(IR::LocationDescriptor location) const {
        std::vector<unsigned> names;
        for (auto it = fastmem_faults.lower_bound({location, 0}); it != fastmem_faults.end() && std::get<0>(it->first) == location; ++it)
            if (it->second >= fastmem_fault_limit) names.push_back(std::get<1>(it->first));
        return names;
    }
    void CheckAccess(IR::LocationDescriptor location, unsigned name) { fastmem_faults[{location, name}] = fastmem_fault_limit; }

    void ClearCache() override;


protected:
    const A64::UserConfig conf;
    LinkFunction link;
    std::mutex* mutex;

    struct PendingLink {
        u32 displacement;
        u64 target;
    };
    std::vector<PendingLink> pending_links;
    void EmitLink(std::initializer_list<u8> opcode, IR::LocationDescriptor target);
    void EmitLinkStubs();

    struct PendingHalt {
        u32 displacement;
        u64 target;
    };
    std::vector<PendingHalt> pending_halts;

    /// The call that ends the block, from PushRSB until the terminal pushes the return address.
    struct PendingReturn {
        u64 target;
        bool link_register;  // X30 gets the address too, see SetsLinkRegisterForPush
    };
    std::optional<PendingReturn> pending_return;
    /// The guest's return address in RCX, and in X30 if the block left that to the call.
    std::optional<IR::LocationDescriptor> TakeReturn();
    /// Pushes RCX as the return address of the host CALL that follows.
    void EmitPushReturn();
    void EmitCallLimit(std::optional<u64> target);
    /// The last jump of a block, or nothing when `target` is emitted there.
    void EmitLastLink(IR::LocationDescriptor target);
    std::optional<u64> next_location;
    bool falls_through = false;
    void EmitDropStaleReturns(A64EmitContext& ctx);
    /// Code that the terminal leaves for the cold region.
    struct PendingStub {
        enum class Kind { CallLimit, DispatchMiss } kind;
        u32 displacement;
        const u8* back;
        std::optional<u64> target;  // CallLimit: location of the function, unless its PC is in RAX
    };
    std::vector<PendingStub> pending_stubs;
    /// Go to `target` unless a halt was requested.
    void EmitLinkUnlessHalted(IR::LocationDescriptor target);
    void EmitExit(A64EmitContext& ctx, IR::Inst* inst, u8 condition, u64 target, bool back);
    void EmitExitStores(const A64EmitContext::SideExit& exit, RegAlloc& reg_alloc);
    void EmitExitStore(A64EmitContext& ctx, IR::Inst* inst);
    template<size_t bitsize>
    void EmitExitIfZero(A64EmitContext& ctx, IR::Inst* inst);
    template<size_t bitsize>
    void EmitExitIfBit(A64EmitContext& ctx, IR::Inst* inst);

    void (*memory_read_128)();
    void (*memory_write_128)();
    void (*memory_exclusive_write_128)();
    void GenMemory128Accessors();

    // GenFastmemFallbacks fills a dense table for widths 8..128 and the
    // sixteen x64 register indices. Keep its emission order and lookup keys.
    struct FallbackTable {
        using Entry = void (*)();
        using Key = std::tuple<bool, size_t, int, int>;
        Entry entries[2][5][16][16]{};

        Entry& operator[](Key key) {
            const auto [ordered, bits, address, value] = key;
            DEBUG_ASSERT(bits >= 8 && bits <= 128 && std::has_single_bit(bits));
            DEBUG_ASSERT(unsigned(address) < 16 && unsigned(value) < 16);
            return entries[ordered][std::countr_zero(bits) - 3][address][value];
        }
        Entry at(Key key) {
            const auto entry = (*this)[key];
            ASSERT(entry);
            return entry;
        }
    };
    FallbackTable read_fallbacks, write_fallbacks, exclusive_write_fallbacks;
    void GenFastmemFallbacks();

    const void* terminal_handler_halt = nullptr;
    const void* terminal_handler_limit = nullptr;
    const void* terminal_handler_call_limit = nullptr;
    const void* terminal_handler_rsb_miss = nullptr;
    const void* terminal_handler_dispatch_miss = nullptr;
    const void* terminal_handler_process = nullptr;
    const void* terminal_handler_link = nullptr;
    const u8* link_tail = nullptr;  // most recent immutable JMP to terminal_handler_link
    void FoldAddresses(IR::Block& block, A64EmitContext& ctx);
    void EmitTerminalPC();
    void EmitTargetLookup(const void* miss);
    void EmitDispatch();
    void GenTerminalHandlers();

    // Microinstruction emitters
    void EmitPushRSB(EmitContext& ctx, IR::Inst* inst);
    void EmitFPCompare(A64EmitContext& ctx, IR::Inst* inst, bool single);
    void EmitFPCompare32(A64EmitContext& ctx, IR::Inst* inst) { EmitFPCompare(ctx, inst, true); }
    void EmitFPCompare64(A64EmitContext& ctx, IR::Inst* inst) { EmitFPCompare(ctx, inst, false); }
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) void EmitA64##name(A64EmitContext& ctx, IR::Inst* inst);
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const override;

    // Fastmem information
    using DoNotFastmemMarker = std::tuple<IR::LocationDescriptor, unsigned>;
    struct FastmemPatchInfo {
        u64 resume_rip;
        u64 callback;
        DoNotFastmemMarker marker;
        bool recompile;
    };
    // A fault at a displaced access needs a LEA and a jump to a prelude
    // fallback. Keep a bounded set of these immutable pairs per code buffer.
    struct DisplacedStub {
        u32 fallback, reg;
        s32 displacement;
        u32 offset;
    };
    static constexpr unsigned kStubBits = 12;
    std::array<DisplacedStub, 1 << kStubBits> displaced_stubs{};
    u64 DisplacedFallback(Xbyak::Reg64 address, s32 displacement, const void* fallback);

    struct AccessRecorder {
        A64EmitX64& emitter;
        void emplace(u64 location, FastmemPatchInfo info);
    } fastmem_patch_info{*this};
    // A first touch can race a VM map writer or another fault. Count only
    // faults, never successful accesses. Protected by the emitter mutex.
    static constexpr unsigned fastmem_fault_limit = 8;
    std::map<DoNotFastmemMarker, unsigned> fastmem_faults;
    std::optional<DoNotFastmemMarker> ShouldFastmem(A64EmitContext& ctx, IR::Inst* inst) const;
    FakeCall FastmemCallback(u64 rip);

    // Memory access helpers
    template<std::size_t bitsize>
    void EmitAtomicRMW(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize>
    void EmitAtomicCAS(A64EmitContext& ctx, IR::Inst* inst);
    void EmitCheckMemoryAbort(A64EmitContext& ctx, IR::Inst* inst, Xbyak::Label* end = nullptr);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A64EmitContext& ctx, IR::Inst* inst);

    // Terminal instruction emitters
    void EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::ReturnToDispatch terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::PopRSBHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::FastDispatchHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;

    // Patching
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;
};

}  // namespace Dynarmic::Backend::X64
