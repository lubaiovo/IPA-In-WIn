#include "metallib.h"
#include <algorithm>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace ipa {
// Little-endian header: "MTLB", versions, then from byte 16 the file size and
// (offset, size) pairs of the function list, public metadata, private metadata
// and bitcode. Each function entry is a length and tagged fields up to "ENDT".
std::vector<MetalLibraryFunction> read_metal_library(std::span<const uint8_t> file) {
    const auto source = [file](uint64_t offset, std::span<uint8_t> out) {
        if (offset > file.size() || out.size() > file.size() - offset) return false;
        std::memcpy(out.data(), file.data() + offset, out.size());
        return true;
    };
    auto functions = read_metal_library(file.size(), source);
    for (auto& f : functions) f.size = metal_function_size(f, source);
    return functions;
}

uint64_t metal_function_size(const MetalLibraryFunction& f, const MetalLibraryReader& source) {
    if (f.size) return f.size;
    // Bitcode wrapper: magic, version, offset and size of the module, CPU type.
    uint32_t wrapper[4];
    if (f.limit - f.offset < sizeof wrapper || !source(f.offset, {reinterpret_cast<uint8_t*>(wrapper), sizeof wrapper}) ||
        wrapper[0] != 0x0b17c0de) throw std::runtime_error("Metal library bitcode wrapper");
    const uint64_t size = uint64_t(wrapper[2]) + wrapper[3];
    if (size > f.limit - f.offset) throw std::runtime_error("Metal library bitcode range");
    return size;
}

namespace {
uint32_t big32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t big64(const uint8_t* p) { return uint64_t(big32(p)) << 32 | big32(p + 4); }
// mach-o/fat.h: a universal metallib (QuartzCore's default.metallib) holds
// one portable AIR slice, CPU_TYPE_AIR64 = 0x01000017, beside GPU binaries
// for Apple GPU families (0x01000013). The virtual GPU translates AIR, so the
// AIR slice is the library; Metal would pick its own GPU's binary instead.
constexpr uint32_t kAir64 = 0x01000017;
}

std::vector<MetalLibraryFunction> read_metal_library(uint64_t length, const MetalLibraryReader& source) {
    const auto fail = [](const char* what) { throw std::runtime_error(std::string("Metal library ") + what); };
    uint8_t magic[8];
    if (length >= 8 && source(0, magic) && (big32(magic) == 0xcafebabe || big32(magic) == 0xcafebabf)) {
        const bool fat64 = big32(magic) == 0xcafebabf;
        const uint32_t count = big32(magic + 4), entry = fat64 ? 32 : 20;
        if (!count || count > 64 || 8 + uint64_t(count) * entry > length) fail("universal header");
        std::vector<uint8_t> table(size_t(count) * entry);
        if (!source(8, table)) fail("read failed");
        std::optional<std::pair<uint64_t, uint64_t>> air;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* e = table.data() + size_t(i) * entry;
            if (big32(e) != kAir64) continue;
            if (air) fail("has more than one AIR slice");
            const uint64_t offset = fat64 ? big64(e + 8) : big32(e + 8);
            const uint64_t size = fat64 ? big64(e + 16) : big32(e + 12);
            if (offset > length || size > length - offset) fail("universal slice range");
            air.emplace(offset, size);
        }
        if (!air) fail("universal file has no AIR slice");
        const auto [base, size] = *air;
        auto functions = read_metal_library(size, [&](uint64_t offset, std::span<uint8_t> out) {
            return offset <= size && out.size() <= size - offset && source(base + offset, out);
        });
        for (auto& f : functions) { f.offset += base; f.limit += base; }
        return functions;
    }
    // Tagged field lengths fit in 16 bits. Sequential directory reads share
    // a single block, independently of the size or location of the bitcode.
    std::vector<uint8_t> block(65536);
    uint64_t start = 0;
    size_t used = 0;
    const auto bytes = [&](uint64_t at, size_t n) {
        if (at > length || n > length - at || n > block.size()) fail("is truncated");
        if (at < start || at - start > used || n > used - (at - start)) {
            start = at;
            used = size_t(std::min<uint64_t>(block.size(), length - at));
            if (!source(at, {block.data(), used})) fail("read failed");
        }
        return block.data() + (at - start);
    };
    const auto read = [&]<class T>(uint64_t at, T) {
        T v;
        std::memcpy(&v, bytes(at, sizeof v), sizeof v);
        return v;
    };
    if (length < 88 || std::memcmp(bytes(0, 4), "MTLB", 4)) fail("header");
    const auto list = read(24, uint64_t()), list_size = read(32, uint64_t());
    const auto code = read(72, uint64_t()), code_size = read(80, uint64_t());
    if (read(16, uint64_t()) != length || code > length || code_size > length - code ||
        list > length || length - list < 4 || list_size > length - list - 4) fail("is truncated");
    const auto count = read(list, uint32_t());
    if (count > list_size / 8) fail("function count");
    std::vector<MetalLibraryFunction> functions;
    functions.reserve(count);
    uint64_t at = list + 4;
    for (uint32_t i = 0; i < count; ++i) {
        const auto end = at + read(at, uint32_t());
        if (end < at + 4 || end > list + 4 + list_size) fail("function entry");
        MetalLibraryFunction f;
        uint64_t offset = 0;
        bool located = false, typed = false, hashed = false;
        for (uint64_t field = at + 4; field + 4 <= end;) {
            char tag[4];
            const auto raw = read(field, uint32_t());
            std::memcpy(tag, &raw, 4);
            if (!std::memcmp(tag, "ENDT", 4)) break;
            const auto size = read(field + 4, uint16_t());
            const auto data = field + 6;
            if (data + size > end) fail("function entry");
            if (!std::memcmp(tag, "NAME", 4)) {
                f.name.assign(reinterpret_cast<const char*>(bytes(data, size)), size);
                while (!f.name.empty() && !f.name.back()) f.name.pop_back();
            } else if (!std::memcmp(tag, "TYPE", 4) && size) {
                // 21D61 Metal getFunctionAtOffset (0x1879b4568, table
                // 0x187b24e78). Code 3 is excluded by mask 0x1f7.
                static constexpr uint8_t types[] = {1, 2, 3, 0, 5, 4, 6, 7, 8};
                const auto code_type = *bytes(data, 1);
                if (code_type >= sizeof types || !types[code_type]) fail("function type");
                f.type = types[code_type];
                typed = true;
            } else if (!std::memcmp(tag, "HASH", 4) && size == 32) {
                std::memcpy(f.hash, bytes(data, 32), 32);
                hashed = true;
            } else if (!std::memcmp(tag, "OFFT", 4) && size == 24) {
                offset = read(data + 16, uint64_t());
                located = true;
            } else if (!std::memcmp(tag, "MDSZ", 4) && size == 8) f.size = read(data, uint64_t());
            field = data + size;
        }
        if (f.name.empty() || !located || !typed || !hashed || offset >= code_size) fail("function entry");
        f.offset = code + offset;
        f.limit = code + code_size;
        if (f.size > f.limit - f.offset) fail("bitcode range");
        functions.push_back(std::move(f));
        at = end;
    }
    return functions;
}
} // namespace ipa
