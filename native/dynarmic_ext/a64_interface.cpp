/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 *
 * ipa-runner replacement for backend/x64/a64_interface.cpp (dynarmic a41c380):
 * Jit keeps only the guest register state. Code lives in a SharedCode that any
 * number of Jits on any number of threads use at the same time.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/bit_cast.hpp>
#include <mcl/scope_exit.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <intrin.h>
#include <windows.h>

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/common/atomic.h"
#include "dynarmic/common/x64_disassemble.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/ipa_shared_code.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"

extern "C" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;

// Sample only from this Jit's owning thread, at SVC boundaries or on teardown.
void Dynarmic::Backend::X64::A64JitState::ReportDispatch(A64JitState* state) {
    const auto& cfg = *static_cast<const Dynarmic::A64::UserConfig*>(state->user_config);
    const auto now = u64(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    if (state->last_dispatch_us && now - state->last_dispatch_us < 100000) return;
    state->last_dispatch_us = now;
    std::fprintf(stderr, "[dispatch] cpu=%p id=%zu us=%llu pushes=%llu indirect=%llu miss=%llu returns=%llu rsb_miss=%llu fallback=%llu slow=%llu slots=%u\n",
                 state->callbacks, size_t(cfg.processor_id), now, state->pushes, state->indirect, state->indirect_miss,
                 state->returns, state->return_miss, state->return_lookup, state->return_slow, state->dispatch_mask + 1);
}

namespace Dynarmic::A64 {

using namespace Backend::X64;

namespace {

/// Zero-filled memory that is only charged when touched.
template<typename T>
class LazyArray {
public:
    explicit LazyArray(size_t count)
            : data_(static_cast<T*>(VirtualAlloc(nullptr, count * sizeof(T), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {
        if (!data_) throw std::bad_alloc();
    }
    ~LazyArray() { VirtualFree(data_, 0, MEM_RELEASE); }
    LazyArray(const LazyArray&) = delete;
    T* data() const { return data_; }
    T& operator[](size_t i) const { return data_[i]; }

private:
    T* data_;
};

/// Location -> code offset. Lookups take no lock; insertion and replacement are
/// serialized by Generation::mutex. Values may become 0. The table grows with
/// what a process runs: a small service has 30,000 blocks, a large App two
/// million and more after a few minutes.
class DirectoryShard {
public:
    static constexpr unsigned kBits = 6;
    static u64 Hash(u64 location) { return location * 0x9E3779B97F4A7C15ULL; }
    DirectoryShard() { Resize(size_t(1) << (16 - kBits)); }

    u64 Find(u64 location) const {
        const u64 key = location + 1;
        const Table& table = *current.load(std::memory_order_acquire);
        for (size_t i = table.Hash(location);; i = (i + 1) & table.mask) {
            const u64 found = table.slots[i].key.load(std::memory_order_acquire);
            if (found == key) return table.slots[i].value.load(std::memory_order_acquire);
            if (!found) return 0;
        }
    }
    void Set(u64 location, u64 value, size_t shard) {
        if (Store(*current.load(std::memory_order_relaxed), location, value)) Reserve(0, shard);
    }
    /// Makes room for `more` further locations.
    void Reserve(size_t more, size_t shard) {
        size_t capacity = current.load(std::memory_order_relaxed)->mask + 1;
        const size_t before = capacity;
        // Stagger the old 5/8 load threshold by +/- 1/16. Even a
        // uniform stream of PCs should not resize all shards at once.
        const size_t limit = 9 * (1u << kBits) / 2 + shard;
        while (used + more >= capacity * limit / (8u << kBits)) capacity *= 2;
        if (capacity != before) Resize(capacity);
    }

private:
    struct Slot {
        std::atomic<u64> key, value;
    };
    struct Table {
        explicit Table(size_t capacity) : slots(capacity), mask(capacity - 1), shift(64 - std::countr_zero(capacity)) {}
        size_t Hash(u64 location) const { return size_t((DirectoryShard::Hash(location) << kBits) >> shift); }
        LazyArray<Slot> slots;
        size_t mask;
        int shift;
    };
    /// True when a key was added.
    bool Store(Table& table, u64 location, u64 value) {
        const u64 key = location + 1;
        for (size_t i = table.Hash(location);; i = (i + 1) & table.mask) {
            const u64 found = table.slots[i].key.load(std::memory_order_relaxed);
            if (found == key) {
                table.slots[i].value.store(value, std::memory_order_release);
                return false;
            }
            if (!found) {
                table.slots[i].value.store(value, std::memory_order_release);
                table.slots[i].key.store(key, std::memory_order_release);
                ++used;
                return true;
            }
        }
    }
    void Resize(size_t capacity) {
        auto table = std::make_unique<Table>(capacity);
        used = 0;
        if (const Table* old = current.load(std::memory_order_relaxed))
            for (size_t i = 0; i <= old->mask; ++i)
                if (const u64 value = old->slots[i].value.load(std::memory_order_relaxed))
                    Store(*table, old->slots[i].key.load(std::memory_order_relaxed) - 1, value);
        current.store(table.get(), std::memory_order_release);
        // A thread can still be looking something up in the one before. What
        // it finds there was current when it began, as with a single table.
        tables.push_back(std::move(table));
    }
    std::atomic<Table*> current{nullptr};
    std::vector<std::unique_ptr<Table>> tables;
    size_t used = 0;
};

using BlockList = decltype(A64EmitX64::blocks);

/// Location -> number of a stored block, for a run of them. Written once. An entry has only the number, and ten more
/// bits of the hash so that few others are looked at: the location is in the record of the block, which also shows an
/// entry that is not right. Three million blocks take 20 MiB, shared by all processes when it is part of a mapped file.
struct LocationTable {
    static constexpr unsigned kNumberBits = 22;
    static constexpr u32 kNumber = (u32(1) << kNumberBits) - 1;
    static constexpr size_t kNone = ~size_t(0);
    static_assert(shared_code_most_loaded < kNumber);
    static u64 Slots(u64 blocks) { return blocks * 5 / 3 + 1; }

    const u32* slots = nullptr;  // 0: empty, otherwise the number plus one
    u64 capacity = 0;
    size_t first = 0, count = 0;  // its blocks

    template<typename LocationOf>
    static u64 Slot(const u32* slots, u64 capacity, u64 location, const LocationOf& location_of) {
        const u64 hash = DirectoryShard::Hash(location);
        const u32 tag = u32(hash >> 22) << kNumberBits;
        u64 at = __umulh(hash, capacity);
        for (u64 probes = 0; probes < capacity; ++probes) {
            const u32 slot = slots[at];
            if (!slot || ((slot & ~kNumber) == tag && location_of((slot & kNumber) - 1) == location)) break;
            if (++at == capacity) at = 0;
        }
        return at;
    }
    /// A later block replaces an earlier one with the same location.
    template<typename LocationOf>
    static void Insert(u32* slots, u64 capacity, u64 location, u32 number, const LocationOf& location_of) {
        slots[Slot(slots, capacity, location, location_of)] = u32(DirectoryShard::Hash(location) >> 22) << kNumberBits | (number + 1);
    }
    size_t Find(u64 location, const BlockList& blocks) const {
        if (!count) return kNone;
        const auto location_of = [&](size_t number) { return number < count ? blocks[first + number].location : ~u64(0); };
        const u32 slot = slots[Slot(slots, capacity, location, location_of)];
        const size_t number = size_t(slot & kNumber) - 1;
        // Without an empty slot, which only a damaged table has none of, the search ends anywhere.
        return slot && location_of(number) == location ? first + number : kNone;
    }
};

// Resizing runs under the emission lock. Use the top hash bits to keep
// each rebuild small, even when millions of blocks are already running.
//
// It has what this process published and nothing of the other stored blocks:
// those are in read-only tables, looked at when the location is not here. So
// whoever decides about a stored block leaves an entry here that hides it.
class Directory {
public:
    // Below shared_code_load_limit: what is compiled ahead must leave room in
    // the file for the code that an App turns out to run.
    static constexpr size_t kSpeculationLimit = size_t(3) << 20;
    static_assert(kSpeculationLimit < shared_code_most_loaded);
    static constexpr u64 kUnverified = u64(1) << 63;  // low bits: index into the generation's block records

    explicit Directory(const BlockList& blocks) : blocks(blocks) {}
    /// The code that can run, or 0.
    u64 Published(u64 location) const {
        const u64 value = shards[Index(location)].Find(location);
        return value & kGone ? 0 : value;
    }
    /// That, or kUnverified and the number of a stored block. This order: an entry that another thread makes between
    /// the two looks is missed as if it had come a moment later, and whoever acts on kUnverified looks again under the
    /// emission lock. No entry is ever removed for a location that is in a table.
    u64 Find(u64 location) const {
        const u64 value = shards[Index(location)].Find(location);
        if (!value) return Stored(location);
        return value & kGone ? 0 : value;
    }
    /// For the location of a stored block that Find has returned: whether it would still do so.
    bool Undecided(u64 location) const { return !shards[Index(location)].Find(location); }
    void Set(u64 location, u64 value) {
        if (!value && Stored(location)) value = kGone;
        shards[Index(location)].Set(location, value, Index(location));
    }
    void Reserve(size_t more) {
        for (size_t i = 0; i < shards.size(); ++i) shards[i].Reserve((more + shards.size() - 1) / shards.size(), i);
    }
    /// Before any lookup. The tables of a file from its start on; a later one has the newer blocks.
    std::array<LocationTable, 2> tables;

private:
    static constexpr u64 kGone = u64(1) << 62;  // nothing, and the table must not be asked
    u64 Stored(u64 location) const {
        for (size_t i = tables.size(); i--;)
            if (const size_t number = tables[i].Find(location, blocks); number != LocationTable::kNone) return kUnverified | number;
        return 0;
    }
    static size_t Index(u64 location) { return DirectoryShard::Hash(location) >> (64 - DirectoryShard::kBits); }
    const BlockList& blocks;
    std::array<DirectoryShard, size_t(1) << DirectoryShard::kBits> shards;
};

u64 HashChunk(const void* data, size_t size, u64 h) {
    const u8* p = static_cast<const u8*>(data);
    for (; size >= 8; size -= 8, p += 8) {
        u64 word;
        std::memcpy(&word, p, 8);
        h = (h ^ word) * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 32;
    }
    for (; size; --size, ++p) h = (h ^ *p) * 0x100000001b3ULL;
    return h;
}

u64 HashBytes(const void* data, size_t size) {
    return HashChunk(data, size, 0xcbf29ce484222325ULL ^ size);
}

// --- File format -------------------------------------------------------------
// FileHeader, then any number of segments. A segment holds everything emitted
// between two saves; an incomplete last segment is ignored.
//
// Code calls the host through one table (BlockOfCode::HostCalls), some dozens
// of functions in all. Where they are changes with every build of the host
// executable, so the file has none of their addresses: for each block that
// first needed new entries it has the guest instructions, and Load emits those
// blocks again, which fills the table in the same order (CallOrigin).
constexpr u64 kHintsMagic = 0x3630434854414E49ULL;    // format 06: payload checksum only
constexpr u64 kFileMagic = 0x3730434854414E49ULL;     // format 07: header and payload
constexpr u64 kSegmentMagic = 0x3130474553435049ULL;
struct FileHeader {
    u64 magic, identity, layout, reserved;
};
struct SegmentHeader {
    u64 magic, checksum;
    u64 code_offset, code_size;
    u64 cold_offset, cold_size;
    u64 constant_first, constants;
    u64 call_first, calls;
    u64 origins;  // in 64-bit words, see CallOrigin
    u64 blocks, accesses, links;
    bool Fits(u64 remaining) const {
        // Bound the factors before multiplying untrusted counts.
        return code_size <= remaining && cold_size <= remaining && constants <= remaining / 16 &&
               origins <= remaining / 8 && blocks <= remaining / sizeof(A64EmitX64::BlockRecord) &&
               accesses <= remaining / sizeof(A64EmitX64::AccessRecord) && links <= remaining / sizeof(A64EmitX64::LinkSite) &&
               Payload() <= remaining;
    }
    u64 ChecksumSeed() const {
        // The same payload size admits different code and record boundaries.
        // Include the fields that determine how the bytes are interpreted.
        auto header = *this;
        header.checksum = 0;
        return HashBytes(&header, sizeof header);
    }
    u64 Payload() const {
        return code_size + cold_size + constants * 16 + origins * 8 + blocks * sizeof(A64EmitX64::BlockRecord) +
               accesses * sizeof(A64EmitX64::AccessRecord) + links * sizeof(A64EmitX64::LinkSite);
    }
};

// --- Index -------------------------------------------------------------------
// <file>.index makes the start of a large file of segments usable without reading it. Load would otherwise read all of
// it for the checksums, and every block record for the table of locations: a second and more of a launch when the file is
// not in memory. The owner of the file writes the index in the background (Generation::Index), after what it describes
// is on the disk and every checksum was compared. A file is complete without one, and is never changed for it.
//
// IndexHeader, the headers of the segments, their constants and origins, a hash for each page of that part of the file,
// for each kLinkGroup blocks their first link; then, from the next page on, a LocationTable.
//
// None of it is taken on trust, because either file can be cut, exchanged, restored from a copy or damaged without the
// other. What is before the table has a checksum. The file must have the last of these segments where the index says,
// which shows a file that was cut or went on differently: segments are only ever added at the end. And whatever it is, a
// page of it is compared with its hash before anything in it is used (StoredPages). An entry of the table leads to a
// block that has its own location, and to nothing else than another translation when it is wrong or missing.
constexpr u64 kIndexMagic = 0x3130584449415049ULL;
constexpr size_t kLinkGroup = 64;
struct IndexHeader {
    u64 magic, checksum;  // of everything before the table, with 0 here
    u64 identity, layout;
    u64 file_bytes;  // up to the end of the last segment that it describes
    u64 segments, blocks, links, slots;
    u64 live;  // blocks that were not retired
    u64 kept;  // words of constants and origins
    u64 Pages() const { return (file_bytes + StoredPages::kPage - 1) / StoredPages::kPage; }
    u64 Groups() const { return (blocks + kLinkGroup - 1) / kLinkGroup; }
    u64 Head() const { return sizeof(IndexHeader) + segments * sizeof(SegmentHeader) + kept * sizeof(u64) + (Pages() + Groups()) * sizeof(u32); }
    u64 Table() const { return (Head() + StoredPages::kPage - 1) / StoredPages::kPage * StoredPages::kPage; }
    u64 Bytes() const { return Table() + slots * sizeof(u32); }
    /// Before any of the sums above is used.
    bool Plausible(u64 size) const {
        return magic == kIndexMagic && file_bytes < (u64(1) << 40) && segments && segments <= size / sizeof(SegmentHeader) && kept <= size / sizeof(u64) &&
               blocks && blocks < LocationTable::kNumber && links < (u64(1) << 32) && slots == LocationTable::Slots(blocks) && Bytes() == size;
    }
    u64 Checksum(const u8* rest) const {
        auto header = *this;
        header.checksum = 0;
        return HashChunk(rest, size_t(Head() - sizeof header), HashBytes(&header, sizeof header));
    }
};

std::filesystem::path IndexPath(std::filesystem::path file) { return file += L".index"; }

/// Also when this process or another one has it mapped, which DeleteFile refuses: they keep what they have.
void RemoveIndex(const std::filesystem::path& path) {
    const HANDLE file = CreateFileW(path.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    FILE_DISPOSITION_INFO_EX remove{FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS};
    const bool done = SetFileInformationByHandle(file, FileDispositionInfoEx, &remove, sizeof remove);
    CloseHandle(file);
    if (!done) DeleteFileW(path.c_str());
}

/// A mapped index.
class StoredIndex {
public:
    StoredIndex() = default;
    ~StoredIndex() { Close(); }
    StoredIndex(const StoredIndex&) = delete;
    void Close() {
        if (view) UnmapViewOfFile(view);
        view = nullptr;
    }
    /// False when there is none for this translator.
    bool Open(const std::filesystem::path& path, u64 identity, u64 layout) {
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        SCOPE_EXIT { CloseHandle(file); };
        LARGE_INTEGER size;
        if (!GetFileSizeEx(file, &size) || size_t(size.QuadPart) < sizeof header) return false;
        const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping) return false;
        SCOPE_EXIT { CloseHandle(mapping); };
        view = static_cast<const u8*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size_t(size.QuadPart)));
        if (!view) return false;
        std::memcpy(&header, view, sizeof header);
        return header.identity == identity && header.layout == layout && header.Plausible(u64(size.QuadPart));
    }
    bool Intact() const { return header.Checksum(view + sizeof header) == header.checksum; }
    /// Whether this is about the start of a file with these contents, as far as its end shows.
    bool Describes(const u8* bytes, size_t size) const {
        if (header.file_bytes > size) return false;
        const u64 last = header.file_bytes - Segment(size_t(header.segments) - 1).Payload() - sizeof(SegmentHeader);
        return last < header.file_bytes && !std::memcmp(bytes + last, At(size_t(header.segments) - 1), sizeof(SegmentHeader));
    }
    SegmentHeader Segment(size_t i) const {
        SegmentHeader s;
        std::memcpy(&s, At(i), sizeof s);
        return s;
    }
    /// Constants and origins of all segments, one after the other.
    const u8* Kept() const { return At(size_t(header.segments)); }
    const u32* PageHashes() const { return reinterpret_cast<const u32*>(Kept() + header.kept * sizeof(u64)); }
    const u32* Groups() const { return PageHashes() + header.Pages(); }
    const u32* Slots() const { return reinterpret_cast<const u32*>(view + header.Table()); }

    IndexHeader header{};
    const u8* view = nullptr;

private:
    const u8* At(size_t segment) const { return view + sizeof header + segment * sizeof(SegmentHeader); }
};

/// A block whose code was the first to call `calls` host functions, with the
/// instruction fetches of its translation. Stored as location, calls, number
/// of fetches, then address and word of each.
struct CallOrigin {
    u64 location, calls;
    std::vector<std::pair<u64, u64>> fetches;  // kNoCode for an address without code
};
constexpr u64 kNoCode = ~0ULL;
constexpr u64 kCheckedAccess = ~0ULL;  // instead of an address: the number of an access that is emitted as a call

}  // namespace

}  // namespace Dynarmic::A64

u32 Dynarmic::Backend::X64::StoredPages::Hash(u64 page, const u8* data, size_t size) {
    // With the number of the page: the bytes of another one are not these. As HashChunk, which takes 0.7 us for a page
    // because each step waits for the one before, but in four rows. One changed word always changes the 64 bits.
    constexpr u64 kFactor = 0x9E3779B97F4A7C15ULL;
    std::array<u64, 4> rows;
    for (size_t i = 0; i < rows.size(); ++i) rows[i] = (page * 4 + i + 1) * kFactor ^ size;
    for (; size >= sizeof rows; size -= sizeof rows, data += sizeof rows) {
        std::array<u64, 4> words;
        std::memcpy(&words, data, sizeof words);
        for (size_t i = 0; i < rows.size(); ++i) {
            rows[i] = (rows[i] ^ words[i]) * kFactor;
            rows[i] ^= rows[i] >> 32;
        }
    }
    const u64 h = Dynarmic::A64::HashChunk(rows.data(), sizeof rows, Dynarmic::A64::HashChunk(data, size, 0xcbf29ce484222325ULL));
    return u32(h ^ h >> 32);
}

bool Dynarmic::Backend::X64::StoredPages::Check(u64 page) const {
    const u64 begin = page * kPage;
    if (Hash(page, base_ + begin, size_t(std::min(kPage, bytes_ - begin))) == hashes_[page]) {
        known_[size_t(page / 64)].fetch_or(u64(1) << (page % 64), std::memory_order_relaxed);
        return true;
    }
    if (!found_.exchange(true) && damaged_) damaged_();
    return false;
}

namespace Dynarmic::A64 {

struct PassesNeeded {
    bool expand = false;
    bool guards = false;
};

/// With a mirrored fastmem window the host address computation keeps only the
/// low address bits. The explicit top-byte-ignore mask of ordinary accesses is
/// then redundant; the callbacks strip the tag themselves.
static PassesNeeded PrepareMirroredBlock(IR::Block& block) {
    constexpr u64 tag_mask = 0x00ffffffffffffffULL;
    PassesNeeded needed;
    unsigned name = 1;
    for (auto& inst : block) {
        inst.SetName(name++);
        switch (inst.GetOpcode()) {
        // Only PolyfillPass and A64CallbackConfigPass can insert instructions
        // before NamingPass. On any candidate run both passes, then renumber.
        case IR::Opcode::SHA256MessageSchedule0:
        case IR::Opcode::SHA256MessageSchedule1:
        case IR::Opcode::SHA256Hash:
        case IR::Opcode::VectorMultiplySignedWiden8:
        case IR::Opcode::VectorMultiplySignedWiden16:
        case IR::Opcode::VectorMultiplySignedWiden32:
        case IR::Opcode::VectorMultiplyUnsignedWiden8:
        case IR::Opcode::VectorMultiplyUnsignedWiden16:
        case IR::Opcode::VectorMultiplyUnsignedWiden32:
        case IR::Opcode::A64DataCacheOperationRaised:
            needed.expand = true;
            break;
        case IR::Opcode::A64SetNZCV:
            needed.guards = true;
            break;
#define IPA_SIZES(name) case IR::Opcode::A64##name##8: case IR::Opcode::A64##name##16: case IR::Opcode::A64##name##32: case IR::Opcode::A64##name##64:
        IPA_SIZES(ReadMemory) IPA_SIZES(WriteMemory) IPA_SIZES(AtomicRMW) IPA_SIZES(AtomicCAS)
#undef IPA_SIZES
        case IR::Opcode::A64ReadMemory128:
        case IR::Opcode::A64WriteMemory128: {
            const IR::Value address = inst.GetArg(1);
            if (address.IsImmediate()) break;
            const IR::Inst* mask = address.GetInst();
            if (mask->GetOpcode() == IR::Opcode::And64 && mask->GetArg(1).IsImmediate() && mask->GetArg(1).GetU64() == tag_mask)
                inst.SetArg(1, mask->GetArg(0));
            break;
        }
        default:
            break;
        }
    }
    return needed;
}

// The shared cache reaches a function of another library through
// `ADRP x16; ADD x16, x16, #off; BR x16` (dyld-1122, cache_builder, the
// optimized stubs): 666573 of them in 21D61. The destination is a constant
// of the block's own instructions, so the block links to it as `B` does
// instead of looking it up on every call.
static void LinkConstantBranch(IR::Block& block) {
    using Op = IR::Opcode;
    const auto terminal = block.GetTerminal();
    if (!boost::get<IR::Term::FastDispatchHint>(&terminal)) return;
    IR::Inst* set_pc = nullptr;
    for (auto& inst : block) {
        // MSR FPCR ends its block like this too, and what follows it has another location.
        if (inst.GetOpcode() == Op::A64SetFPCR) return;
        if (inst.GetOpcode() != Op::Void) set_pc = &inst;
    }
    if (!set_pc || set_pc->GetOpcode() != Op::A64SetPC || !set_pc->GetArg(0).IsImmediate()) return;
    const A64::LocationDescriptor here{block.Location()};
    const u64 target = set_pc->GetArg(0).GetU64();
    const auto next = here.SetPC(target);
    if (next.PC() != target) return;  // not an address a location can have
    set_pc->Invalidate();
    // Only ways back look for a halt request.
    if (target > A64::LocationDescriptor{block.EndLocation()}.PC()) {
        block.ReplaceTerminal(IR::Term::LinkBlockFast{next});
    } else {
        block.ReplaceTerminal(IR::Term::LinkBlock{next});
    }
}

// Copies and identity operations can turn a guard into CMP x, x; B.NE.
// Only identical SSA inputs prove equality, never separate loads of one address.
static void FoldEqualGuards(IR::Block& block) {
    using Op = IR::Opcode;
    for (auto set = block.begin(); set != block.end(); ++set) {
        if (set->GetOpcode() != Op::A64SetNZCV) continue;
        auto exit = std::next(set);
        if (exit == block.end() || exit->GetOpcode() != Op::A64ExitIf || exit->GetArg(0).GetCond() != IR::Cond::NE) continue;
        const auto* flags = set->GetArg(0).GetInst();
        if (flags->GetOpcode() != Op::GetNZCVFromOp || exit->GetArg(1).GetInst() != flags) continue;
        const auto* sub = flags->GetArg(0).GetInst();
        if (sub->GetOpcode() != Op::Sub64 || !sub->GetArg(2).IsImmediate() || !sub->GetArg(2).GetU1()) continue;
        const auto lhs = sub->GetArg(0), rhs = sub->GetArg(1);
        if (lhs.IsImmediate() || rhs.IsImmediate() || lhs.GetInstRecursive() != rhs.GetInstRecursive()) continue;

        // Subtraction without borrow leaves Z=C=1 and N=V=0.
        block.PrependNewInst(set, Op::A64SetNZCVRaw, {IR::Value(u32{0x60000000})});
        set->Invalidate();
        exit->Invalidate();
        for (++exit; exit != block.end() && exit->IsSideExitStore(); ++exit) exit->Invalidate();
    }
}

static RunCodeCallbacks GenRunCodeCallbacks(const A64::UserConfig& conf, CodePtr (*LookupBlock)(void* lookup_block_arg)) {
    return RunCodeCallbacks{
        std::make_unique<ArgCallback>(LookupBlock, 0, offsetof(A64JitState, jit)),
        std::make_unique<ArgCallback>(Devirtualize<&A64::UserCallbacks::AddTicks>(conf.callbacks)),
        std::make_unique<ArgCallback>(Devirtualize<&A64::UserCallbacks::GetTicksRemaining>(conf.callbacks)),
        conf.enable_cycle_counting,
        A64JitState::RegOffset(30),
        conf.fastmem_pointer && conf.silently_mirror_fastmem ? (u64{3} << 31) | conf.fastmem_address_space_bits : 0,
    };
}

static std::function<void(BlockOfCode&)> GenRCP(const A64::UserConfig& conf) {
    return [conf](BlockOfCode& code) {
        ASSERT_MSG(!conf.page_table, "page tables are not supported by the shared code backend");
        // Guest calls and returns are host CALLs and RETs (A64JitState): the
        // frame of RunCode is reached through R12, which is callee-saved, and
        // the return addresses go below it. A match on the bottom entry
        // dispatches the guest PC like any other unpredicted return.
        if (conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
            code.mov(code.r12, code.rsp);
            code.returns_on_stack = true;
            code.PushReturnSentinel();
            code.lea(code.rax, code.ptr[code.rsp - 16 * A64JitState::kHostReturns]);
            code.xchg(code.qword[code.State() + offsetof(A64JitState, return_limit)], code.rax);  // see A64JitState::Halt
            code.mov(code.byte[code.State() + offsetof(A64JitState, returns_stale)], u8(0));
        }
        if (conf.fastmem_pointer) {
            code.mov(code.r13, code.qword[code.State() + offsetof(A64JitState, fastmem_base)]);
            if (conf.silently_mirror_fastmem) code.InitConstantBase();
        }
    };
}

static Optimization::PolyfillOptions GenPolyfillOptions(const BlockOfCode& code) {
    return Optimization::PolyfillOptions{
        .sha256 = !code.HasHostFeature(HostFeature::SHA),
        .vector_multiply_widen = true,
    };
}

class Generation {
public:
    Generation(SharedCode& owner, u64 number, std::mutex& initial, UserConfig conf, CodePtr (*lookup)(void*), CodePtr (*link)(void*, u32))
            : owner(owner)
            , number(number)
            , conf(conf)
            , mutex(number == 1 ? initial : local_mutex)
            , block_of_code(GenRunCodeCallbacks(conf, lookup), JitStateInfo{A64JitState{}}, conf.code_cache_size, GenRCP(conf))
            , emitter(block_of_code, conf, link, &mutex)
            , polyfill_options(GenPolyfillOptions(block_of_code)) {
        // A displaced fallback can belong to an earlier, still unmapped
        // cold page. FastmemCallback holds mutex, just like Verify. Cover
        // the whole LEA (at most eight bytes) and JMP rel32 across a page.
        emitter.need_fallback = [this](u32 offset) {
            // It belongs to another block, and this one is in the middle of an access.
            ASSERT_MSG(stored_cold.Good(emitter.stored_pages, offset, 8 + 5), "stored translations are damaged");
            stored_cold.Need(*this, offset, 8 + 5);
        };
        emitter.invalidate = [this](IR::LocationDescriptor location) { Retire(location.Value()); };
        saved_code = CodeOffset(block_of_code.getCurr());
        prelude_end = saved_code;
        saved_cold = prelude_cold = block_of_code.ColdPosition();
        // Start after consuming 60% of usable space (25% on tiny arenas).
        // Exclude the prelude and the hard reserve from the denominator.
        const size_t space = block_of_code.SpaceRemaining();
        const size_t usable = space - std::min(space, minimum_space);
        const size_t lead = usable < 4 * minimum_space ? usable * 3 / 4 : usable * 2 / 5;
        prepare_at = minimum_space + std::max(lead, std::min(8 * minimum_space, conf.code_cache_size / 32));
        saved_constants = prelude_constants = block_of_code.Constants().Count();
        saved_calls = prelude_calls = block_of_code.HostCalls().size();
    }

    ~Generation() {
        read_ahead = {};  // stops and joins: it reads the views
        // A null end retires the whole range. The profiler must finish
        // copying its hottest code before this allocation can disappear.
        if (const auto hook = ipa_block_hook.load()) hook(Base(), nullptr, conf.code_cache_size);
        if (std::getenv("IPA_TRACE_JIT_GC"))
            std::fprintf(stderr, "[jit-gc] release=%llu hot=%zu cold=%zu blocks=%zu live=%zu hard=%zu\n", number,
                         block_of_code.HotPosition(), block_of_code.ColdPosition() - conf.code_cache_size / 2,
                         emitter.blocks.size(), live_blocks, hard_stops);
        if (stored_copy) VirtualFree(const_cast<u8*>(stored_view), 0, MEM_RELEASE);
        else if (stored_view) UnmapViewOfFile(stored_view);
    }

    const u8* Base() const { return block_of_code.getCode(); }
    u64 CodeOffset(const void* pointer) const { return u64(static_cast<const u8*>(pointer) - Base()); }

    CodePtr Find(u64 location) const {
        const u64 value = directory.Published(location);
        return value ? Base() + value : nullptr;
    }

    /// The state belongs to the calling thread, which is not in translated code now.
    void UseDispatchTable(A64JitState& state) const {
        const DispatchTable& table = *dispatch_tables[dispatch_level.load(std::memory_order_acquire)];
        state.dispatch_table = table.entries.data();
        state.dispatch_mask = table.mask;
    }

    CodePtr Get(u64 location, UserCallbacks* callbacks, A64JitState& state, bool* kept = nullptr) {
        UseDispatchTable(state);
        u64 value = directory.Find(location);
        if (value & Directory::kUnverified) value = Verify(location, value & ~Directory::kUnverified, callbacks);
        while (!value) {
            value = Compile(location, callbacks);
            if (value == kFull) {
                // No emission lock or guest-memory access is held here.
                // The Run pin prevents ABA and keeps every return valid.
                WaitForNext();
                // Both the dispatcher and Link have already saved the target PC.
                Atomic::Or(&state.halt_reason, u32(HaltReason::CacheInvalidation));
                return block_of_code.GetForceReturnFromRunCodeAddress();
            }
        }
        // A block for an unreadable instruction is not kept, see Compile.
        const bool keep = directory.Published(location) == value;
        if (keep) {
            Remember(location, Base() + value);
            // Retired in between, and RetireLocked was here before the entry: it must not stay. The code of a retired
            // block leads to this table, and so to itself, forever.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (directory.Published(location) != value) Forget(location, Base() + value);
        }
        if (kept) *kept = keep;
        return Base() + value;
    }

    CodePtr Link(u32 index, UserCallbacks* callbacks, A64JitState& state) {
        A64EmitX64::LinkSite site;
        // Load attaches this immutable prefix before the first Jit runs.
        // Looking up a stored edge must not queue behind page copies.
        if (index < loaded_links) {
            site = emitter.link_sites[index];
        } else {
            std::lock_guard lock{mutex};
            site = emitter.link_sites[index];
        }
        state.pc = A64::LocationDescriptor{IR::LocationDescriptor{site.target}}.PC();
        const CodePtr target = Get(site.target, callbacks, state);
        // Save copies displacements under this lock. If busy, keep the
        // current stub and try to link again on a later execution.
        std::unique_lock lock{mutex, std::try_to_lock};
        if (!lock || Find(site.target) != target) return target;
        PatchLink(site, target);
        return target;
    }

    // Both on demand and from the loader, under mutex.
    void PatchLink(A64EmitX64::LinkSite site, CodePtr target) {
        // EmitLink keeps the displacement within an aligned qword but
        // does not align the displacement itself. Patch that whole word
        // under the writer lock, preserving the neighboring instructions.
        u8* const field = const_cast<u8*>(Base() + site.displacement);
        const auto displacement = static_cast<s32>(static_cast<const u8*>(target) - (field + 4));
        const size_t offset = site.displacement & 7;
        ASSERT(offset <= 4);
        const std::atomic_ref<u64> word{*reinterpret_cast<u64*>(field - offset)};
        u64 patched = word.load(std::memory_order_relaxed);
        std::memcpy(reinterpret_cast<u8*>(&patched) + offset, &displacement, sizeof displacement);
        word.store(patched, std::memory_order_release);
    }

    void Invalidate(u64 start, u64 length) {
        if (!length) return;
        std::lock_guard lock{mutex};
        InvalidateLocked(start, length);
    }

    void InvalidateLocked(u64 start, u64 length) {
        const u64 end = start + length;
        recent_invalidations[invalidation_epoch.load(std::memory_order_relaxed) % recent_invalidations.size()] = {start, end};
        ++invalidation_epoch;
        // Generated guest code is flushed one cache line at a time (IC IVAU),
        // thousands of times a second in a web page: only the blocks of these
        // pages are looked at.
        const u64 first = start / kCodePage, last = (end - 1) / kCodePage;
        // Empty lists otherwise keep every former JIT page in the scan for
        // large unmaps. Only the index goes away, never a block or its code.
        const auto retire_page = [&](auto it) {
            RetireOnPage(it->second, start, end);
            if (!it->second) code_pages.erase(it);
        };
        if (last - first < code_pages.size()) {
            for (u64 page = first; page <= last; ++page)
                if (const auto it = code_pages.find(page); it != code_pages.end()) retire_page(it);
        } else {
            for (auto it = code_pages.begin(); it != code_pages.end();) {
                const auto current = it++;
                if (current->first >= first && current->first <= last) retire_page(current);
            }
        }
        for (const u32 index : wide_blocks)
            if (const auto block = emitter.blocks[index]; !block.retired && Overlaps(block, start, end)) RetireLocked(index);
    }

    bool Index(const std::filesystem::path& path, u64 identity, const std::atomic<bool>& stop);
    bool Load(const std::filesystem::path& path, u64 identity, bool will_save);
    PreparedCode Prepare(const std::vector<u64>& locations, UserCallbacks* callbacks, const std::atomic<bool>& stop);
    void TrackDemand(size_t limit) {
        demand = std::make_unique<LazyArray<Demand>>(limit);
        demand_limit = limit;
        demand_start = GetTickCount64();
    }

    std::vector<DemandLocation> Demanded() {
        std::lock_guard lock{mutex};
        if (requested) return {};
        std::vector<DemandLocation> out;
        out.reserve(demand_count);
        for (size_t i = 0; i < demand_count; ++i) {
            const auto entry = (*demand)[i];
            const auto block = emitter.blocks[entry.index];
            if (!block.retired && directory.Published(block.location) == block.code)
                out.push_back({block.location, entry.elapsed_ms});
        }
        return out;
    }
    bool Save(const std::filesystem::path& path, u64 identity, bool finish_install);
    size_t Recompile(const std::filesystem::path& path, UserCallbacks* callbacks, const std::atomic<bool>& stop);

    // Entry locations in [low, high) whose block this process ran: compiled
    // here, or loaded and found to match the guest code. In record order.
    std::vector<u64> UsedLocations(u64 low, u64 high) {
        std::lock_guard lock{mutex};
        std::vector<u64> out;
        const auto look = [&](size_t index) {
            const auto block = emitter.blocks[index];
            if (block.retired) return;
            const u64 pc = A64::LocationDescriptor{IR::LocationDescriptor{block.location}}.PC();
            if (pc >= low && pc < high && directory.Published(block.location) == block.code) out.push_back(block.location);
        };
        // Of the stored ones, only those that came into use: the records of the others stay out of memory.
        for (size_t i = 0; i < entered.size(); ++i)
            for (u64 bits = entered[i]; bits; bits &= bits - 1) look(i * 64 + size_t(std::countr_zero(bits)));
        for (size_t index = emitter.blocks.stored(); index < emitter.blocks.size(); ++index) look(index);
        return out;
    }

    // Compiles the block at `location` before any thread enters it, unless
    // one is known (compiled, or loaded and not yet checked).
    bool Precompile(u64 location, UserCallbacks* callbacks) {
        if (directory.Find(location)) return false;
        // Speculation must not publish a failed fetch, spin across a map
        // change, or evict a live entry from the indirect dispatch table.
        return Compile(location, callbacks, CompileMode::Precompile) != 0;
    }

    // Loaded sites are sorted and immutable. Accept a cursor only if
    // it is the exact lower bound, even on backwards or repeated visits.
    size_t FirstLoadedSite(size_t index, u32 cold, size_t hint) const {
        if ((!hint || emitter.link_sites[hint - 1].stub < cold) &&
            (hint == loaded_links || emitter.link_sites[hint].stub >= cold)) return hint;
        auto [lo, hi] = SitesNear(index);
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (emitter.link_sites[mid].stub < cold) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    // All links of a stored block are among these.
    std::pair<size_t, size_t> SitesNear(size_t index) const {
        if (index >= indexed_blocks) return {0, loaded_links};
        const u64 group = index / kLinkGroup;
        const u32* const first = stored_index.Groups() + group;
        return {std::min<size_t>(first[0], loaded_links),
                group + 1 == stored_index.header.Groups() ? loaded_links : std::min<size_t>(first[1], loaded_links)};
    }

    bool Install(u64 location, UserCallbacks* callbacks, std::vector<u64>& targets, size_t& site) {
        // A seed (or a previous version) may have unrelated code at
        // this PC. On a mismatch the new record supersedes it on load.
        const u64 value = directory.Find(location);
        if (value & Directory::kUnverified) {
            const size_t index = size_t(value & ~Directory::kUnverified);
            const auto block = emitter.blocks[index];
            const u64 epoch = invalidation_epoch.load();
            if (Intact(index) && GuestHash(GuestStart(block), block.guest_bytes, callbacks) == block.guest_hash) {
                // Stubs are appended in cold-code order. Follow old edges
                // too, so an interrupted installation can be resumed.
                std::lock_guard lock{mutex};
                // GuestHash ran unlocked. Never follow an edge from a
                // retired source, a replaced directory entry or an old file.
                if (requested || !StillCurrent(index, block, epoch) || directory.Find(location) != value) return false;
                size_t lo = FirstLoadedSite(index, block.cold_code, site);
                for (; lo < loaded_links; ++lo) {
                    const auto edge = emitter.link_sites[lo];
                    if (edge.stub - block.cold_code >= block.cold_bytes) break;
                    targets.push_back(edge.target);
                }
                if (block.falls_through) targets.push_back(emitter.blocks[index + 1].location);
                site = lo;
                return true;
            }
        }
        return Compile(location, callbacks, CompileMode::Install, &targets) != 0;
    }

    bool CompareDemand() const;

    SharedCodeStatistics Statistics() const {
        std::lock_guard lock{mutex};
        return {translated.load(), loaded.load(), reused.load(), rejected.load(), CodeOffset(block_of_code.getCurr()),
                translate_ns.load(), lock_wait_ns, emit_ns, verify_ns.load(), stored_bytes_copied.load(), full, indexed_blocks};
    }

    SharedCode& owner;
    const u64 number;
    const UserConfig conf;
    std::mutex local_mutex;
    std::mutex& mutex;  // emission, block records and patching of retired blocks
    std::mutex save_mutex;     // one snapshot and append at a time
    bool save_failed = false;  // never append beyond a partial write
    BlockOfCode block_of_code;
    A64EmitX64 emitter;

private:
    // Entries of emitted indirect branches. An App has several hundred thousand
    // destinations, a small service some thousand, and hashed entries touch every
    // page: with one size for all, the 14 processes of an App took 16 MiB each.
    // Threads take the larger table with their next miss. The smaller ones stay
    // for those that have not missed since.
    struct DispatchTable {
        explicit DispatchTable(size_t size) : entries(size), mask(u32(size - 1)) {}
        LazyArray<A64EmitX64::FastDispatchEntry> entries;
        u32 mask;
    };
    std::array<std::unique_ptr<DispatchTable>, 3> dispatch_tables{std::make_unique<DispatchTable>(size_t(1) << 16)};
    std::atomic<u32> dispatch_level{0};
    std::atomic<u32> dispatch_replaced{0};  // entries that another location took, in the current table
    std::mutex dispatch_mutex;              // making a table
    void GrowDispatchTable(u32 level) {
        std::unique_lock lock{dispatch_mutex, std::try_to_lock};
        if (!lock || level + 1 == dispatch_tables.size() || dispatch_level.load(std::memory_order_relaxed) != level) return;
        dispatch_tables[level + 1] = std::make_unique<DispatchTable>((size_t(dispatch_tables[level]->mask) + 1) * 4);
        dispatch_replaced.store(0, std::memory_order_relaxed);
        dispatch_level.store(level + 1, std::memory_order_release);
    }

    u64 GuestHash(u64 location, u32 bytes, UserCallbacks* callbacks,
                  std::span<const std::pair<u64, u64>> fetches = {}) const {
        const u64 pc = A64::LocationDescriptor{IR::LocationDescriptor{location}}.PC();
        u64 h = bytes;
        if (bytes % sizeof(u32)) return 0;
        std::array<u32, 64> words;
        for (u32 offset = 0; offset < bytes;) {
            const size_t count = std::min<size_t>((bytes - offset) / sizeof(u32), words.size());
            if (!callbacks->MemoryReadCodeWords(pc + offset, words.data(), count)) return 0;
            // A writer may have changed a word since Translate fetched it,
            // before invalidation. Never persist old code with the new hash.
            // Include repeated reads and the inlined leaf, not just the entry.
            for (const auto& [address, word] : fetches) {
                const u64 delta = address - (pc + offset);
                if (delta < count * sizeof(u32) && words[delta / sizeof(u32)] != word) return 0;
            }
            for (size_t i = 0; i < count; ++i) {
                h = (h ^ words[i]) * 0x9E3779B97F4A7C15ULL;
                h ^= h >> 29;
            }
            offset += static_cast<u32>(count * sizeof(u32));
        }
        return h | 1;
    }

    u64 Verify(u64 location, u64 index, UserCallbacks* callbacks) {
        // Only retired can change after Load, and that before the directory
        // no longer leads here, which is looked at again under mutex.
        const auto block = emitter.blocks[index];
        for (unsigned attempt = 0;; ++attempt) {
            const auto started = std::chrono::steady_clock::now();
            const u64 epoch = invalidation_epoch.load();
            const bool intact = Intact(index);
            const bool matches = intact && GuestHash(GuestStart(block), block.guest_bytes, callbacks) == block.guest_hash;
            const size_t followers = matches ? MatchingFollowers(index, block, callbacks) : 0;
            verify_ns.fetch_add(Nanoseconds(started), std::memory_order_relaxed);
            std::unique_lock lock{mutex, std::try_to_lock};
            if (!lock) {
                // Give a waiting guest a chance before the worker takes the
                // same mutex for the next page. A hint, never a publication.
                verify_waiters.fetch_add(1, std::memory_order_relaxed);
                SCOPE_EXIT { verify_waiters.fetch_sub(1, std::memory_order_relaxed); };
                lock.lock();
            }
            if (!directory.Undecided(location)) return directory.Published(location);
            // Until it is published nothing else says that its guest code
            // changed (InvalidateLocked). What was read can be the old code,
            // the new or a mixture: neither result counts. After some
            // attempts leave it to Compile, which the caller goes on to.
            if (intact && !StillCurrent(index, block, epoch)) {
                if (attempt < 3) continue;
                return 0;
            }
            (matches ? reused : rejected).fetch_add(1, std::memory_order_relaxed);
            if (!matches) {
                directory.Set(location, 0);
                return 0;
            }
            NoteDemand(index);
            Publish(index, block, followers, epoch, [this](size_t next) {
                reused.fetch_add(1, std::memory_order_relaxed);
                NoteDemand(next);
            });
            return block.code;
        }
    }

    // What a stored block and those it goes on into consist of, but for the
    // records of their accesses: those matter only after a fault, and are
    // checked then. Without the lock, so that the pages are read from the
    // disk here and not under it.
    bool Intact(size_t index) const {
        for (; index < indexed_blocks; ++index) {
            const auto block = emitter.blocks[index];
            const auto [first, last] = SitesNear(index);
            if (!block.code || !stored_hot.Good(emitter.stored_pages, block.code, block.code_bytes) ||
                !stored_cold.Good(emitter.stored_pages, block.cold_code, block.cold_bytes) ||
                !emitter.link_sites.Good(first, last)) return false;
            if (!block.falls_through) break;
        }
        return true;
    }

    // Finds the stored blocks for the locations that Prepare works through.
    // The first use of a page of the file takes a page fault and a look at
    // all of it, for a list of blocks half of the work of preparing them. So
    // a few threads go ahead, and Prepare only does what they have not begun.
    class Scouts {
    public:
        static constexpr size_t kGroup = 256;  // locations
        Scouts(const Generation& code, const std::vector<u64>& locations, const std::atomic<bool>& stop)
                : code(code), locations(locations), stop(stop), priority(GetThreadPriority(GetCurrentThread())),
                  found(locations.size(), LocationTable::kNone), groups((locations.size() + kGroup - 1) / kGroup) {
            if (!code.indexed_blocks || groups.size() < 3) return;
            helpers = CreateThreadpoolWork([](TP_CALLBACK_INSTANCE*, void* context, TP_WORK*) {
                auto& scouts = *static_cast<Scouts*>(context);
                const int before = GetThreadPriority(GetCurrentThread());
                SetThreadPriority(GetCurrentThread(), scouts.priority);
                for (size_t i; !scouts.left && (i = scouts.next.fetch_add(1)) < scouts.groups.size();) scouts.Look(i);
                SetThreadPriority(GetCurrentThread(), before);
            }, this, nullptr);
            for (int i = 0; helpers && i < 3; ++i) SubmitThreadpoolWork(helpers);
        }
        ~Scouts() {
            if (!helpers) return;
            left = true;
            WaitForThreadpoolWorkCallbacks(helpers, TRUE);
            CloseThreadpoolWork(helpers);
        }
        Scouts(const Scouts&) = delete;
        /// For each location of a group its stored block, or kNone when it has none that can be used or needs none.
        const size_t* Group(size_t i) {
            Look(i);
            groups[i].wait(1, std::memory_order_acquire);
            return found.data() + i * kGroup;
        }

    private:
        void Look(size_t group) {
            if (u32 begun = 0; !groups[group].compare_exchange_strong(begun, 1)) return;
            for (size_t i = group * kGroup, end = std::min(i + kGroup, locations.size()); i < end && !stop; ++i) {
                const u64 value = code.directory.Find(locations[i]);
                const size_t index = size_t(value & ~Directory::kUnverified);
                if (value & Directory::kUnverified && code.Intact(index)) found[i] = index;
            }
            groups[group].store(2, std::memory_order_release);
            groups[group].notify_all();
        }
        const Generation& code;
        const std::vector<u64>& locations;
        const std::atomic<bool>& stop;
        const int priority;
        std::vector<size_t> found;
        std::vector<std::atomic<u32>> groups;  // 1: somebody looks, 2: done
        std::atomic<size_t> next{1};
        std::atomic<bool> left{false};
        TP_WORK* helpers = nullptr;
    };

    // Whether a stored block that was compared with the guest code after
    // `epoch` was read can be entered; under mutex. One in use is retired
    // by a change.
    bool StillCurrent(size_t index, const A64EmitX64::BlockRecord& block, u64 epoch) const {
        if (Entered(index)) return !emitter.blocks[index].retired;
        return !block.retired && !ChangedSince(epoch, GuestStart(block), GuestStart(block) + GuestBytes(block));
    }

    // A stored block can go on into the next one without a jump (Compile). Whoever
    // publishes it answers for those as well: they are compared with the guest code
    // without the lock, as the block itself, and are ready before it can run.
    size_t MatchingFollowers(size_t index, A64EmitX64::BlockRecord block, UserCallbacks* callbacks) const {
        size_t count = 0;
        for (; block.falls_through; ++count) {
            block = emitter.blocks[++index];
            if (block.retired) break;
            if (directory.Published(block.location) == block.code) continue;  // in use, and retired when the guest changes it
            if (GuestHash(GuestStart(block), block.guest_bytes, callbacks) != block.guest_hash) break;
        }
        return count;
    }
    /// The block and all that it goes on into. Other threads read the directory without
    /// the lock: they must not find a block before the code after it is there.
    /// `epoch` was read before the first of the `matching` followers was compared.
    template<typename F>
    void Publish(const size_t first, A64EmitX64::BlockRecord block, size_t matching, u64 epoch, const F& published) {
        boost::container::small_vector<std::pair<u64, u32>, 8> ready;
        SCOPE_EXIT {
            for (size_t i = ready.size(); i--;) directory.Set(ready[i].first, ready[i].second);
        };
        Need(block);
        Enter(first, block);
        ready.emplace_back(block.location, block.code);
        for (size_t index = first; block.falls_through;) {
            block = emitter.blocks[++index];
            const bool current = directory.Find(block.location) == (Directory::kUnverified | index);
            Need(block);
            // One that another thread has published since is as good as a matching one. To retire it would leave an
            // entry in the directory that leads to code which only asks the directory again, forever.
            if ((matching || Entered(index)) && StillCurrent(index, block, epoch)) {
                if (matching) --matching;
                Enter(index, block);
                if (current) {
                    ready.emplace_back(block.location, block.code);
                    published(index);
                }  // else published already, or this location has a newer block: the code is as good
                continue;
            }
            // The guest has other code there now. Its entry leads to whatever is current.
            if (current) directory.Set(block.location, 0);
            if (!block.retired) {
                --live_blocks;
                emitter.blocks.Retire(index);
                // Not current: an earlier launch has stored what replaces it, and nothing is lost by it now.
                if (current) rejected.fetch_add(1, std::memory_order_relaxed);
            }
            emitter.RedirectRetiredBlock(block);
            return;
        }
    }

    // Stored blocks whose code can run, because they were published or
    // another one goes on into them. Only these need the index of guest
    // pages. A block that is not in use needs none: whoever wants to use
    // it compares it with the guest code of that moment.
    std::vector<u64> entered;  // a bit for each stored block; under mutex
    bool Entered(size_t index) const { return entered[index / 64] >> (index % 64) & 1; }
    void Enter(size_t index, const A64EmitX64::BlockRecord& block) {
        if (Entered(index)) return;
        entered[index / 64] |= u64(1) << (index % 64);
        NoteCodePages(index, block);
        if (const auto hook = ipa_block_hook.load(std::memory_order_relaxed)) {
            hook(Base() + block.code, Base() + block.code + block.code_bytes, block.location);
            if (block.cold_bytes) hook(Base() + block.cold_code, Base() + block.cold_code + block.cold_bytes, block.location);
        }
    }

    void Need(const A64EmitX64::BlockRecord& block) {
        stored_hot.Need(*this, block.code, block.code_bytes);
        stored_cold.Need(*this, block.cold_code, block.cold_bytes);
    }

    static constexpr size_t minimum_space = 1024 * 1024;
    static constexpr size_t demand_reserve = minimum_space * 64;
    // A single Invalidate can retire every live block, even after rollover.
    // RedirectRetiredBlock needs at most MOVABS, a PC store and a near JMP.
    static constexpr size_t redirect_space = 32;
    // BlockOfCode has 2 MiB of 16-byte constants. Reserve 4096 slots for
    // the final emission, and start the replacement one reserve earlier.
    static constexpr size_t constant_limit = (2 << 20) / 16 - 4096;
    static constexpr size_t constant_warning = constant_limit - 4096;
    static constexpr size_t block_limit = size_t(1) << 25;  // A64EmitX64::blocks
    static constexpr u64 kFull = ~u64(0);
    // All that are not retired, those of the file included that nobody has
    // used yet: their redirections must fit as well when they are.
    size_t live_blocks = 0, hard_stops = 0;
    // Set requested under the same lock as Prepare/Install publication
    // before switching the active pointer. A stale hash cannot commit.
    bool preparing = false, requested = false;
    void RequestNext(bool prepare);
    void WaitForNext();
    size_t prepare_at = 0;
    enum class CompileMode { Demand, Precompile, Upgrade, Install };
    enum class Space { Ready, Skip, Full };
    size_t credits = 0;
    __declspec(noinline) Space CheckSpace(CompileMode mode) {
        credits = 0;
        const bool speculative = mode != CompileMode::Demand;
        // Keep room for demand compilation even with a large persistent
        // cache. These are host resource limits, not guest VM semantics.
        const size_t cold = conf.code_cache_size - block_of_code.ColdPosition();
        const size_t redirects = (live_blocks + 1) * redirect_space;
        const size_t room = std::min(block_of_code.SpaceRemaining(), cold > redirects ? cold - redirects : 0);
        const size_t constants = block_of_code.Constants().Count();
        const size_t blocks = emitter.blocks.size();
        // Same capacities as A64EmitX64's record arrays. Leave space for
        // all the accesses and side exits of one last superblock.
        const size_t records = std::min((size_t(1) << 27) - emitter.accesses.size(),
                                        (size_t(1) << 26) - emitter.link_sites.size());
        if (speculative && (requested || blocks >= Directory::kSpeculationLimit ||
                            room < demand_reserve || constants >= constant_warning || records < 131072 ||
                            ((mode == CompileMode::Upgrade || mode == CompileMode::Install) && room < conf.code_cache_size / 3))) return Space::Skip;
        // Later generations already have a worker replenishing the spare.
        if (number == 1 && !preparing &&
            (room <= prepare_at || constants >= constant_warning - 4096 ||
             blocks >= block_limit - 131072 || records < 131072)) {
            preparing = true;
            RequestNext(true);
        }
        if (!requested && (room < minimum_space + std::min(8 * minimum_space, conf.code_cache_size / 32) ||
                           constants >= constant_warning || blocks >= block_limit - 65536 || records < 65536)) {
            requested = true;
            RequestNext(false);
        }
        if (room < minimum_space || constants >= constant_limit || blocks >= block_limit || records < 4096) {
            ++hard_stops;
            return Space::Full;
        }
        // Amortize the checks away from every watermark. Charge each
        // emission for the entire single-block reserve in BOTH regions
        // and each table. Retirement spends at most the redirect budget
        // it simultaneously releases. Load precedes all compilation.
        // Speculation always rechecks its own limits and cancels credits.
        if (!speculative && room > prepare_at && constants < constant_warning - 4096 &&
            blocks < block_limit - 131072 && records > 131072) {
            const size_t count = std::min({(room - prepare_at) / (minimum_space + redirect_space),
                                           (constant_warning - 4096 - constants) / 4096,
                                           block_limit - 131072 - blocks, (records - 131072) / 4096});
            if (count) credits = count - 1;  // this emission uses the first
        }
        return Space::Ready;
    }

    struct Translated {
        IR::Block block;
        u64 location, guest_start, guest_end;
        u64 guest_hash;  // 0: could not be read, only for CompileMode::Demand
        bool complete;
    };
    // At most this many blocks are emitted after the one that was asked for.
    static constexpr size_t kFollowers = 8;

    Translated Translate(u64 location, UserCallbacks* callbacks, CompileMode mode, std::vector<std::pair<u64, u64>>& fetches) const {
        const bool speculative = mode != CompileMode::Demand;
        const A64::LocationDescriptor descriptor{IR::LocationDescriptor{location}};
        bool complete = true;
        const auto get_code = [&](u64 vaddr) {
            const auto word = callbacks->MemoryReadCode(vaddr);
            fetches.emplace_back(vaddr, word ? *word : kNoCode);
            complete = complete && (word.has_value() || (!speculative && vaddr != descriptor.PC()));
            return word;
        };
        A64::TranslationOptions::LeafRange leaf;
        Translated out{A64::Translate(descriptor, get_code, Options(leaf)), location, 0, 0, 0, false};
        if (speculative && !complete) return out;
        if (mode == CompileMode::Install) {
            // A64MergeInterpretBlocksPass looks beyond EndLocation() for
            // the fallback count. Those words are outside GuestHash. Let
            // demand report the actual unsupported instruction sequence.
            const auto terminal = out.block.GetTerminal();
            if (boost::get<IR::Term::Interpret>(&terminal)) return out;
        }
        out.guest_start = leaf.end ? std::min(descriptor.PC(), leaf.begin) : descriptor.PC();
        out.guest_end = std::max(A64::LocationDescriptor{out.block.EndLocation()}.PC(), leaf.end);
        Optimize(out.block);
        if (conf.HasOptimization(OptimizationFlag::MiscIROpt)) {
            Optimization::A64MergeInterpretBlocksPass(out.block, callbacks);
        }
        out.guest_hash = GuestHash(out.guest_start, u32(out.guest_end - out.guest_start), callbacks, fetches);
        out.complete = complete;
        return out;
    }

    u64 Compile(u64 location, UserCallbacks* callbacks, CompileMode mode = CompileMode::Demand,
                std::vector<u64>* targets = nullptr) {
        const bool speculative = mode != CompileMode::Demand;
        // Translation to IR and its passes need no shared state.
        const auto started = std::chrono::steady_clock::now();
        const u64 epoch = invalidation_epoch.load();
        thread_local std::vector<std::pair<u64, u64>> fetches;  // for a CallOrigin
        fetches.clear();
        Translated first = Translate(location, callbacks, mode, fetches);
        if (speculative && !first.guest_hash) return 0;
        // What a block leads to at its end, above all the code after a call, is emitted
        // directly after it instead of a jump there: the parts of a function stay together.
        std::vector<Translated> followers;
        thread_local std::array<std::vector<std::pair<u64, u64>>, kFollowers> follower_fetches;
        if (first.complete && first.guest_hash && conf.HasOptimization(OptimizationFlag::BlockLinking) && conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
            u64 at = location;
            for (auto next = A64EmitX64::NextLocation(first.block); next && followers.size() < kFollowers;) {
                if (A64::LocationDescriptor{IR::LocationDescriptor{*next}}.SingleStepping() || directory.Find(*next)) break;
                const auto known = [&](const Translated& t) { return t.location == *next; };
                if (*next == at || known(first) || std::any_of(followers.begin(), followers.end(), known)) break;
                at = *next;
                auto& own_fetches = follower_fetches[followers.size()];
                own_fetches.clear();
                Translated follower = Translate(at, callbacks, CompileMode::Install, own_fetches);
                if (!follower.guest_hash) break;
                next = A64EmitX64::NextLocation(follower.block);
                followers.push_back(std::move(follower));
            }
        }

        const auto translated_at = std::chrono::steady_clock::now();
        translate_ns.fetch_add(Nanoseconds(started, translated_at), std::memory_order_relaxed);
        std::unique_lock lock{mutex, std::defer_lock};
        if (mode == CompileMode::Upgrade) {
            if (!lock.try_lock()) return 0;
        } else {
            lock.lock();
        }
        const auto locked_at = std::chrono::steady_clock::now();
        lock_wait_ns += Nanoseconds(translated_at, locked_at);
        struct EmitTime {
            u64& total;
            std::chrono::steady_clock::time_point from;
            ~EmitTime() { total += Nanoseconds(from); }
        } emit_time{emit_ns, locked_at};
        // Another thread may have compiled it meanwhile. An instruction fetch
        // that faulted is reported, and not remembered: the address can become
        // executable later.
        if (const u64 value = directory.Find(location); value && !(value & Directory::kUnverified))
            return speculative ? 0 : value;
        // A caller or its inline dependency may have changed while the code
        // and hash were read. Retry before publishing either to other threads.
        // The word after the last one decides where an incomplete block ends.
        if (ChangedSince(epoch, first.guest_start, first.guest_end + sizeof(u32))) return 0;
        size_t follow = 0;
        while (follow < followers.size() && !directory.Find(followers[follow].location) &&
               !ChangedSince(epoch, followers[follow].guest_start, followers[follow].guest_end + sizeof(u32))) ++follow;
        if (!speculative && credits) {
            --credits;
        } else {
            const auto space = CheckSpace(mode);
            if (space != Space::Ready) return space == Space::Full ? kFull : 0;
        }
        block_of_code.EnsureMemoryCommitted(minimum_space);
        block_of_code.UseColdRegion(true);
        block_of_code.EnsureMemoryCommitted(minimum_space);
        block_of_code.UseColdRegion(false);
        emitter.find_block = [this](IR::LocationDescriptor next) { return Find(next.Value()); };
        u64 offset = 0;
        for (size_t i = 0; i <= follow; ++i) {
            Translated& it = i ? followers[i - 1] : first;
            const auto& its_fetches = i ? follower_fetches[i - 1] : fetches;
            const size_t known_calls = block_of_code.HostCalls().size();
            const size_t first_link = emitter.link_sites.size();
            const auto emitted = emitter.Emit(it.block, i < follow ? std::optional(followers[i].location) : std::nullopt);
            auto& record = emitter.blocks.back();
            ASSERT(record.falls_through == (i < follow));
            if (targets)
                for (size_t link = first_link; link < emitter.link_sites.size(); ++link)
                    targets->push_back(emitter.link_sites[link].target);
            if (const size_t calls = block_of_code.HostCalls().size() - known_calls) {
                call_origins.push_back({it.location, calls, its_fetches});
                for (const unsigned name : emitter.CheckedAccesses(IR::LocationDescriptor{it.location})) call_origins.back().fetches.emplace_back(kCheckedAccess, name);
            }
            const u64 code = CodeOffset(emitted.entrypoint);
            if (!i) offset = code;
            const A64::LocationDescriptor descriptor{IR::LocationDescriptor{it.location}};
            record.guest_bytes = it.complete ? u32(it.guest_end - it.guest_start) : 0;
            record.guest_start_delta = s32(s64(it.guest_start) - s64(descriptor.PC()));
            record.guest_hash = it.complete ? it.guest_hash : 0;
            ++live_blocks;
            NoteCodePages(emitter.blocks.size() - 1, record);
            translated.fetch_add(1, std::memory_order_relaxed);
            if (mode == CompileMode::Upgrade) upgraded.fetch_add(1, std::memory_order_relaxed);
            if (it.complete && !speculative) NoteDemand(emitter.blocks.size() - 1);
        }
        // Other threads read the directory without the lock, and a block goes on
        // into the next one: only now all of them can run.
        for (size_t i = follow + 1; i--;) {
            const Translated& it = i ? followers[i - 1] : first;
            const auto record = emitter.blocks[emitter.blocks.size() - 1 - follow + i];
            if (it.complete) directory.Set(it.location, record.code);
        }
        return offset;
    }

    A64::TranslationOptions Options(A64::TranslationOptions::LeafRange& leaf) const {
        A64::TranslationOptions options{conf.define_unpredictable_behaviour, conf.wall_clock_cntpct};
        // A block goes on after a conditional branch that is not taken. Without
        // the elimination pass every exit would find all registers stored anyway.
        if (conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.check_halt_on_memory_access) {
            options.side_exits = kSideExits;
            if (!conf.enable_cycle_counting) options.inlined_leaf = &leaf;
        }
        return options;
    }
    void Optimize(IR::Block& ir_block) const {
        PassesNeeded needed{true, true};
        if (conf.fastmem_pointer && conf.silently_mirror_fastmem) needed = PrepareMirroredBlock(ir_block);
        if (needed.expand) {
            Optimization::PolyfillPass(ir_block, polyfill_options);
            Optimization::A64CallbackConfigPass(ir_block, conf);
            Optimization::NamingPass(ir_block);
        }
        if (conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.check_halt_on_memory_access) {
            Optimization::A64GetSetElimination(ir_block);
            Optimization::DeadCodeElimination(ir_block);
        }
        if (conf.HasOptimization(OptimizationFlag::ConstProp)) {
            Optimization::ConstantPropagation(ir_block);
            // Neither GetSet elimination nor ConstProp creates A64SetNZCV.
            if (needed.expand || needed.guards) FoldEqualGuards(ir_block);
            if (conf.HasOptimization(OptimizationFlag::BlockLinking)) LinkConstantBranch(ir_block);
            Optimization::DeadCodeElimination(ir_block);
        }
    }

    // The code of stored blocks comes out of the mapped file a page at a time, when the first block of the page is about
    // to run: the file has what all processes of its program ever ran, and each of them needs a tenth of it. The web
    // process of an App with 12 pages would take 3 GB otherwise.
    struct StoredCode {
        static constexpr u64 kPage = A64EmitX64::kStoredPage;
        struct Part {
            u64 begin, end;
            const u8* data;
        };
        std::vector<Part> parts;    // in order, without gaps
        // Commit neighboring pages together, but copy and expose only the
        // pages actually needed. All three states are under the emission lock.
        enum class Page : u8 { Missing, Committed, Present };
        std::vector<Page> pages;
        size_t spare = 0;  // committed but not yet copied
        u64 Begin() const { return parts.front().begin; }
        u64 End() const { return parts.back().end; }
        void Add(u64 begin, u64 size, const u8* data) {
            if (size) parts.push_back({begin, begin + size, data});
        }
        /// Whether code at this offset may be looked at: everything but a stored page nobody has needed yet.
        bool Present(u64 offset) const {
            return parts.empty() || offset < Begin() || offset >= End() || pages[size_t(offset / kPage - Begin() / kPage)] == Page::Present;
        }
        void Commit(BlockOfCode& code, size_t index) {
            // Limit speculative commit to 2 MiB per region, even for
            // sparse users of a large cache. No extra working-set pages.
            constexpr size_t batch = 16;
            constexpr size_t limit = (2 << 20) / kPage;
            const size_t base = size_t(Begin() / kPage);
            const size_t end = std::min({pages.size(), index + batch, index + 1 + (limit - spare)});
            size_t next = index + 1;
            while (next < end && pages[next] == Page::Missing) ++next;
            if (next > index + 1) {
                try {
                    code.CommitRange((base + index) * kPage, (base + next) * kPage);
                    std::fill(pages.begin() + index, pages.begin() + next, Page::Committed);
                    spare += next - index - 1;
                    return;
                } catch (const Xbyak::Error&) {
                    // A speculative allocation must not fail a demand load.
                }
            }
            code.CommitRange((base + index) * kPage, (base + index + 1) * kPage);
        }
        void Need(Generation& shared, u64 offset, u64 size) {
            if (parts.empty() || !size || offset < Begin() || offset >= End()) return;
            const u64 first = Begin() / kPage;
            for (u64 page = offset / kPage; page <= (offset + size - 1) / kPage; ++page) {
                const size_t index = size_t(page - first);
                if (index >= pages.size()) break;
                if (pages[index] == Page::Present) continue;
                if (pages[index] == Page::Missing) Commit(shared.block_of_code, index);
                else --spare;
                u64 at = std::max(page * kPage, Begin());
                const u64 end = std::min((page + 1) * kPage, End());
                auto part = std::upper_bound(parts.begin(), parts.end(), at, [](u64 value, const Part& p) { return value < p.begin; }) - 1;
                for (; at < end; ++part) {
                    const u64 n = std::min(end, part->end) - at;
                    std::memcpy(const_cast<u8*>(shared.Base() + at), part->data + (at - part->begin), size_t(n));
                    at += n;
                }
                pages[index] = Page::Present;
                shared.stored_bytes_copied.fetch_add(size_t(kPage), std::memory_order_relaxed);
            }
        }
        /// Whether Need will copy only what the file is known to have. It takes whole pages, so look at those.
        bool Good(const StoredPages& checked, u64 offset, u64 size) const {
            if (parts.empty() || !size || offset < Begin() || offset >= End()) return true;
            u64 at = std::max(offset / kPage * kPage, Begin());
            const u64 end = std::min((offset + size + kPage - 1) / kPage * kPage, End());
            auto part = std::upper_bound(parts.begin(), parts.end(), at, [](u64 value, const Part& p) { return value < p.begin; }) - 1;
            for (; at < end; ++part) {
                const u64 n = std::min(end, part->end) - at;
                if (!checked.Good(part->data + (at - part->begin), size_t(n))) return false;
                at += n;
            }
            return true;
        }
        /// What is emitted next continues in the last page.
        void Complete(Generation& shared) {
            if (parts.empty()) return;
            pages.resize(size_t((End() - 1) / kPage - Begin() / kPage + 1));
            Need(shared, End() - 1, 1);
        }
    };
    StoredCode stored_hot, stored_cold;
    const u8* stored_view = nullptr;  // the file, while its code and records are in use
    bool stored_copy = false;         // or a copy of its usable part, when that is not all of it
    std::atomic<size_t> stored_bytes_copied{0};

    /// Emits the stored blocks that introduced `calls` host calls, which appends those to the table, and takes back
    /// everything else. False, with the table as before, when they are not exactly the calls that were stored.
    bool RepeatHostCalls(std::span<const u64> words, u64 calls) {
        const size_t before = block_of_code.HostCalls().size();
        u64 repeated = 0;
        std::vector<CallOrigin> origins;
        for (size_t at = 0; at < words.size();) {
            if (words.size() - at < 3 || words[at + 2] > (words.size() - at - 3) / 2) return false;
            CallOrigin origin{words[at], words[at + 1], {}};
            const size_t fetches = size_t(words[at + 2]);
            at += 3;
            for (size_t i = 0; i < fetches; ++i, at += 2) origin.fetches.emplace_back(words[at], words[at + 1]);
            origins.push_back(std::move(origin));
        }
        emitter.discarding = true;
        emitter.find_block = [](IR::LocationDescriptor) -> CodePtr { return nullptr; };
        const u8* const code = block_of_code.getCurr();
        const size_t cold = block_of_code.ColdPosition(), constants = block_of_code.Constants().Count();
        const size_t blocks = emitter.blocks.size(), accesses = emitter.accesses.size(), links = emitter.link_sites.size();
        bool same = true;
        for (const auto& origin : origins) {
            // Replay the actual fetch sequence. A repeated address may have
            // changed even for a block that was never eligible for reuse.
            size_t next = 0;
            const auto get_code = [&](u64 vaddr) -> std::optional<u32> {
                if (next < origin.fetches.size() && origin.fetches[next].first == vaddr) {
                    const u64 word = origin.fetches[next++].second;
                    return word == kNoCode ? std::nullopt : std::optional(u32(word));
                }
                same = false;
                return std::nullopt;
            };
            for (const auto& [address, name] : origin.fetches)
                if (address == kCheckedAccess) emitter.CheckAccess(IR::LocationDescriptor{origin.location}, unsigned(name));
            A64::TranslationOptions::LeafRange leaf;
            IR::Block ir_block = A64::Translate(A64::LocationDescriptor{IR::LocationDescriptor{origin.location}}, get_code, Options(leaf));
            Optimize(ir_block);
            block_of_code.EnsureMemoryCommitted(1024 * 1024);
            block_of_code.UseColdRegion(true);
            block_of_code.EnsureMemoryCommitted(1024 * 1024);
            block_of_code.UseColdRegion(false);
            const size_t known = block_of_code.HostCalls().size();
            emitter.Emit(ir_block);
            same = same && block_of_code.HostCalls().size() - known == origin.calls;
            block_of_code.SetCodePtr(code);
            block_of_code.SetColdPosition(cold);
            block_of_code.Constants().Truncate(constants);
            emitter.blocks.resize(blocks);
            emitter.accesses.resize(accesses);
            emitter.link_sites.resize(links);
            repeated += origin.calls;
            if (!same) break;
        }
        emitter.discarding = false;
        if (same && repeated == calls && block_of_code.HostCalls().size() - before == calls) return true;
        block_of_code.TruncateHostCalls(before);
        std::fprintf(stderr, "[translations] stored blocks do not lead to the same host calls\n");
        return false;
    }

    /// Publishes the block in the table used by the emitted indirect branches.
    void Remember(u64 location, CodePtr code) {
        const u32 level = dispatch_level.load(std::memory_order_acquire);
        const DispatchTable& table = *dispatch_tables[level];
        auto& entry = table.entries[A64EmitX64::DispatchIndex(location, table.mask)];
        const auto& before = reinterpret_cast<const volatile A64EmitX64::FastDispatchEntry&>(entry);
        const u64 old = before.key;  // only counted
        Write(entry, location + 1, code);
        if (old && old != location + 1 && dispatch_replaced.fetch_add(1, std::memory_order_relaxed) > table.mask / 8) GrowDispatchTable(level);
    }
    void Forget(u64 location, CodePtr code) const {
        for (u32 level = 0; level <= dispatch_level.load(std::memory_order_acquire); ++level) {
            const DispatchTable& table = *dispatch_tables[level];
            auto* const entry = reinterpret_cast<volatile long long*>(&table.entries[A64EmitX64::DispatchIndex(location, table.mask)]);
            // Only this very block: another thread can have written the one that replaces it.
            long long expected[2] = {static_cast<long long>(location + 1), reinterpret_cast<long long>(code)};
            _InterlockedCompareExchange128(entry, 0, 0, expected);
        }
    }
    static void Write(A64EmitX64::FastDispatchEntry& entry, u64 key, CodePtr code) {
        auto* target = reinterpret_cast<volatile long long*>(&entry);
        long long expected[2] = {target[0], target[1]};
        while (!_InterlockedCompareExchange128(target, reinterpret_cast<long long>(code), static_cast<long long>(key), expected)) {}
    }

    /// The newest block for a location that is not retired yet, of those that can run.
    void Retire(u64 location) {
        const u64 pc = A64::LocationDescriptor{IR::LocationDescriptor{location}}.PC();
        const auto is_it = [&](u32 index) {
            const auto block = emitter.blocks[index];
            return block.location == location && !block.retired;
        };
        if (const auto it = code_pages.find(pc / kCodePage); it != code_pages.end())
            for (u32 at = it->second; at; at = page_blocks[at - 1].next) // the newest first
                if (is_it(page_blocks[at - 1].block)) return RetireLocked(page_blocks[at - 1].block);
        for (auto it = wide_blocks.rbegin(); it != wide_blocks.rend(); ++it)
            if (is_it(*it)) return RetireLocked(*it);
    }
    void RetireLocked(size_t index) {
        const auto block = emitter.blocks[index];
        if (directory.Published(block.location) == block.code) directory.Set(block.location, 0);
        std::atomic_thread_fence(std::memory_order_seq_cst);  // see Get
        for (u32 level = 0; level <= dispatch_level.load(std::memory_order_acquire); ++level) {
            const DispatchTable& table = *dispatch_tables[level];
            auto& entry = table.entries[A64EmitX64::DispatchIndex(block.location, table.mask)];
            // A thread that replaces it meanwhile has another block, or this one's old entry and removes that again.
            const auto& now = reinterpret_cast<const volatile A64EmitX64::FastDispatchEntry&>(entry);
            if (now.key == block.location + 1) Write(entry, 0, nullptr);
        }
        if (block.retired) return;
        --live_blocks;
        emitter.blocks.Retire(index);
        // Direct links and per-mode target tables may still point at the old code, once it has run.
        if (stored_hot.Present(block.code)) emitter.RedirectRetiredBlock(block);
    }

    static u64 GuestStart(const A64EmitX64::BlockRecord& block) {
        return A64::LocationDescriptor{IR::LocationDescriptor{block.location}}.PC() + block.guest_start_delta;
    }
    /// At least one instruction: a block whose code could not be read (guest_bytes 0) still stands for its first one.
    static u64 GuestBytes(const A64EmitX64::BlockRecord& block) { return std::max<u64>(block.guest_bytes, sizeof(u32)); }
    static bool Overlaps(const A64EmitX64::BlockRecord& block, u64 start, u64 end) {
        const u64 pc = GuestStart(block);
        return pc < end && pc + GuestBytes(block) > start;
    }

    /// Files a block under the pages of guest code it was translated from; under `mutex`.
    void NoteCodePages(size_t index, const A64EmitX64::BlockRecord& block) {
        const u64 pc = GuestStart(block);
        const u64 first = pc / kCodePage, last = (pc + GuestBytes(block) - 1) / kCodePage;
        if (last - first >= kCodePageScan) {
            wide_blocks.push_back(u32(index));
            return;
        }
        for (u64 page = first; page <= last; ++page) {
            u32& head = code_pages[page];
            u32 at = free_page_block;
            if (at) free_page_block = page_blocks[at - 1].next;
            else {
                page_blocks.emplace_back();
                at = u32(page_blocks.size());
            }
            page_blocks[at - 1] = {u32(index), head};
            head = at;
        }
    }
    /// Retires the blocks of one page that overlap [start, end), and drops retired ones from its list.
    void RetireOnPage(u32& head, u64 start, u64 end) {
        for (u32* link = &head; *link;) {
            const u32 at = *link;
            const u32 index = page_blocks[at - 1].block;
            const auto block = emitter.blocks[index];
            const bool retire = !block.retired && Overlaps(block, start, end);
            if (retire) RetireLocked(index);
            if (!block.retired && !retire) {
                link = &page_blocks[at - 1].next;
                continue;
            }
            *link = page_blocks[at - 1].next;
            page_blocks[at - 1].next = free_page_block;
            free_page_block = at;
        }
    }
    /// Whether guest code in [start, end) was invalidated after `epoch` was read; under `mutex`.
    bool ChangedSince(u64 epoch, u64 start, u64 end) const {
        const u64 now = invalidation_epoch.load(std::memory_order_relaxed);
        if (now - epoch > recent_invalidations.size()) return true;
        for (; epoch != now; ++epoch)
            if (const auto& [low, high] = recent_invalidations[epoch % recent_invalidations.size()]; low < end && high > start) return true;
        return false;
    }
    static constexpr u64 kCodePage = 4096, kCodePageScan = 64;
    struct PageBlock { u32 block, next; };  // index into emitter.blocks; position in page_blocks plus one, 0 ends the list
    std::vector<PageBlock> page_blocks;
    u32 free_page_block = 0;
    std::unordered_map<u64, u32> code_pages;  // the first of its page_blocks, plus one
    std::vector<u32> wide_blocks;             // over more than kCodePageScan pages
    std::array<std::pair<u64, u64>, 1024> recent_invalidations{};

    Optimization::PolyfillOptions polyfill_options;
    Directory directory{emitter.blocks};
    // Translation reads the epoch outside the emission lock. Keep the
    // epoch and parallel translation accounting off the writer's line.
    alignas(64) std::atomic<u64> invalidation_epoch{0};
    alignas(64) std::atomic<u64> translate_ns{0};
    alignas(64) u64 lock_wait_ns = 0, emit_ns = 0;  // under the emission lock
    std::atomic<size_t> translated{0}, loaded{0}, reused{0}, rejected{0};
    std::atomic<size_t> upgraded{0};  // of `translated`, by Recompile
    // Where translation time goes (statistics only).
    std::atomic<u64> verify_ns{0};
    static u64 Nanoseconds(std::chrono::steady_clock::time_point from,
                           std::chrono::steady_clock::time_point to = std::chrono::steady_clock::now()) {
        return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
    }

    static constexpr size_t kSideExits = 8;

    u64 prelude_end = 0, prelude_cold = 0, saved_code = 0, saved_cold = 0;
    size_t prelude_constants = 0, prelude_calls = 0;
    size_t saved_constants = 0, saved_calls = 0, saved_blocks = 0, saved_accesses = 0, saved_links = 0;
    std::atomic<size_t> verify_waiters{0};
    // Already under mutex. No instrumentation in generated code or on
    // ready hits. Preserve the old time for previously prepared blocks.
    struct Demand { u32 index, elapsed_ms; };
    std::unique_ptr<LazyArray<Demand>> demand;
    size_t demand_count = 0, demand_limit = 0;
    u64 demand_start = 0;
    void NoteDemand(size_t index) {
        if (demand_count < demand_limit)
            (*demand)[demand_count++] = {u32(index), u32(std::min<u64>(GetTickCount64() - demand_start, UINT32_MAX))};
    }
    size_t loaded_links = 0;  // immutable, unlike saved_links
    std::vector<CallOrigin> call_origins;  // since the last save
    // Load stopped before the end of the file (a write cut short, or a copy
    // taken while another process appended): the next append starts here.
    u64 valid_file_bytes = 0;
    bool damaged_tail = false;
    bool full = false; // set by Load

    StoredIndex stored_index;
    std::unique_ptr<LazyArray<u32>> recent;  // the table for the blocks after those of the index
    size_t indexed_blocks = 0;               // the first of the stored ones
    std::jthread read_ahead;                 // see Load
    // For Index, under save_mutex.
    size_t index_covers = 0;       // blocks of the file when the current index was written, 0 without one
    bool index_rewritten = false;  // by this process
    bool index_failed = false;     // do not try again in this process

    u64 Layout() const {
        // Everything besides the host executable that shapes emitted code.
        const u64 fields[] = {prelude_end, prelude_constants, prelude_calls, u64(block_of_code.HostFeatures()),
                              conf.check_halt_on_memory_access, conf.fastmem_address_space_bits, conf.fastmem_exclusive_access,
                              conf.silently_mirror_fastmem, conf.recompile_on_fastmem_failure, u64(conf.optimizations),
                              conf.unsafe_optimizations, conf.cntfrq_el0, conf.ctr_el0, conf.dczid_el0, conf.hook_isb,
                              conf.hook_hint_instructions, conf.hook_data_cache_operations, conf.define_unpredictable_behaviour,
                              conf.enable_cycle_counting, conf.wall_clock_cntpct, sizeof(A64JitState), kSideExits, conf.code_cache_size,
                              GetExclusiveMonitorProcessorCount(conf.global_monitor), sizeof(A64EmitX64::BlockRecord),
                              emitter.trace_dispatch};
        return HashBytes(fields, sizeof fields);
    }
};

size_t Generation::Recompile(const std::filesystem::path& path, UserCallbacks* callbacks, const std::atomic<bool>& stop) {
    // Stream checksums in aligned chunks. Even an App's first segment can
    // be hundreds of MiB. Only read its block records after verification.
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto end = std::streamoff(in.tellg());
    if (end < std::streamoff(sizeof(FileHeader)) || end > (1LL << 30)) return 0;
    in.seekg(0);
    FileHeader header;
    if (!in.read(reinterpret_cast<char*>(&header), sizeof header)
        || (header.magic != kFileMagic && header.magic != kHintsMagic) || header.layout != Layout()) return 0;
    using Record = A64EmitX64::BlockRecord;
    std::vector<Record> batch(2048);
    char* const buffer = reinterpret_cast<char*>(batch.data());
    size_t prepared = 0, remaining = shared_code_load_limit;
    // try_lock alone can still leave the guest waiting behind every
    // other emission. Sit out sustained bursts of demand compilation.
    const auto other_blocks = [&] { return translated.load(std::memory_order_relaxed) - upgraded.load(std::memory_order_relaxed); };
    size_t last = other_blocks();
    for (u64 at = sizeof header; !stop && at + sizeof(SegmentHeader) <= u64(end);) {
        SegmentHeader s;
        at += sizeof s;
        if (!in.read(reinterpret_cast<char*>(&s), sizeof s) || s.magic != kSegmentMagic || !s.blocks ||
            s.blocks > remaining || !s.Fits(end - at)) break;
        remaining -= s.blocks;
        u64 hash = header.magic == kHintsMagic ? (0xcbf29ce484222325ULL ^ s.Payload()) : s.ChecksumSeed();
        for (size_t left = s.Payload(); left;) {
            const size_t n = std::min(left, batch.size() * sizeof(Record));
            if (stop || !in.read(buffer, n)) return prepared;
            hash = HashChunk(buffer, n, hash);
            left -= n;
        }
        if (hash != s.checksum) break;
        in.seekg(at + s.code_size + s.cold_size + s.constants * 16 + s.origins * 8);
        for (size_t left = s.blocks; left;) {
            const size_t n = std::min(left, batch.size());
            if (!in.read(buffer, n * sizeof(Record))) return prepared;
            MEMORYSTATUSEX memory{sizeof memory};
            if (!GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < (2ULL << 30) ||
                memory.ullAvailPageFile < (2ULL << 30)) return prepared;
            for (size_t i = 0; i < n; ++i) {
                if (i % 128 == 0) {
                    size_t now = other_blocks();
                    while (now - last >= 32 && !stop) {
                        last = now;
                        const auto start = std::chrono::steady_clock::now();
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        now = other_blocks();
                        // Account for coarse host timers: about 32 blocks/ms.
                        if (Nanoseconds(start) > (now - last) * 32000) break;
                    }
                    last = now;
                }
                if (stop || prepared >= (1u << 20)) return prepared;
                const auto& b = batch[i];
                const A64::LocationDescriptor loc{IR::LocationDescriptor{b.location}};
                if (b.retired || !b.guest_hash || !b.guest_bytes || b.guest_bytes > 4096 ||
                    b.guest_start_delta > 0 || -s64(b.guest_start_delta) >= b.guest_bytes ||
                    (b.guest_start_delta & 3) || (b.location & 3) || loc.SingleStepping() ||
                    loc.UniqueHash() != b.location || directory.Find(b.location)) continue;
                // This comparison only filters predictions. Compile fetches
                // anew and checks invalidations across translation as usual.
                if (GuestHash(GuestStart(b), b.guest_bytes, callbacks) == b.guest_hash)
                    prepared += Compile(b.location, callbacks, CompileMode::Upgrade) != 0;
            }
            left -= n;
        }
        at += s.Payload();
        in.seekg(at);
    }
    return prepared;
}

PreparedCode Generation::Prepare(const std::vector<u64>& locations, UserCallbacks* callbacks, const std::atomic<bool>& stop) {
    PreparedCode prepared;
    const size_t count = loaded.load(std::memory_order_relaxed);
    if (!count || locations.empty()) return prepared;
    // Work in predicted order. A new mapping can add a short list long
    // after startup. Never rescan an entire cache to prepare that list.
    constexpr size_t budget = size_t(256) << 20;
    const auto page_bytes = [](u64 offset, u64 size) {
        constexpr u64 page = StoredCode::kPage;
        return size ? ((offset % page + size + page - 1) / page) * page : u64{0};
    };
    Scouts scouts{*this, locations, stop};
    constexpr size_t group_size = Scouts::kGroup;
    std::vector<size_t> group;
    size_t site = 0;
    bool full = false;
    for (size_t begin = 0; begin < locations.size(); begin += group_size) {
        if (stop.load(std::memory_order_relaxed)) break;
        if (stored_bytes_copied.load(std::memory_order_relaxed) >= budget) {
            prepared.limited = true;
            break;
        }
        if (begin % 4096 == 0) {
            MEMORYSTATUSEX memory{sizeof memory};
            if (!GlobalMemoryStatusEx(&memory) || memory.ullAvailPhys < (2ULL << 30) ||
                memory.ullAvailPageFile < (2ULL << 30)) {
                prepared.limited = true;
                break;
            }
        }
        group.clear();
        const size_t end = std::min(locations.size(), begin + group_size);
        const size_t* const found = scouts.Group(begin / group_size);
        for (size_t j = begin; j < end; ++j) {
            const size_t i = found[j - begin];
            if (i == LocationTable::kNone || !directory.Undecided(locations[j])) continue;
            if (stop.load(std::memory_order_relaxed)) return prepared;
            if (verify_waiters.load(std::memory_order_relaxed)) {
                std::this_thread::yield();
                continue;
            }
            // Loaded records never move. All fields except retired are
            // immutable. Read guest memory without the emission lock:
            // a map writer may need it to retire blocks. What it changes
            // meanwhile shows in the epoch, as for Compile.
            const auto block = emitter.blocks[i];
            const u64 epoch = invalidation_epoch.load();
            if (!block.guest_bytes || block.guest_bytes > kCodePage ||
                GuestHash(GuestStart(block), block.guest_bytes, callbacks) != block.guest_hash) continue;
            const size_t followers = MatchingFollowers(i, block, callbacks);
            std::unique_lock lock{mutex, std::try_to_lock};
            if (!lock) continue;
            if (requested) return {.limited = true};
            if (!directory.Undecided(block.location) || !StillCurrent(i, block, epoch)) continue;
            // Demand may have taken more pages during GuestHash. Under the
            // same lock as Need, allow for both ranges even if they are all
            // cold. Stop a little early rather than publish a partial block.
            u64 cost = 0;
            auto part = block;
            for (size_t next = i;; part = emitter.blocks[++next]) {
                cost += page_bytes(part.code, part.code_bytes) + page_bytes(part.cold_code, part.cold_bytes);
                if (!part.falls_through) break;
            }
            if (stop.load(std::memory_order_relaxed)) return prepared;
            if (stored_bytes_copied.load(std::memory_order_relaxed) + cost > budget) {
                prepared.limited = full = true;
                break;
            }
            group.push_back(i);
            ++prepared.blocks;
            Publish(i, block, followers, epoch, [&](size_t next) {
                group.push_back(next);
                ++prepared.blocks;
            });
        }
        // EmitLinkStubs appends sites in cold-code order. Wait for the
        // whole group before linking, so forward edges can hit it too.
        // Never touch a displacement until the source has been published.
        for (const size_t index : group) {
            if (stop.load(std::memory_order_relaxed)) return prepared;
            const auto block = emitter.blocks[index];
            if (!block.cold_bytes) continue;
            site = FirstLoadedSite(index, block.cold_code, site);
            // Check the source once for all its outgoing edges. Do not
            // block demand verification or hold the lock across sources.
            if (verify_waiters.load(std::memory_order_relaxed)) continue;
            std::unique_lock lock{mutex, std::try_to_lock};
            if (!lock) continue;
            if (requested) return {.limited = true};
            if (directory.Published(block.location) != block.code) continue;
            const u64 limit = u64(block.cold_code) + block.cold_bytes;
            while (site < loaded_links) {
                const auto edge = emitter.link_sites[site];
                if (edge.stub >= limit) break;
                ++site;
                if (verify_waiters.load(std::memory_order_relaxed)) break;
                if (const CodePtr target = Find(edge.target)) {
                    PatchLink(edge, target);
                    ++prepared.links;
                }
            }
        }
        if (full) break;
    }
    return prepared;
}

bool Generation::Load(const std::filesystem::path& path, u64 identity, bool will_save) {
    std::lock_guard lock{mutex};
    ASSERT_MSG(emitter.blocks.empty(), "translations must be loaded before any block is compiled");
    const auto index_path = IndexPath(path);
    bool indexed = stored_index.Open(index_path, identity, Layout());
    SCOPE_EXIT {
        if (indexed) return;
        // It describes another file, or is damaged itself.
        const bool stale = stored_index.view;
        stored_index.Close();
        if (stale && will_save) RemoveIndex(index_path);
    };
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, indexed ? FILE_ATTRIBUTE_NORMAL : FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return indexed = false;
    SCOPE_EXIT { CloseHandle(file); };
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size_t(size.QuadPart) < sizeof(FileHeader)) return indexed = false;
    const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) return false;
    SCOPE_EXIT { CloseHandle(mapping); };
    // A reader can race the owner repairing a tail between GetFileSizeEx
    // and CreateFileMapping. Never assume a view spans the earlier size.
    LARGE_INTEGER mapped_size;
    if (!GetFileSizeEx(file, &mapped_size) || mapped_size.QuadPart < size.QuadPart) return false;
    const u8* bytes = static_cast<const u8*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size_t(size.QuadPart)));
    if (!bytes) return false;
    bool keep_view = false;
    SCOPE_EXIT { if (!keep_view) UnmapViewOfFile(bytes); };
    FileHeader header;
    std::memcpy(&header, bytes, sizeof header);
    if (header.magic != kFileMagic || header.identity != identity || header.layout != Layout()) return indexed = false;

    indexed = indexed && stored_index.Intact() && stored_index.Describes(bytes, size_t(size.QuadPart));

    // The segments that follow each other, before anything of them is taken over.
    struct Stored {
        SegmentHeader header;
        const u8* payload;
        const u8* records;    // blocks, then accesses, then links
        const u8* constants;  // then origins; both also in the index
        bool intact = false;
    };
    std::vector<Stored> segments;
    const size_t end = size_t(size.QuadPart);
    size_t blocks = 0;
    bool limited = false;
    const auto follow = [&] {
        segments.clear();
        blocks = 0;
        limited = false;
        const u8* kept = indexed ? stored_index.Kept() : nullptr;
        u64 next_code = saved_code, next_cold = saved_cold, next_constant = saved_constants, next_call = saved_calls;
        for (size_t at = sizeof header; end - at >= sizeof(SegmentHeader);) {
            // The headers are all over the file. What the index describes stays unread.
            const bool described = indexed && segments.size() < stored_index.header.segments;
            SegmentHeader s;
            if (described) s = stored_index.Segment(segments.size());
            else std::memcpy(&s, bytes + at, sizeof s);
            const u64 payload = s.Payload();
            if (s.magic != kSegmentMagic || !s.Fits(end - at - sizeof s) || s.code_offset != next_code || s.cold_offset != next_cold ||
                s.constant_first != next_constant || s.call_first != next_call) break;
            // Keep the earliest segments, which hold the code that every launch
            // runs. The next append replaces the later ones (valid_file_bytes).
            if (blocks + s.blocks > shared_code_load_limit) {
                limited = true;
                break;
            }
            const u8* const p = bytes + at + sizeof s;
            const u8* const constants = p + s.code_size + s.cold_size;
            const size_t words = size_t(s.constants * 2 + s.origins);
            segments.push_back({s, p, constants + words * 8, described ? kept : constants, described});
            if (described) kept += words * 8;
            blocks += size_t(s.blocks);
            next_code += s.code_size, next_cold += s.cold_size, next_constant += s.constants, next_call += s.calls;
            at += sizeof s + size_t(payload);
        }
        // An index stands for all the segments that it describes, or for none.
        return !indexed || segments.size() >= stored_index.header.segments;
    };
    if (!follow()) {
        indexed = false;
        follow();
    }
    if (indexed)
        emitter.stored_pages.Set(bytes, stored_index.header.file_bytes, stored_index.PageHashes(), [index_path] {
            // The next launch compares everything, and cuts the file there.
            std::fprintf(stderr, "[translations] a stored page is damaged: %s\n", index_path.filename().string().c_str());
            RemoveIndex(index_path);
        });
    // Several processes of an App load the same file: one of them reads it all for the checksums.
    static std::mutex known_mutex;
    static std::set<std::array<u64, 7>> known;  // volume, file, write time, offset, size, header, checksum
    BY_HANDLE_FILE_INFORMATION info{};
    const bool identified = GetFileInformationByHandle(file, &info);
    const auto key = [&](const Stored& s) {
        return std::array<u64, 7>{info.dwVolumeSerialNumber, u64(info.nFileIndexHigh) << 32 | info.nFileIndexLow,
                                  u64(info.ftLastWriteTime.dwHighDateTime) << 32 | info.ftLastWriteTime.dwLowDateTime,
                                  u64(s.payload - bytes), s.header.Payload(), s.header.ChecksumSeed(), s.header.checksum};
    };
    // An App has some hundred MiB, and nothing of it runs before the end of
    // this. The daemons have a few, which one thread reads as fast.
    const size_t unread = end - (indexed ? size_t(stored_index.header.file_bytes) : 0);
    const size_t helpers = unread < (size_t(16) << 20) ? 0 : std::clamp<size_t>(std::thread::hardware_concurrency() / 2, 1, 6) - 1;
    const auto each = [helpers](size_t count, const auto& work) {
        std::atomic<size_t> next{0};
        const auto run = [&] { for (size_t i; (i = next.fetch_add(1)) < count;) work(i); };
        std::vector<std::jthread> threads;
        for (size_t i = 1; i < count && threads.size() < helpers; ++i) threads.emplace_back(run);
        run();
    };
    each(segments.size() + 1, [&](size_t i) {
        if (!i--) {
            // The first translation of the host process makes the decoder's tables.
            A64::TranslationOptions::LeafRange leaf;
            A64::Translate(A64::LocationDescriptor{0, FP::FPCR{}}, [](u64) { return std::optional<u32>(0xD65F03C0); }, Options(leaf));
            return;
        }
        if (segments[i].intact) return;
        if (identified) {
            std::lock_guard known_lock{known_mutex};
            if (known.contains(key(segments[i]))) segments[i].intact = true;
        }
        if (segments[i].intact) return;
        const auto& s = segments[i].header;
        segments[i].intact = HashChunk(segments[i].payload, size_t(s.Payload()), s.ChecksumSeed()) == s.checksum;
        if (!identified || !segments[i].intact) return;
        std::lock_guard known_lock{known_mutex};
        known.insert(key(segments[i]));
    });

    // Halving the remaining space per segment alone can leave less than
    // one compilation after several appends. Keep the same demand reserve
    // as precompilation, capped at half the initial space for small caches.
    const size_t reserve = std::min(demand_reserve, block_of_code.SpaceRemaining() / 2);
    size_t taken = 0, records = 0;
    for (; taken < segments.size() && segments[taken].intact; ++taken) {
        const SegmentHeader& s = segments[taken].header;
        const u8* const constants = segments[taken].constants;
        block_of_code.SetCodePtr(Base() + s.code_offset);
        block_of_code.SetColdPosition(size_t(s.cold_offset));
        const size_t required = std::max(s.code_size, s.cold_size);
        const size_t available = block_of_code.SpaceRemaining();
        const bool fits = required <= available / 2 && available - required >= reserve;
        // Uses the space of the first segment, whose code is copied over it later.
        block_of_code.SetCodePtr(Base() + saved_code);
        block_of_code.SetColdPosition(saved_cold);
        if (!fits || s.constant_first + s.constants >= constant_warning ||
            s.cold_offset + s.cold_size + (records + s.blocks) * redirect_space + minimum_space > conf.code_cache_size) break;
        records += size_t(s.blocks);
        std::vector<u64> origins(size_t(s.origins));
        std::memcpy(origins.data(), constants + s.constants * 16, origins.size() * 8);
        if (!RepeatHostCalls(origins, s.calls)) break;
        block_of_code.Constants().Append(constants, size_t(s.constants));
    }
    // Hitting a resource limit or failing host-call replay is not
    // evidence of damage. Leave such suffixes alone on a read-only hit.
    damaged_tail = taken < segments.size() ? !segments[taken].intact : !limited;
    // What this launch adds to a file with no room left would not be loaded
    // by the next one either. Replacing the tail needs a private copy of all
    // the rest first, 1 GB for a big App. So leave such a file as it is.
    full = limited && taken == segments.size() && blocks + shared_code_load_limit / 256 >= shared_code_load_limit;
    segments.resize(taken);
    const size_t at = segments.empty() ? sizeof header : size_t(segments.back().payload - bytes) + size_t(segments.back().header.Payload());
    if (at != end && will_save && !full) {
        valid_file_bytes = at;
        // The next append cuts the file, which Windows refuses while a view of it exists.
        if (taken) {
            u8* const copy = static_cast<u8*>(VirtualAlloc(nullptr, at, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!copy) throw std::bad_alloc();
            std::memcpy(copy, bytes, at);
            for (Stored& segment : segments) segment.payload = copy + (segment.payload - bytes), segment.records = copy + (segment.records - bytes);
            stored_copy = true;
            stored_view = copy;
            if (indexed) emitter.stored_pages.Move(copy);
        }
    } else if (taken) {
        keep_view = true;
        stored_view = bytes;
    }
    for (const Stored& segment : segments) {
        stored_hot.Add(segment.header.code_offset, segment.header.code_size, segment.payload);
        stored_cold.Add(segment.header.cold_offset, segment.header.cold_size, segment.payload + segment.header.code_size);
    }
    if (taken) {
        const SegmentHeader& last = segments.back().header;
        block_of_code.SetCodePtr(Base() + last.code_offset + last.code_size);
        block_of_code.SetColdPosition(size_t(last.cold_offset + last.cold_size));
        block_of_code.CommittedUpToPositions();
        stored_hot.Complete(*this);
        stored_cold.Complete(*this);
    }
    constexpr size_t block_size = sizeof(A64EmitX64::BlockRecord), access_size = sizeof(A64EmitX64::AccessRecord);
    std::vector<std::pair<const u8*, size_t>> parts;
    for (const Stored& segment : segments) {
        const SegmentHeader& s = segment.header;
        const u8* const stored_accesses = segment.records + size_t(s.blocks) * block_size;
        parts.emplace_back(segment.records, size_t(s.blocks));
        emitter.accesses.Attach(stored_accesses, size_t(s.accesses));
        emitter.link_sites.Attach(stored_accesses + size_t(s.accesses) * access_size, size_t(s.links));
    }
    emitter.blocks.Attach(parts);
    const size_t stored = emitter.blocks.stored();
    entered.resize(stored ? stored / 64 + 1 : 0);
    // The records of what the index describes stay unread.
    if (indexed && stored) {
        indexed_blocks = std::min<size_t>(stored, size_t(stored_index.header.blocks));
        index_covers = indexed_blocks;
        live_blocks = size_t(stored_index.header.live);
        directory.tables[0] = {stored_index.Slots(), stored_index.header.slots, 0, indexed_blocks};
    }
    if (const size_t more = stored - indexed_blocks) {
        ASSERT(more < LocationTable::kNumber);
        LocationTable& table = directory.tables[1];
        recent = std::make_unique<LazyArray<u32>>(size_t(LocationTable::Slots(more)));
        table = {recent->data(), LocationTable::Slots(more), indexed_blocks, more};
        const auto location_of = [&](u32 number) { return emitter.blocks[table.first + number].location; };
        size_t first = 0;
        for (const auto& [records, count] : parts) {
            for (size_t i = std::max(first, indexed_blocks); i < first + count; ++i) {
                A64EmitX64::BlockRecord block;
                std::memcpy(&block, records + (i - first) * block_size, block_size);
                if (block.retired) continue;
                ++live_blocks;
                if (block.guest_hash) LocationTable::Insert(recent->data(), table.capacity, block.location, u32(i - table.first), location_of);
            }
            first += count;
        }
    }
    if (indexed && stored) {
        // Nothing has read the file. When it is not in memory either, the App would wait for each page that it comes to,
        // some ten thousand of them, a tenth of a millisecond every time. So have all of it read while it starts, first
        // what the search for a block needs. This only fills the memory of the system: the pages are compared when used.
        std::vector<std::pair<const void*, size_t>> ranges;
        ranges.emplace_back(stored_index.Slots(), size_t(stored_index.header.slots) * sizeof(u32));
        // The first segments have what every launch runs.
        for (const Stored& s : segments) {
            if (stored_copy) break;
            const size_t blocks = size_t(s.header.blocks) * block_size;
            ranges.emplace_back(s.records, blocks);
            ranges.emplace_back(s.records + blocks + size_t(s.header.accesses) * access_size, size_t(s.header.links) * sizeof(A64EmitX64::LinkSite));
            ranges.emplace_back(s.payload, size_t(s.header.code_size + s.header.cold_size));
        }
        read_ahead = std::jthread([ranges = std::move(ranges)](std::stop_token stop) {
            constexpr size_t most = size_t(4) << 20;
            for (const auto& [data, size] : ranges) {
                for (size_t at = 0; at < size; at += most) {
                    WIN32_MEMORY_RANGE_ENTRY range{const_cast<u8*>(static_cast<const u8*>(data)) + at, std::min(most, size - at)};
                    if (stop.stop_requested() || !PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0)) return;
                }
            }
        });
    }
    // For the first of those that come into use. It grows with the others.
    directory.Reserve(std::min(stored / 8, size_t(1) << 17));
    saved_code = CodeOffset(block_of_code.getCurr());
    saved_cold = block_of_code.ColdPosition();
    saved_constants = block_of_code.Constants().Count();
    saved_calls = block_of_code.HostCalls().size();
    saved_blocks = emitter.blocks.size();
    saved_accesses = emitter.accesses.size();
    saved_links = emitter.link_sites.size();
    loaded_links = saved_links;
    loaded = saved_blocks;
    if (number == 1 && saved_blocks &&
        (block_of_code.SpaceRemaining() <= prepare_at ||
         saved_cold + live_blocks * redirect_space + prepare_at >= conf.code_cache_size ||
         saved_constants >= constant_warning - 4096)) {
        preparing = true;
        RequestNext(true);
    }
    return saved_blocks != 0;
}

bool Generation::Save(const std::filesystem::path& path, u64 identity, bool finish_install) {
    std::lock_guard saving{save_mutex};
    if (save_failed) return false;
    if (full) {
        std::lock_guard lock{mutex};
        call_origins.clear();
        return true;
    }
    // Even if the install was entirely covered by the prefix, leaving a
    // torn tail forces the next writer to copy that whole prefix again.
    if (finish_install && saved_blocks && valid_file_bytes && damaged_tail) {
        std::error_code ec;
        std::filesystem::resize_file(path, valid_file_bytes, ec);
        if (ec) return false;
        valid_file_bytes = 0;
    }
    std::vector<u8> segment;
    SegmentHeader s{};
    std::vector<u64> origins;
    const A64EmitX64::AccessRecord* accesses;
    const A64EmitX64::LinkSite* links;
    bool first;
    {
        std::lock_guard lock{mutex};
        s.code_offset = saved_code;
        s.code_size = CodeOffset(block_of_code.getCurr()) - saved_code;
        s.cold_offset = saved_cold;
        s.cold_size = block_of_code.ColdPosition() - saved_cold;
        s.constant_first = saved_constants;
        s.constants = block_of_code.Constants().Count() - saved_constants;
        s.call_first = saved_calls;
        s.calls = block_of_code.HostCalls().size() - saved_calls;

        for (const auto& origin : call_origins) {
            origins.insert(origins.end(), {origin.location, origin.calls, origin.fetches.size()});
            for (const auto& [address, word] : origin.fetches) origins.insert(origins.end(), {address, word});
        }
        s.origins = origins.size();
        s.blocks = emitter.blocks.size() - saved_blocks;
        s.accesses = emitter.accesses.size() - saved_accesses;
        s.links = emitter.link_sites.size() - saved_links;
        if (!s.blocks) return true;
        first = saved_code == prelude_end;
        accesses = emitter.accesses.From(saved_accesses);
        links = emitter.link_sites.From(saved_links);
        call_origins.clear();
    }
    // Code and records have fixed addresses. Allocate and first-touch
    // outside the emission lock, then bound each hold to one chunk.
    segment.resize(sizeof s + size_t(s.Payload()));
    u8* const code = segment.data() + sizeof s;
    u8* const cold = code + s.code_size;
    u8* p = code;
    const auto copy_locked = [&](const u8* src, size_t bytes) {
        while (bytes) {
            const size_t n = std::min<size_t>(bytes, 512 * 1024);
            std::lock_guard lock{mutex};
            std::memcpy(p, src, n);
            src += n;
            p += n;
            bytes -= n;
        }
    };
    copy_locked(Base() + saved_code, s.code_size);
    copy_locked(Base() + saved_cold, s.cold_size);
    {
        std::lock_guard lock{mutex};
        block_of_code.Constants().Copy(p, saved_constants, size_t(s.constants));
    }
    p += s.constants * 16;
    if (!origins.empty()) std::memcpy(p, origins.data(), origins.size() * 8);
    p += origins.size() * 8;
    // Copy retirement flags LAST. If we saw a patched entry, RetireLocked
    // has also marked its record dead. Otherwise Load checks the original
    // block against guest memory. Retired entries are never reactivated.
    copy_locked(reinterpret_cast<const u8*>(emitter.blocks.From(saved_blocks)), s.blocks * sizeof(A64EmitX64::BlockRecord));
    saved_code += s.code_size;
    saved_cold += s.cold_size;
    saved_constants += size_t(s.constants);
    saved_calls += size_t(s.calls);
    saved_blocks += size_t(s.blocks);
    saved_accesses += size_t(s.accesses);
    saved_links += size_t(s.links);
    // StoredRecords uses fixed-address, append-only storage. Restore the
    // stubs in our private copy, never in live code.
    if (s.accesses) std::memcpy(p, accesses, s.accesses * sizeof(*accesses));
    p += s.accesses * sizeof(*accesses);
    if (s.links) std::memcpy(p, links, s.links * sizeof(*links));
    for (size_t i = 0; i < s.links; ++i) {
        const auto site = links[i];
        const s32 displacement = s32(site.stub) - s32(site.displacement + 4);
        u8* const copy = site.displacement >= s.cold_offset ? cold + (site.displacement - s.cold_offset) : code + (site.displacement - s.code_offset);
        std::memcpy(copy, &displacement, 4);
    }
    s.magic = kSegmentMagic;
    s.checksum = HashChunk(segment.data() + sizeof s, segment.size() - sizeof s, s.ChecksumSeed());
    std::memcpy(segment.data(), &s, sizeof s);

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    save_failed = true;
    if (!first && valid_file_bytes) {
        // Appended after unusable bytes, a segment could never be loaded again.
        std::filesystem::resize_file(path, valid_file_bytes, ec);
        if (ec) return false;
        valid_file_bytes = 0;
    }
    std::ofstream out(path, std::ios::binary | (first ? std::ios::trunc : std::ios::app));
    if (first) {
        const FileHeader header{kFileMagic, identity, Layout(), 0};
        out.write(reinterpret_cast<const char*>(&header), sizeof header);
    }
    out.write(reinterpret_cast<const char*>(segment.data()), std::streamsize(segment.size()));
    out.close();
    save_failed = !out;
    return !save_failed;
}

namespace {

/// Reads a file from its start on, and hashes its pages (StoredPages) on the way.
class PageReader {
public:
    PageReader(HANDLE file, const std::atomic<bool>& stop) : file(file), stop(stop), chunk(size_t(1) << 20) {}
    /// Passes the next `size` bytes to `use` in pieces. False at the end of the file, or when it is to stop.
    template<typename F>
    bool Take(u64 size, const F& use) {
        while (size) {
            if (used == have && !Fill()) return false;
            const size_t n = size_t(std::min<u64>(size, have - used));
            use(chunk.data() + used, n);
            used += n;
            size -= n;
        }
        return true;
    }
    bool Take(void* out, size_t size) {
        u8* to = static_cast<u8*>(out);
        return Take(size, [&](const u8* p, size_t n) { std::memcpy(to, p, n), to += n; });
    }
    u64 Position() const { return begin + used; }
    /// The hash of the last page of a file that ends here. More can follow in that page, which is still in the chunk.
    u32 LastHash() const {
        const u64 end = Position();
        const size_t part = size_t(end % StoredPages::kPage);
        return part ? StoredPages::Hash(end / StoredPages::kPage, chunk.data() + used - part, part) : hashes[size_t(end / StoredPages::kPage) - 1];
    }
    std::vector<u32> hashes;  // of the pages read so far

private:
    bool Fill() {
        begin += have;
        const bool ended = have % StoredPages::kPage;
        have = used = 0;
        DWORD got = 0;
        if (ended || stop.load(std::memory_order_relaxed) || !ReadFile(file, chunk.data(), DWORD(chunk.size()), &got, nullptr)) return false;
        have = got;
        for (size_t at = 0; at < have; at += StoredPages::kPage)
            hashes.push_back(StoredPages::Hash((begin + at) / StoredPages::kPage, chunk.data() + at, std::min<size_t>(StoredPages::kPage, have - at)));
        return have != 0;
    }
    const HANDLE file;
    const std::atomic<bool>& stop;
    std::vector<u8> chunk;
    size_t have = 0, used = 0;  // of the chunk
    u64 begin = 0;              // where in the file it is
};

/// HashChunk over pieces of any size.
struct PieceHash {
    u64 hash;
    std::array<u8, 8> rest{};
    size_t held = 0;
    void Add(const u8* p, size_t n) {
        if (held) {
            const size_t more = std::min(rest.size() - held, n);
            std::memcpy(rest.data() + held, p, more);
            held += more, p += more, n -= more;
            if (held < rest.size()) return;
            hash = HashChunk(rest.data(), rest.size(), hash);
        }
        held = n % rest.size();
        hash = HashChunk(p, n - held, hash);
        std::memcpy(rest.data(), p + n - held, held);
    }
    u64 End() const { return HashChunk(rest.data(), held, hash); }
};

/// `count` records of a file from `offset` on, to `use` in batches.
template<typename T, typename F>
bool ReadRecords(HANDLE file, u64 offset, u64 count, const std::atomic<bool>& stop, const F& use) {
    std::vector<T> batch(size_t(std::min<u64>(count, (size_t(1) << 20) / sizeof(T))));
    LARGE_INTEGER at;
    at.QuadPart = LONGLONG(offset);
    if (!SetFilePointerEx(file, at, nullptr, FILE_BEGIN)) return false;
    while (count) {
        const DWORD bytes = DWORD(std::min<u64>(count, batch.size()) * sizeof(T));
        DWORD got = 0;
        if (stop.load(std::memory_order_relaxed) || !ReadFile(file, batch.data(), bytes, &got, nullptr) || got != bytes) return false;
        for (size_t i = 0; i < bytes / sizeof(T); ++i) use(batch[i]);
        count -= bytes / sizeof(T);
    }
    return true;
}

/// Puts a complete file in the place of `to`, which others can have mapped: they keep what they have.
bool RenameOver(HANDLE file, const std::filesystem::path& from, const std::filesystem::path& to) {
    const std::wstring name = std::filesystem::absolute(to).wstring();
    std::vector<u8> buffer(sizeof(FILE_RENAME_INFO) + name.size() * sizeof(wchar_t));
    auto* const info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->FileNameLength = DWORD(name.size() * sizeof(wchar_t));
    std::memcpy(info->FileName, name.c_str(), info->FileNameLength + sizeof(wchar_t));
    if (SetFileInformationByHandle(file, FileRenameInfoEx, info, DWORD(buffer.size()))) return true;
    // A file system without it (FAT, a network drive).
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
}

}  // namespace

// In the background, by the process that writes the file. It only reads the
// file, on its own, so that nothing here depends on what was loaded.
bool Generation::Index(const std::filesystem::path& path, u64 identity, const std::atomic<bool>& stop) {
    // Save can cut and append.
    std::lock_guard saving{save_mutex};
    if (save_failed || index_failed || saved_blocks < shared_code_index_from) return false;
    // Nearly every launch adds some hundred or thousand blocks. They do not
    // make an index wrong: Load reads what comes after it. Only when that is
    // some ten milliseconds of reading, do all of it again, or when a page was
    // found damaged: that index is gone.
    const bool replaced = emitter.stored_pages.Damaged() && !index_rewritten;
    if (index_covers && !replaced && saved_blocks - index_covers < std::max(shared_code_index_from / 2, index_covers / 32)) return false;
    const auto started = std::chrono::steady_clock::now();
    const u64 layout = Layout();
    index_failed = true;
    SCOPE_EXIT { if (stop) index_failed = false; };

    constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    // Writing is only for FlushFileBuffers.
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, share, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    SCOPE_EXIT { CloseHandle(file); };
    alignas(8) FILE_IO_PRIORITY_HINT_INFO priority{IoPriorityHintLow};
    SetFileInformationByHandle(file, FileIoPriorityHintInfo, &priority, sizeof priority);
    // The index must never be on the disk before what it describes.
    LARGE_INTEGER size;
    if (!FlushFileBuffers(file) || !GetFileSizeEx(file, &size)) return false;
    const u64 end = u64(size.QuadPart);

    PageReader in(file, stop);
    FileHeader header;
    if (!in.Take(&header, sizeof header) || header.magic != kFileMagic || header.identity != identity || header.layout != layout) return false;
    // The same segments as Load takes.
    IndexHeader index{kIndexMagic, 0, identity, layout, 0, 0, 0, 0, 0, 0, 0};
    std::vector<SegmentHeader> segments;
    std::vector<u64> payloads;  // where each begins
    u32 last_hash = 0;
    u64 next_code = prelude_end, next_cold = prelude_cold, next_constant = prelude_constants, next_call = prelude_calls;
    for (SegmentHeader s; in.Position() + sizeof s <= end && in.Take(&s, sizeof s);) {
        const u64 payload = in.Position();
        if (s.magic != kSegmentMagic || !s.Fits(end - payload) || s.code_offset != next_code || s.cold_offset != next_cold ||
            s.constant_first != next_constant || s.call_first != next_call || index.blocks + s.blocks > shared_code_load_limit) break;
        PieceHash sum{s.ChecksumSeed()};
        if (!in.Take(s.Payload(), [&](const u8* p, size_t n) { sum.Add(p, n); }) || sum.End() != s.checksum) break;
        segments.push_back(s);
        payloads.push_back(payload);
        last_hash = in.LastHash();
        index.file_bytes = in.Position();
        index.blocks += s.blocks;
        index.links += s.links;
        next_code += s.code_size, next_cold += s.cold_size, next_constant += s.constants, next_call += s.calls;
    }
    if (stop || !index.blocks || index.blocks >= LocationTable::kNumber) return false;
    index.segments = segments.size();
    index.slots = LocationTable::Slots(index.blocks);

    // Records from here on. They have just been compared, and are still in memory.
    constexpr u64 kNoLocation = ~u64(0);
    std::vector<u64> locations;
    locations.reserve(size_t(index.blocks));
    std::vector<u32> group_cold, groups;
    std::vector<u64> kept;
    u32 link = 0;
    for (size_t i = 0; i < segments.size(); ++i) {
        const SegmentHeader& s = segments[i];
        const u64 constants = payloads[i] + s.code_size + s.cold_size, blocks = constants + s.constants * 16 + s.origins * 8;
        const u64 links = blocks + s.blocks * sizeof(A64EmitX64::BlockRecord) + s.accesses * sizeof(A64EmitX64::AccessRecord);
        if (!ReadRecords<u64>(file, constants, s.constants * 2 + s.origins, stop, [&](u64 word) { kept.push_back(word); })) return false;
        if (!ReadRecords<A64EmitX64::BlockRecord>(file, blocks, s.blocks, stop, [&](const auto& block) {
                if (locations.size() % kLinkGroup == 0) group_cold.push_back(block.cold_code);
                index.live += !block.retired;
                locations.push_back(!block.retired && block.guest_hash ? block.location : kNoLocation);
            })) return false;
        // Stubs come in the order of the cold code (EmitLinkStubs).
        if (!ReadRecords<A64EmitX64::LinkSite>(file, links, s.links, stop, [&](const auto& site) {
                while (groups.size() < group_cold.size() && group_cold[groups.size()] <= site.stub) groups.push_back(link);
                ++link;
            })) return false;
    }
    groups.resize(group_cold.size(), link);
    std::vector<u32> slots(size_t(index.slots));
    const auto location_of = [&](u32 number) { return locations[number]; };
    for (size_t i = 0; i < locations.size(); ++i) {
        if (i % 65536 == 0 && stop) return false;
        if (locations[i] != kNoLocation) LocationTable::Insert(slots.data(), index.slots, locations[i], u32(i), location_of);
    }

    index.kept = kept.size();
    std::vector<u8> head(size_t(index.Table()));
    u8* p = head.data() + sizeof index;
    const auto put = [&p](const auto& values) {
        const size_t bytes = values.size() * sizeof(values[0]);
        std::memcpy(p, values.data(), bytes);
        p += bytes;
    };
    in.hashes.resize(size_t(index.Pages()));
    in.hashes.back() = last_hash;
    put(segments), put(kept), put(in.hashes), put(groups);
    ASSERT(p == head.data() + index.Head());
    index.checksum = index.Checksum(head.data() + sizeof index);
    std::memcpy(head.data(), &index, sizeof index);

    // Whoever looks for it finds the previous one, none, or all of this.
    const auto to = IndexPath(path);
    auto partial = to;
    partial += L".tmp";
    const HANDLE out = CreateFileW(partial.c_str(), GENERIC_WRITE | DELETE, share, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return false;
    bool done = false;
    SCOPE_EXIT {
        CloseHandle(out);
        if (!done) DeleteFileW(partial.c_str());
    };
    SetFileInformationByHandle(out, FileIoPriorityHintInfo, &priority, sizeof priority);
    const auto write = [&](const void* data, size_t bytes) {
        const u8* from = static_cast<const u8*>(data);
        while (bytes) {
            DWORD wrote = 0;
            if (stop || !WriteFile(out, from, DWORD(std::min<size_t>(bytes, size_t(1) << 20)), &wrote, nullptr) || !wrote) return false;
            from += wrote;
            bytes -= wrote;
        }
        return true;
    };
    done = write(head.data(), head.size()) && write(slots.data(), slots.size() * sizeof(u32)) && FlushFileBuffers(out) &&
           RenameOver(out, partial, to);
    if (!done) return false;
    index_failed = false;
    index_rewritten = true;
    index_covers = saved_blocks;
    std::fprintf(stderr, "[translations] index of %llu blocks, %.0f of %.0f MiB, %.0f ms (%s)\n", index.blocks, double(index.Bytes()) / 1048576.0,
                 double(index.file_bytes) / 1048576.0, double(Nanoseconds(started)) / 1e6, path.stem().string().c_str());
    return true;
}

// A direct branch, a host return address, a fault continuation and the Win64
// unwind table all belong to the same allocation. Rotate the entire set.
// Never wait for a guest: a stopped thread might need the caller to wake it.
class SharedCode {
public:
    SharedCode(UserConfig conf, CodePtr (*lookup)(void*), CodePtr (*link)(void*, u32))
            : conf(conf), lookup(lookup), link(link), current(Make(1)), first(current.get()) {}

    ~SharedCode() {
        if (!worker.joinable()) return;
        {
            std::lock_guard lock{mutex};
            stopping = true;
        }
        wake.notify_one();
        worker.join();
    }

    std::shared_ptr<Generation> Current() const {
        std::lock_guard lock{mutex};
        return current;
    }

    void Attach(A64JitState& state) {
        std::lock_guard lock{mutex};
        states.insert(&state);
    }

    void Detach(A64JitState& state) {
        std::lock_guard lock{mutex};
        states.erase(&state);
    }

    void Invalidate(u64 start, u64 length) {
        if (!length) return;
        // Until the first rotation, IC IVAU needs only the emission lock.
        // This mutex outlives the arena. Request clears first under that
        // same lock before anyone can publish a successor.
        {
            std::lock_guard lock{initial_mutex};
            if (first) return first->InvalidateLocked(start, length);
        }
        // Snapshot before taking any emission lock. A generation published
        // after this snapshot was empty and cannot contain pre-write code.
        const auto active = Current();
        active->Invalidate(start, length);
        if (active->number == 1) return;
        // Borrow under a separate lock. Overlapping invalidations must not
        // keep handing each other references to an otherwise unused arena.
        std::lock_guard lock{retired_mutex};
        for (const auto& old : retired)
            if (old->number < active->number) old->Invalidate(start, length);
    }

    // Only the first generation starts the worker. A racing request made
    // before its first wait is remembered by the predicate.
    // Called under the requesting generation's emission lock. Never
    // block on retired_mutex here: an invalidator takes those in reverse.
    void Request(bool prepare, u64 number) {
        if (prepare) {
            worker = std::thread([this] { Collect(); });
            return;
        }
        if (number == 1) first = nullptr;
        // Publish a ready spare now. A busy invalidator or a slow arena
        // allocation must not block this thread: leave those to Collect.
        std::unique_lock older{retired_mutex, std::try_to_lock};
        std::unique_lock lock{mutex};
        if (older && spare) Publish(older, lock);
        else pending = true;
        wake.notify_one();
    }

    void WaitForNext(const Generation* old) {
        const auto start = std::chrono::steady_clock::now();
        std::unique_lock lock{mutex};
        if (current.get() == old) {
            published.wait(lock, [&] { return current.get() != old; });
            lock.unlock();
            if (trace)
                std::fprintf(stderr, "[jit-gc] generation=%llu thread=%lu wait_ns=%llu\n",
                             old->number, GetCurrentThreadId(),
                             u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - start).count()));
        }
    }

    const UserConfig conf;

private:
    std::shared_ptr<Generation> Make(u64 number) {
        return std::make_shared<Generation>(*this, number, initial_mutex, conf, lookup, link);
    }

    void Publish(std::unique_lock<std::mutex>& older, std::unique_lock<std::mutex>& lock) {
        const auto start = std::chrono::steady_clock::now();
        retired.push_back(std::move(current));
        current = std::move(spare);
        for (auto* state : states)
            state->Halt(u32(HaltReason::CacheInvalidation));
        const u64 number = current->number;
        const size_t retained = retired.size();
        lock.unlock();
        older.unlock();
        published.notify_all();
        if (trace) {
            const auto elapsed = std::chrono::steady_clock::now() - start;
            std::fprintf(stderr, "[jit-gc] generation=%llu retained=%zu publish_ns=%lld\n",
                         number, retained, std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
        }
    }

    void Collect() {
        for (;;) {
            std::unique_lock lock{mutex};
            if (!spare && !stopping) {
                const u64 number = current->number + 1;
                lock.unlock();
                auto next = Make(number);
                lock.lock();
                spare = std::move(next);
            }
            // Only this worker removes entries, publication takes both locks.
            // No exit-side notification is required on guest threads.
            const auto ready = [&] { return pending || stopping || !spare; };
            if (retired.empty()) wake.wait(lock, ready);
            else wake.wait_for(lock, std::chrono::milliseconds(20), ready);
            if (stopping) return;
            const bool publish = pending;
            pending = false;
            lock.unlock();

            if (publish) {
                std::unique_lock older{retired_mutex};
                lock.lock();
                Publish(older, lock);
            }

            // Current cannot give out new references to retired generations.
            // Drop the last reference outside both locks: RtlDeleteFunctionTable,
            // unmapping files and freeing large directories can take time.
            std::unique_lock older{retired_mutex};
            for (size_t i = 0; i < retired.size();) {
                if (retired[i].use_count() != 1) {
                    ++i;
                    continue;
                }
                auto old = std::move(retired[i]);
                retired.erase(retired.begin() + i);
                older.unlock();
                old.reset();
                older.lock();
            }
        }
    }

    CodePtr (*lookup)(void*);
    CodePtr (*link)(void*, u32);
    const bool trace = std::getenv("IPA_TRACE_JIT_GC") != nullptr;
    mutable std::mutex mutex;
    // Keep the contended emission lock off the publication lock's line.
    alignas(64) std::mutex initial_mutex;
    std::shared_ptr<Generation> current, spare;
    Generation* first;
    std::mutex retired_mutex;
    std::vector<std::shared_ptr<Generation>> retired;
    std::set<A64JitState*> states;
    std::thread worker;
    std::condition_variable wake, published;
    bool pending = false, stopping = false;
};

void Generation::RequestNext(bool prepare) { owner.Request(prepare, number); }
void Generation::WaitForNext() { owner.WaitForNext(this); }

bool Generation::CompareDemand() const {
    if (loaded || !translated || requested) return false;
    // Identical order gives the same rel32s, pool offsets, host call
    // indices and shared stub tails. Get is the runtime miss path.
    auto cache = CreateSharedCode(conf);
    auto reference = cache->Current();
    A64JitState state{};
    for (size_t i = 0; i < emitter.blocks.size(); ++i) {
        const auto block = emitter.blocks[i];
        reference->Get(block.location, conf.callbacks, state);
        if (state.halt_reason || reference->emitter.blocks.empty()) return false;
        const auto& other = reference->emitter.blocks.back();
        if (block.code != other.code || block.code_bytes != other.code_bytes ||
            block.cold_code != other.cold_code || block.cold_bytes != other.cold_bytes ||
            block.guest_hash != other.guest_hash || block.guest_start_delta != other.guest_start_delta ||
            std::memcmp(Base() + block.code, reference->Base() + block.code, block.code_bytes) ||
            std::memcmp(Base() + block.cold_code, reference->Base() + block.cold_code, block.cold_bytes)) {
            std::fprintf(stderr, "[install] demand mismatch at %#llx\n", (unsigned long long)block.location);
            return false;
        }
    }
    return true;
}

struct Jit::Impl final {
public:
    Impl(Jit*, UserConfig conf)
            : conf(conf)
            , shared(conf.shared_code ? conf.shared_code : CreateSharedCode(conf)) {
        ASSERT_MSG(!shared->conf.enable_cycle_counting || !conf.shared_code, "shared code cannot count cycles");
        jit_state.jit = this;
        jit_state.callbacks = conf.callbacks;
        jit_state.tpidr = conf.tpidr_el0;
        jit_state.tpidrro = conf.tpidrro_el0;
        jit_state.fastmem_base = conf.fastmem_pointer.value_or(0);
        jit_state.UseTargets();
        if (conf.global_monitor) {
            jit_state.exclusive_versions = GetExclusiveMonitorVersions(conf.global_monitor);
            jit_state.monitor_lock = const_cast<int*>(GetExclusiveMonitorLockPointer(conf.global_monitor));
            jit_state.monitor_addresses = GetExclusiveMonitorAddressPointer(conf.global_monitor, 0);
            jit_state.monitor_address = GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id);
            conf.global_monitor->Activate(conf.processor_id);
            jit_state.monitor_active = GetExclusiveMonitorActivePointer(conf.global_monitor);
            jit_state.monitor_value = GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id);
        }
        jit_state.user_config = &this->conf;
        shared->Attach(jit_state);
    }

    ~Impl() {
        shared->Detach(jit_state);
        if (shared->Current()->emitter.trace_dispatch && (jit_state.pushes || jit_state.indirect || jit_state.returns)) {
            jit_state.last_dispatch_us = 0;
            A64JitState::ReportDispatch(&jit_state);
        }
        jit_state.FreeTargets();
    }

    HaltReason Run() {
        ASSERT(!running);
        // Pin before lookup through the entire RunCode frame, including host
        // callbacks, faults and the guest's CALL continuations below R12.
        // The epilogue restores RSP from R12, discarding all those returns.
        running = shared->Current();
        SCOPE_EXIT { this->running.reset(); };
        if (number != running->number) {
            // Any FPCR mode can still cache raw pointers to the old generation.
            // Compare serials, not base addresses: Windows may reuse an arena.
            if (number) {
                jit_state.FreeTargets();
                jit_state.UseTargets();
            }
            running->UseDispatchTable(jit_state);
            number = running->number;
        }
        return running->block_of_code.RunCode(&jit_state, GetCurrentBlock());
    }

    HaltReason Step() {
        ASSERT_FALSE("single stepping is not used by ipa-runner");
    }

    void ClearCache() {
        shared->Invalidate(0, ~u64(0) >> 1);
    }

    void InvalidateCacheRange(u64 start_address, size_t length) {
        shared->Invalidate(start_address, length);
    }

    void Reset() {
        ASSERT(!running);
        const A64JitState fresh{};
        SetRegisters({});
        jit_state.sp = jit_state.pc = 0;
        jit_state.cpsr_nzcv = 0;
        jit_state.vec = fresh.vec;
        jit_state.guest_MXCSR = fresh.guest_MXCSR;
        jit_state.asimd_MXCSR = fresh.asimd_MXCSR;
        Atomic::And(&jit_state.halt_reason, 0);
        jit_state.exclusive_state = 0;
        jit_state.rsb_ptr = 0;
        jit_state.ResetRSB();
        jit_state.fpsr_exc = jit_state.fpsr_qc = 0;
        jit_state.SetFpcr(0);
    }

    void HaltExecution(HaltReason hr) {
        jit_state.Halt(static_cast<u32>(hr));
    }

    void ClearHalt(HaltReason hr) {
        Atomic::And(&jit_state.halt_reason, ~static_cast<u32>(hr));
    }

    u64 GetSP() const { return jit_state.sp; }
    void SetSP(u64 value) { jit_state.sp = value; }
    u64 GetPC() const { return jit_state.pc; }
    void SetPC(u64 value) { jit_state.pc = value; }

    u64 GetRegister(size_t index) const {
        if (index == 31)
            return GetSP();
        return index < A64JitState::kHigh ? jit_state.low[index] : jit_state.high.at(index - A64JitState::kHigh);
    }

    void SetRegister(size_t index, u64 value) {
        if (index == 31)
            return SetSP(value);
        (index < A64JitState::kHigh ? jit_state.low[index] : jit_state.high.at(index - A64JitState::kHigh)) = value;
    }

    std::array<u64, 31> GetRegisters() const {
        std::array<u64, 31> value;
        std::copy(jit_state.low.begin(), jit_state.low.end(), value.begin());
        std::copy(jit_state.high.begin(), jit_state.high.end(), value.begin() + A64JitState::kHigh);
        return value;
    }
    void SetRegisters(const std::array<u64, 31>& value) {
        std::copy_n(value.begin(), A64JitState::kHigh, jit_state.low.begin());
        std::copy(value.begin() + A64JitState::kHigh, value.end(), jit_state.high.begin());
    }

    Vector GetVector(size_t index) const {
        return {jit_state.vec.at(index * 2), jit_state.vec.at(index * 2 + 1)};
    }

    void SetVector(size_t index, Vector value) {
        jit_state.vec.at(index * 2) = value[0];
        jit_state.vec.at(index * 2 + 1) = value[1];
    }

    std::array<Vector, 32> GetVectors() const {
        std::array<Vector, 32> ret;
        static_assert(sizeof(ret) == sizeof(jit_state.vec));
        std::memcpy(ret.data(), jit_state.vec.data(), sizeof(jit_state.vec));
        return ret;
    }

    void SetVectors(const std::array<Vector, 32>& value) {
        static_assert(sizeof(value) == sizeof(jit_state.vec));
        std::memcpy(jit_state.vec.data(), value.data(), sizeof(jit_state.vec));
    }

    u32 GetFpcr() const { return jit_state.GetFpcr(); }
    void SetFpcr(u32 value) { jit_state.SetFpcr(value); }
    u32 GetFpsr() const { return jit_state.GetFpsr(); }
    void SetFpsr(u32 value) { jit_state.SetFpsr(value); }
    u32 GetPstate() const { return jit_state.GetPstate(); }
    void SetPstate(u32 value) { jit_state.SetPstate(value); }
    void ClearExclusiveState() { jit_state.exclusive_state = 0; }
    bool IsExecuting() const { return bool(running); }

    void DumpDisassembly() const {
        const auto generation = shared->Current();
        std::lock_guard lock{generation->mutex};
        const size_t size = reinterpret_cast<const char*>(generation->block_of_code.getCurr()) - reinterpret_cast<const char*>(generation->block_of_code.GetCodeBegin());
        Common::DumpDisassembledX64(generation->block_of_code.GetCodeBegin(), size);
    }

    std::vector<std::string> Disassemble() const {
        const auto generation = shared->Current();
        std::lock_guard lock{generation->mutex};
        const size_t size = reinterpret_cast<const char*>(generation->block_of_code.getCurr()) - reinterpret_cast<const char*>(generation->block_of_code.GetCodeBegin());
        return Common::DisassembleX64(generation->block_of_code.GetCodeBegin(), size);
    }

    static CodePtr GetCurrentBlockThunk(void* thisptr) {
        return static_cast<Jit::Impl*>(thisptr)->GetCurrentBlock();
    }

    /// A direct branch was taken whose destination is not linked yet.
    static CodePtr LinkThunk(void* thisptr, u32 link_site) {
        auto* this_ = static_cast<Jit::Impl*>(thisptr);
        const CodePtr target = this_->running->Link(link_site, this_->conf.callbacks, this_->jit_state);
        if (Atomic::Load(&this_->jit_state.halt_reason)) return this_->running->block_of_code.GetForceReturnFromRunCodeAddress();
        return target;
    }

private:
    /// Where the dispatcher and a missed indirect branch get their block: the thread remembers it
    /// (A64JitState::targets) unless it is one that every execution translates again.
    CodePtr GetCurrentBlock() {
        bool kept = false;
        const CodePtr code = running->Get(jit_state.GetUniqueHash(), conf.callbacks, jit_state, &kept);
        if (kept) jit_state.RememberTarget(jit_state.pc, code);
        return code;
    }

    u64 number = 0;
    std::shared_ptr<Generation> running;

    const UserConfig conf;
    std::shared_ptr<SharedCode> shared;
    A64JitState jit_state;
};

std::shared_ptr<SharedCode> CreateSharedCode(const UserConfig& conf) {
    auto config = conf;
    // Stress tests use a separate host cache: Layout includes this size.
    if (const char* value = std::getenv("IPA_JIT_CACHE_MB")) {
        const size_t mb = std::strtoul(value, nullptr, 10);
        if (mb >= 10 && mb < conf.code_cache_size / (1 << 20)) config.code_cache_size = mb << 20;
    }
    return std::make_shared<SharedCode>(config, &Jit::GetCurrentBlockEntry, &Jit::LinkEntry);
}

const void* Jit::GetCurrentBlockEntry(void* impl) { return Impl::GetCurrentBlockThunk(impl); }
const void* Jit::LinkEntry(void* impl, std::uint32_t site) { return Impl::LinkThunk(impl, site); }

void InvalidateSharedCode(SharedCode& code, u64 start, u64 length) { code.Invalidate(start, length); }
SharedCodeStatistics GetSharedCodeStatistics(const SharedCode& code) { return code.Current()->Statistics(); }
bool LoadSharedCode(SharedCode& code, const std::filesystem::path& file, u64 identity, bool will_save) {
    const auto generation = code.Current();
    return generation->number == 1 && generation->Load(file, identity, will_save);
}
PreparedCode PrepareStoredCode(SharedCode& code, const std::vector<u64>& locations, UserCallbacks& callbacks, const std::atomic<bool>& stop) {
    // Keep mapped records and both ends of PatchLink in this generation
    // even if a rollover happens during an unlocked guest memory read.
    const auto generation = code.Current();
    // Stop draining the timeline when its backing file is no longer active.
    if (generation->number != 1) return {.limited = true};
    return generation->Prepare(locations, &callbacks, stop);
}
bool SaveSharedCode(SharedCode& code, const std::filesystem::path& file, u64 identity, bool finish_install) {
    // Only the initial generation can extend this file's offset space.
    const auto generation = code.Current();
    return generation->number == 1 && generation->Save(file, identity, finish_install);
}
bool IndexSharedCode(SharedCode& code, const std::filesystem::path& file, u64 identity, const std::atomic<bool>& stop) {
    const auto generation = code.Current();
    return generation->number == 1 && generation->Index(file, identity, stop);
}
void TrackSharedCodeDemand(SharedCode& code, size_t limit) { code.Current()->TrackDemand(limit); }
std::vector<DemandLocation> SharedCodeDemand(SharedCode& code) { return code.Current()->Demanded(); }
std::vector<u64> UsedSharedCodeLocations(SharedCode& code, u64 low, u64 high) { return code.Current()->UsedLocations(low, high); }
bool PrecompileSharedCode(SharedCode& code, u64 location, UserCallbacks& callbacks) { return code.Current()->Precompile(location, &callbacks); }
// Pin once per install walk. A reference protects storage only: both
// the loaded-hit and new-emission paths check requested under mutex.
ImageInstaller::ImageInstaller(SharedCode& code) : generation(code.Current()) {}

bool ImageInstaller::Precompile(u64 location, UserCallbacks& callbacks, std::vector<u64>& targets) {
    return generation->number == 1 && generation->Install(location, &callbacks, targets, site);
}

bool PrecompileImageBlock(SharedCode& code, u64 location, UserCallbacks& callbacks, std::vector<u64>& targets) {
    return ImageInstaller{code}.Precompile(location, callbacks, targets);
}
bool CompareDemandCode(SharedCode& code) {
    const auto generation = code.Current();
    return generation->number == 1 && generation->CompareDemand();
}
size_t RecompilePrevious(SharedCode& code, const std::filesystem::path& path, UserCallbacks& callbacks, const std::atomic<bool>& stop) {
    return code.Current()->Recompile(path, &callbacks, stop);
}

Jit::Jit(UserConfig conf)
        : impl(std::make_unique<Jit::Impl>(this, conf)) {}

Jit::~Jit() = default;

HaltReason Jit::Run() { return impl->Run(); }
HaltReason Jit::Step() { return impl->Step(); }
void Jit::ClearCache() { impl->ClearCache(); }
void Jit::InvalidateCacheRange(u64 start_address, size_t length) { impl->InvalidateCacheRange(start_address, length); }
void Jit::Reset() { impl->Reset(); }
void Jit::HaltExecution(HaltReason hr) { impl->HaltExecution(hr); }
void Jit::ClearHalt(HaltReason hr) { impl->ClearHalt(hr); }
u64 Jit::GetSP() const { return impl->GetSP(); }
void Jit::SetSP(u64 value) { impl->SetSP(value); }
u64 Jit::GetPC() const { return impl->GetPC(); }
void Jit::SetPC(u64 value) { impl->SetPC(value); }
u64 Jit::GetRegister(size_t index) const { return impl->GetRegister(index); }
void Jit::SetRegister(size_t index, u64 value) { impl->SetRegister(index, value); }
std::array<u64, 31> Jit::GetRegisters() const { return impl->GetRegisters(); }
void Jit::SetRegisters(const std::array<u64, 31>& value) { impl->SetRegisters(value); }
Vector Jit::GetVector(size_t index) const { return impl->GetVector(index); }
void Jit::SetVector(size_t index, Vector value) { impl->SetVector(index, value); }
std::array<Vector, 32> Jit::GetVectors() const { return impl->GetVectors(); }
void Jit::SetVectors(const std::array<Vector, 32>& value) { impl->SetVectors(value); }
u32 Jit::GetFpcr() const { return impl->GetFpcr(); }
void Jit::SetFpcr(u32 value) { impl->SetFpcr(value); }
u32 Jit::GetFpsr() const { return impl->GetFpsr(); }
void Jit::SetFpsr(u32 value) { impl->SetFpsr(value); }
u32 Jit::GetPstate() const { return impl->GetPstate(); }
void Jit::SetPstate(u32 value) { impl->SetPstate(value); }
void Jit::ClearExclusiveState() { impl->ClearExclusiveState(); }
bool Jit::IsExecuting() const { return impl->IsExecuting(); }
void Jit::DumpDisassembly() const { return impl->DumpDisassembly(); }
std::vector<std::string> Jit::Disassemble() const { return impl->Disassemble(); }

}  // namespace Dynarmic::A64
