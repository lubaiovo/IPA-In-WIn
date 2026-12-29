// AIR (Apple's LLVM based shader IR) to DXIL (Microsoft's). Both describe the
// same SSA control flow graph. Vectors become scalars, air.* intrinsics become
// dx.op.* operations and pointers become a resource plus a byte offset.
// DXIL rules: microsoft/DirectXShaderCompiler docs/DXIL.rst.
#include "air_to_dxil.h"
#include "../guest/shim/metal_bridge.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace ipa::air {
namespace {
[[noreturn]] void unsupported(const std::string& what) { throw std::runtime_error("AIR " + what + " is not supported"); }

// Scalar codes: b i1, c i8 (kept in an i32, upper bits zero), s i16, i i32,
// l i64 (address-only arithmetic can stay i32), h half, f float. An integer of
// another width below 32 bits (LLVM narrows the value of a switch to i3, i31 and
// so on) is 0x80 | bits, and kept as c is. narrow() gives the width of those two.
unsigned narrow(char code) { return code == 'c' ? 8 : uint8_t(code) & 0x80 ? uint8_t(code) & 0x7f : 0; }
uint32_t low_bits(unsigned width) { return (1u << width) - 1; }
bool is_float(char code) { return code == 'h' || code == 'f'; }
unsigned scalar_size(char code) {
    switch (code) { case 'b': case 'c': return 1; case 's': case 'h': return 2; case 'l': return 8; default: return 4; }
}
std::string str(int64_t v) { return std::to_string(v); }
bool literal(const std::string& v) { return !v.empty() && v[0] != '%' && v[0] != '@'; }
std::string float_literal(float v) {
    const double wide = v;
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(std::bit_cast<uint64_t>(wide)));
    return text;
}
uint16_t to_half(float f) {
    const auto x = std::bit_cast<uint32_t>(f);
    const uint16_t sign = uint16_t(x >> 16 & 0x8000);
    const int exponent = int(x >> 23 & 255) - 112;
    uint32_t mantissa = x & 0x7fffff;
    if ((x >> 23 & 255) == 255) return uint16_t(sign | 0x7c00 | (mantissa ? 0x200 : 0));
    if (exponent >= 31) return uint16_t(sign | 0x7c00);
    if (exponent <= 0) {
        if (exponent < -10) return sign;
        mantissa |= 0x800000;
        const unsigned shift = unsigned(14 - exponent);
        uint32_t half = mantissa >> shift;
        const uint32_t rest = mantissa & ((1u << shift) - 1), middle = 1u << (shift - 1);
        if (rest > middle || (rest == middle && (half & 1))) ++half;
        return uint16_t(sign | half);
    }
    uint32_t half = uint32_t(exponent) << 10 | mantissa >> 13;
    const uint32_t rest = mantissa & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (half & 1))) ++half;
    return uint16_t(sign | half);
}
std::string bits_literal(char code, uint64_t bits) {
    char text[24];
    if (const auto width = narrow(code)) return str(int64_t(bits & low_bits(width)));
    switch (code) {
    case 'b': return bits & 1 ? "true" : "false";
    case 's': return str(int16_t(bits));
    case 'h': std::snprintf(text, sizeof text, "0xH%04X", unsigned(bits & 0xffff)); return text;
    case 'f': return float_literal(std::bit_cast<float>(uint32_t(bits)));
    default: return str(int32_t(bits));
    }
}
std::string number(char code, double v) {
    return code == 'h' ? bits_literal('h', to_half(float(v))) : float_literal(float(v));
}

struct Value {
    std::vector<std::string> c; // flattened scalars
    int root = -1;              // pointer: memory object, byte offset = dynamic + offset
    std::string dynamic;
    int64_t offset = 0;
    struct Pointer { int root; std::string dynamic; int64_t offset; };
    std::map<size_t, Pointer> pointers; // pointer leaves inside SSA aggregates
    // A pointer that is one of several textures or samplers, picked at run
    // time (a phi or select): the roots it may take, `dynamic` holding the
    // position of the one taken.
    std::vector<int> choices;
    // The same for a pointer into one of several buffers: `which` holds the
    // position, `dynamic` and `offset` stay the byte offset. A shader that
    // writes `constant float4& c = x ? first : second` compiles to this.
    std::vector<int> buffers = {};
    std::string which = {};
};

struct TextureShape {
    unsigned kind = 0, coordinates = 0, offsets = 0;
    bool array = false, samples = false;
    bool faces = false; // a cube as a 2D array of its faces (writable)
    // DXIL resource kind to D3D_SRV_DIMENSION
    unsigned dimension() const { constexpr unsigned map[] = {0, 2, 4, 6, 8, 9, 3, 5, 7, 10, 1}; return map[kind]; }
};

struct Root {
    enum Kind { Buffer, Texture, Sampler, Array, Control } kind;
    // Buffer, Texture, Sampler
    unsigned slot = 0;
    bool writable = false, comparison = false;
    std::string handle;  // created on first use
    TextureShape shape;
    char component = 'f'; // f, i, u
    std::string name;
    // Array: thread-local, threadgroup or constant memory as an array of one scalar type
    char cell = 0;
    uint64_t cells = 0;
    unsigned space = 0;
    bool constant = false;
    std::vector<uint8_t> image; // constant: contents, read as literals at static offsets
    bool integer_sampler = false, float_sampler = false; // Sampler: what the textures it samples hold
    bool null_texture = false;  // Texture: air.get_null_texture_*, no resource
    bool ordered = false;       // Texture: a rasterizer ordered view (colour attachment)
    std::string sampler_state;  // Sampler: constexpr sampler, s register in space 2
    bool pixel = false;         // Sampler: constexpr sampler with coord::pixel
    // A member of the argument buffer bound at buffer index group: its
    // handle is the 8 bytes at group_offset of that buffer. -1 otherwise.
    int group = -1;
    unsigned group_offset = 0;
    // Texture, Sampler: an array bound directly (array<T, N> [[texture(n)]]),
    // one DXIL range of `range` registers from `slot`. Its handles are made
    // where an element is used (element_handle).
    unsigned range = 1;
    int range_id = -1; // position in its resource list, known once used
    // A writable texture at mipmap level k: one UAV per level, register k of
    // space 16 + the Metal texture index `mip_of` (see mip_level).
    int mip_of = -1;
    std::string buffer_bias; // byte offset decoded from the root constants
    bool write_only = false; // no reads that could observe unquantized staged writes
};

// AIR constexpr sampler state: a 64-bit constant in address space 2 that
// !air.sampler_states lists. The layout is not published. It was read from
// iOS 17.3.1 QuartzCore default.metallib against the Metal Shading Language
// defaults (a default `constexpr sampler s;` is 0x807bff0000080049), and
// field by field from states that 21D61 MTLCompiler.framework compiles from
// source (samples/native/metal_frontend_probe.m):
//   bits 0-2, 3-5, 6-8  s, t, r address: 0 clamp_to_zero, 1 clamp_to_edge,
//                       2 repeat, 3 mirrored_repeat
//   bits 9-10, 11-12    mag, min filter: 0 nearest, 1 linear
//   bits 13-14          mip filter: 0 none, 1 nearest, 2 linear
//   bit 15              coord: 0 normalized, 1 pixel
//   bits 16-19          compare_func in the order of the specification's
//                       enum (none, less, less_equal, greater, greater_equal,
//                       equal, not_equal, always, never): 8, never, is the
//                       default; 1, less, was seen in a library's shadow sampler
//   bits 20-23          max_anisotropy - 1
//   bits 24-39, 40-55   lod_clamp minimum and maximum as halves (0, 65504)
//   bit 63              set
// Libraries of older language versions (app metallibs, where the state is an
// inttoptr constant instead of a listed global) carry 0x8000000000080000 or
// 0x8000000000000000 there: the fields that later versions added are zero.
// Every such state seen has mip_filter::none.
// Values outside these are not guessed: Translator::constant_sampler marks
// the function unexecutable (a draw or dispatch with it stops). The result is a d3d12_draw.cpp constant_sampler() term
// list; coord::pixel is applied by the shader and reported separately.
std::string constant_sampler_terms(uint64_t state, bool& pixel, bool& comparison) {
    const auto fail = [&]() -> std::string {
        char text[64];
        std::snprintf(text, sizeof text, "AIR constexpr sampler state 0x%016llx", static_cast<unsigned long long>(state));
        unsupported(text);
    };
    const unsigned s = state & 7, t = (state >> 3) & 7, r = (state >> 6) & 7;
    const unsigned mag = (state >> 9) & 3, min = (state >> 11) & 3, mip = (state >> 13) & 3;
    const unsigned compare = (state >> 16) & 15;
    const uint64_t upper = state & ~uint64_t(0xfffff);
    // Older language versions leave the later fields zero (see above): those
    // states are taken with mip_filter::none only, where level 0 is sampled
    // whatever an LOD clamp would say.
    const bool older = upper == 0x8000000000000000ull && (compare == 8 || compare == 0);
    if ((upper >> 56) != 0x80 && !older) return fail();
    if (older && mip) return fail();
    if (!older && (compare == 0 || compare > 8)) return fail();
    if (s > 3 || t > 3 || r > 3 || mag > 1 || min > 1 || mip > 2) return fail();
    const unsigned anisotropy = older ? 1 : unsigned((state >> 20) & 15) + 1;
    const uint16_t lod_min = older ? 0 : uint16_t(state >> 24), lod_max = older ? 0x7bff : uint16_t(state >> 40);
    pixel = (state >> 15) & 1;
    // Metal allows none of these with pixel coordinates.
    if (pixel && (mip || s > 1 || t > 1 || min != mag || anisotropy > 1 || lod_min || lod_max != 0x7bff)) return fail();
    static const char* address[] = {"clamp_to_zero", "clamp_to_edge", "repeat", "mirrored_repeat"};
    static const char* filters[] = {"nearest", "linear"};
    static const char* mips[] = {"mip_filter::none", "mip_filter::nearest", "mip_filter::linear"};
    static const char* compares[] = {"", "less", "less_equal", "greater", "greater_equal", "equal", "not_equal", "always"};
    comparison = compare >= 1 && compare <= 7;
    std::string terms = std::string("s_address::") + address[s] + ", t_address::" + address[t] + ", r_address::" + address[r] +
                        ", min_filter::" + filters[min] + ", mag_filter::" + filters[mag] + ", " + mips[mip];
    if (anisotropy > 1) terms += ", max_anisotropy(" + std::to_string(anisotropy) + ")";
    if (lod_min || lod_max != 0x7bff) {
        // Halves: sign, 5 exponent bits, 10 fraction bits. lod_clamp takes no negatives.
        const auto value = [&](uint16_t h) {
            if (h & 0x8000 || (h & 0x7c00) == 0x7c00) fail();
            const unsigned e = (h >> 10) & 31, f = h & 1023;
            return e ? std::ldexp(1.0 + f / 1024.0, int(e) - 15) : std::ldexp(f / 1024.0, -14);
        };
        char text[64];
        std::snprintf(text, sizeof text, ", lod_clamp(%.9g, %.9g)", value(lod_min), value(lod_max));
        terms += text;
    }
    if (comparison) terms += std::string(", compare_func::") + compares[compare];
    return terms;
}

// An i64 used only for GEP and truncation needs no Int64ShaderOps. If an
// operation observes the upper half, restart with full-width SSA, including
// producers in loops and inlined calls. No emitted code has escaped yet.
struct NeedInt64 {};
// [[threadgroup(n)]] arguments can be reinterpreted (float* as half*).
// A word read/modify/write would lose a neighbouring thread's half store.
struct NeedShortCells { unsigned slot; };
class Translator {
public:
    Translator(Module& module, const TranslateOptions& options, bool wide = false, uint32_t short_cells = 0)
        : m_(module), options_(options), wide_(wide), short_cells_(short_cells) {}
    Translation run();
private:
    Module& m_;
    const TranslateOptions& options_;
    const bool wide_;
    const uint32_t short_cells_;
    void need_int64() const { if (!wide_) throw NeedInt64{}; }
    std::string bits_literal(char c, uint64_t bits) const {
        return wide_ && c == 'l' ? str(int64_t(bits)) : ipa::air::bits_literal(c, bits);
    }
    Translation out_;

    // Function text. Phi operands are known only after the whole function.
    std::vector<std::string> code_;
    std::string prologue_, legacy_handles_;
    std::string label_ = "entry";
    unsigned next_ = 0;
    std::map<std::string, std::string> declarations_;
    std::string globals_;
    std::vector<std::pair<std::string, std::string>> constant_globals_; // name, declaration (constant or groupshared): emitted when used
    std::map<std::string, std::string> types_;
    bool uses_half_ = false, uses_raw_ = false, uses_uav_ = false, loads_uav_ = false;
    struct OrderedRoot { int root; std::string x, y; };
    std::map<unsigned, OrderedRoot> ordered_roots_; // by colour attachment
    bool programmable_offsets_ = false; // shader flag AdvancedTextureOps (bit 34)
    std::vector<Root> roots_;
    std::unordered_map<uint32_t, int> global_roots_;
    std::unordered_map<unsigned, int> threadgroup_arguments_; // [[threadgroup(n)]] -> root
    // Argument buffers: root of the air.indirect_buffer argument -> resource
    // members by byte offset (metadata node, and the member's root once used).
    // `first_id`: what a member of a nested structure adds to its [[id]].
    struct IndirectMember { const Metadata* node = nullptr; uint64_t count = 1; unsigned first_id = 0; std::map<uint64_t, int> roots; };
    std::unordered_map<int, std::map<uint64_t, IndirectMember>> indirect_;
    int argument_group_ = -1;      // set while a member's root is made
    unsigned argument_count_ = 1;  // more than one: a whole array of them
    unsigned argument_offset_ = 0, argument_element_ = 0;
    // Directly bound resource arrays: root -> the argument's metadata node.
    std::unordered_map<int, const Metadata*> resource_arrays_;
    std::map<int, int> mip_roots_; // writable texture root -> its per-level views
    // Handles of array elements, made at the end (their form depends on the
    // shader model): marker in the body -> root and element number. Members of
    // argument buffers have their registers only then.
    struct ElementHandle { std::string marker, name; int root; std::string index; };
    std::vector<ElementHandle> element_handles_;
    std::vector<int> srvs_, uavs_, samplers_;
    std::array<std::string, kBufferBiasWord + 2> constant_words_;
    std::array<std::string, (kBufferBiasWord + 2 + 3) / 4> constant_rows_;
    unsigned constants_size_ = 0;
    std::array<std::string, 11> patch_words_; // d3d12_tessellation.h Constants
    std::array<std::string, 3> patch_rows_;
    uint32_t control_function_ = kNone; // callee value of the stage input accessor
    std::vector<const FetchedAttribute*> control_fields_;
    uint32_t patch_locations_ = 0;
    // D3D can pack a 2D group in 2x2 quads (even for WaveSize(32)).
    // Metal numbers lanes consecutively in thread_index_in_threadgroup.
    // Launch such groups as one row and recover the logical coordinates.
    bool linear_group_ = false;
    std::string position(unsigned opcode, unsigned axis) {
        const auto component = "i32 " + str(axis);
        if (opcode == 94) return op("groupId.i32", "i32", 94, Pure, component);
        if (!linear_group_) return op(opcode == 93 ? "threadId.i32" : "threadIdInGroup.i32", "i32", opcode, Pure, component);
        const auto& g = options_.threadgroup;
        auto local = op("flattenedThreadIdInGroup.i32", "i32", 96, Pure, "");
        if (g[axis] == 1) local = "0";
        else {
            if (axis) local = arithmetic("udiv", 'i', local, str(axis == 1 ? g[0] : g[0] * g[1]));
            if (axis < 2) local = arithmetic("urem", 'i', local, str(g[axis]));
        }
        return opcode == 95 ? local : add(multiply(position(94, axis), g[axis]), local);
    }
    std::array<std::string, 3> grid_ids_; // thread IDs already read by the partial group guard
    std::vector<std::string> metadata_;
    unsigned depth_ = 0;

    struct Frame {
        const Function* function = nullptr;
        unsigned id = 0;
        std::vector<Value> values;      // from first_argument
        std::vector<char> known;
        std::vector<std::string> exits; // label that holds the block's terminator
        std::vector<size_t> exit_chunks; // its line in code_
        // Control flow edges that can run: a branch on a literal condition
        // (function constants) takes one edge. Blocks no edge reaches are not
        // translated.
        std::map<std::pair<uint32_t, uint32_t>, unsigned> taken; // edge -> branch operands that use it
        std::vector<char> done;         // blocks translated so far; edges from the others are still open
        // Blocks passed in the order without being reached: they are never
        // translated, so no edge leaves them.
        std::vector<char> skipped;
        uint32_t block = 0;             // the block being translated
        bool may_take(uint32_t from) const { return taken.contains({from, block}) || (!done.at(from) && !skipped.at(from)); }
    };
    struct PendingPhi { size_t chunk; const Instruction* instruction; size_t component; std::string type; uint32_t block; };

    // --- types ---
    char code(uint32_t id) {
        const auto& t = m_.types.at(id);
        switch (t.kind) {
        case Type::Half: return 'h';
        case Type::Float: return 'f';
        case Type::Int:
            switch (t.bits) { case 1: return 'b'; case 8: return 'c'; case 16: return 's'; case 32: return 'i'; case 64: return 'l'; }
            if (t.bits > 1 && t.bits < 32) return char(0x80 | t.bits);
            unsupported(str(t.bits) + "-bit integer");
        case Type::Vector: return code(t.element);
        case Type::Double: unsupported("double");
        default: unsupported("value type");
        }
    }
    uint64_t lanes(uint32_t id) const { const auto& t = m_.types.at(id); return t.kind == Type::Vector ? t.count : 1; }
    bool is_pointer(uint32_t id) const { return m_.types.at(id).kind == Type::Pointer; }
    struct Leaf { char code; uint64_t offset; };
    // pointers: pointer leaves become code 'p' (load/store_with_pointers).
    void leaves(uint32_t id, uint64_t at, std::vector<Leaf>& out, bool pointers = false) {
        const auto t = m_.types.at(id);
        if (t.kind == Type::Struct) {
            for (size_t i = 0; i < t.members.size(); ++i) leaves(t.members[i], at + m_.field(id, i), out, pointers);
        } else if (t.kind == Type::Array || t.kind == Type::Vector) {
            if (t.count > 65536) unsupported("large aggregate value");
            for (uint64_t i = 0; i < t.count; ++i) leaves(t.element, at + i * m_.size(t.element), out, pointers);
        } else if (t.kind == Type::Pointer) {
            if (!pointers) unsupported("pointer inside an aggregate in memory");
            out.push_back({'p', at});
        } else out.push_back({code(id), at});
    }
    bool has_pointer(uint32_t id) const {
        const auto& t = m_.types.at(id);
        if (t.kind == Type::Pointer) return true;
        if (t.kind == Type::Struct) { for (auto member : t.members) if (has_pointer(member)) return true; return false; }
        return (t.kind == Type::Array || t.kind == Type::Vector) && has_pointer(t.element);
    }
    size_t leaf_count(uint32_t id) {
        const auto& t = m_.types.at(id);
        if (t.kind == Type::Struct) { size_t n = 0; for (auto member : t.members) n += leaf_count(member); return n; }
        if (t.kind == Type::Array || t.kind == Type::Vector) return size_t(t.count) * leaf_count(t.element);
        return 1;
    }
    const char* ll(char code) {
        switch (code) {
        case 'b': return "i1";
        case 's': uses_half_ = true; return "i16";
        case 'h': uses_half_ = true; return "half";
        case 'f': return "float";
        case 'l': return wide_ ? "i64" : "i32";
        default: return "i32";
        }
    }
    const char* overload(char code) {
        if (code == 'l') { need_int64(); return "i64"; }
        switch (code) { case 'b': return "i1"; case 's': return "i16"; case 'h': return "f16"; case 'f': return "f32"; default: return "i32"; }
    }

    // --- emission ---
    void line(std::string text) { code_.push_back("  " + std::move(text) + "\n"); }
    std::string name() { return "%v" + std::to_string(next_++); }
    std::string emit_entry(std::string text) {
        auto result = name();
        prologue_ += "  " + result + " = " + std::move(text) + "\n";
        return result;
    }
    std::string emit(std::string text) {
        auto result = name();
        code_.push_back("  " + result + " = " + std::move(text) + "\n");
        return result;
    }
    void start(const std::string& label) { code_.push_back(label + ":\n"); label_ = label; }

    enum Effects { Pure, Reads, Writes, Duplicate };
    // A dx.op call. `type` is the result type, `signature` the parameter types.
    std::string op(const char* function, const std::string& type, int opcode, Effects effects, const std::string& arguments) {
        auto& declaration = declarations_[function];
        if (declaration.empty()) {
            // Parameter types follow from the argument list "type value, type value".
            std::string parameters = "i32";
            for (size_t at = 0; at < arguments.size();) {
                auto end = arguments.find(", ", at);
                if (end == std::string::npos) end = arguments.size();
                const auto item = arguments.substr(at, end - at);
                parameters += ", " + item.substr(0, item.rfind(' '));
                at = end + 2;
            }
            declaration = "declare " + type + " @dx.op." + function + "(" + parameters + ") #" + std::to_string(int(effects)) + "\n";
        }
        auto call = "call " + type + " @dx.op." + function + "(i32 " + std::to_string(opcode) +
                    (arguments.empty() ? "" : ", " + arguments) + ")";
        if (type == "void") { line(std::move(call)); return {}; }
        return emit(std::move(call));
    }
    std::string typed(char code, const std::string& v) { return std::string(ll(code)) + " " + v; }
    std::string unary(int opcode, char code, const std::string& x) {
        return op((std::string("unary.") + overload(code)).c_str(), ll(code), opcode, Pure, typed(code, x));
    }
    std::string binary_op(int opcode, char code, const std::string& x, const std::string& y) {
        return op((std::string("binary.") + overload(code)).c_str(), ll(code), opcode, Pure, typed(code, x) + ", " + typed(code, y));
    }
    // Integer literal operands (b, c, s, i) fold, so that code under function
    // constants (loads of specialized constant globals) reduces to the
    // chosen variant: a select between memory objects needs a literal condition.
    std::optional<int64_t> int_literal(char code, const std::string& v) {
        if (!literal(v) || is_float(code) || (code == 'l' && !wide_)) return std::nullopt;
        if (v == "true") return 1;
        if (v == "false") return 0;
        try { size_t used = 0; const auto n = std::stoll(v, &used); if (used == v.size()) return n; } catch (const std::exception&) {}
        return std::nullopt;
    }
    static unsigned int_width(char code) { return code == 'b' ? 1 : code == 's' ? 16 : code == 'l' ? 64 : 32; }
    static std::string int_result(char code, uint64_t v) {
        if (code == 'b') return v & 1 ? "true" : "false";
        if (code == 's') return str(int16_t(v));
        if (code == 'l') return str(int64_t(v));
        return str(int32_t(uint32_t(v)));
    }
    std::string arithmetic(const char* operation, char code, const std::string& x, const std::string& y) {
        const auto a = int_literal(code, x), b = int_literal(code, y);
        if (a && b) {
            const unsigned w = int_width(code);
            const uint64_t m = UINT64_MAX >> (64 - w), ua = uint64_t(*a) & m, ub = uint64_t(*b) & m;
            const int64_t sa = int64_t(ua << (64 - w)) >> (64 - w);
            const std::string_view o = operation;
            if (o == "add") return int_result(code, ua + ub);
            if (o == "sub") return int_result(code, ua - ub);
            if (o == "mul") return int_result(code, ua * ub);
            if (o == "and") return int_result(code, ua & ub);
            if (o == "or") return int_result(code, ua | ub);
            if (o == "xor") return int_result(code, ua ^ ub);
            if (o == "shl" && ub < w) return int_result(code, ua << ub);
            if (o == "lshr" && ub < w) return int_result(code, ua >> ub);
            if (o == "ashr" && ub < w) return int_result(code, uint64_t(sa >> ub));
        }
        return emit(std::string(operation) + " " + ll(code) + " " + x + ", " + y);
    }
    std::string add(const std::string& x, const std::string& y) {
        if (x == "0") return y;
        if (y == "0") return x;
        if (literal(x) && literal(y)) return str(int32_t(uint32_t(std::stoll(x)) + uint32_t(std::stoll(y))));
        return arithmetic("add", 'i', x, y);
    }
    std::string multiply(const std::string& x, uint64_t factor) {
        if (factor == 1) return x;
        if (literal(x)) return str(int32_t(uint32_t(std::stoll(x)) * uint32_t(factor)));
        if (std::has_single_bit(factor)) return arithmetic("shl", 'i', x, str(std::countr_zero(factor)));
        return arithmetic("mul", 'i', x, str(int64_t(factor)));
    }
    std::string shift_right(const std::string& x, unsigned by) {
        if (!by) return x;
        if (literal(x)) return str(int32_t(uint32_t(std::stoll(x)) >> by));
        return arithmetic("lshr", 'i', x, str(by));
    }
    std::string mask(const std::string& x, uint32_t bits) {
        if (literal(x)) return str(int32_t(uint32_t(std::stoll(x)) & bits));
        return arithmetic("and", 'i', x, str(int32_t(bits)));
    }
    std::string cast(const char* operation, char from, const std::string& v, char to) {
        return emit(std::string(operation) + " " + ll(from) + " " + v + " to " + ll(to));
    }

    // --- scalar conversions ---
    std::string to_i32(char code, const std::string& v, bool is_signed) {
        if (code == 'l' && wide_) return literal(v) ? str(int32_t(std::stoll(v))) : cast("trunc", 'l', v, 'i');
        if (const auto width = narrow(code)) {
            if (!is_signed) return v;
            const auto up = 32 - width;
            if (literal(v)) return str(int32_t(uint32_t(std::stoll(v)) << up) >> up);
            return arithmetic("ashr", 'i', arithmetic("shl", 'i', v, str(up)), str(up));
        }
        switch (code) {
        case 'b':
            if (literal(v)) return v == "true" ? (is_signed ? "-1" : "1") : "0";
            return cast(is_signed ? "sext" : "zext", 'b', v, 'i');
        case 's':
            if (literal(v)) return str(is_signed ? int32_t(int16_t(std::stoll(v))) : int32_t(uint16_t(std::stoll(v))));
            return cast(is_signed ? "sext" : "zext", 's', v, 'i');
        default: return v;
        }
    }
    std::string from_i32(const std::string& v, char code) {
        if (const auto width = narrow(code)) return mask(v, low_bits(width));
        switch (code) {
        case 'b':
            if (literal(v)) return std::stoll(v) & 1 ? "true" : "false";
            return cast("trunc", 'i', v, 'b');
        case 's': if (literal(v)) return str(int16_t(std::stoll(v))); return cast("trunc", 'i', v, 's');
        default: return v;
        }
    }
    std::string float_to_half(const std::string& v) {
        // Metal Language Specification §1.6.3: the default float-to-float
        // conversion rounds to nearest, ties to even. A native DXIL fptrunc
        // on WARP can round toward zero instead.
        const auto bits = cast("bitcast", 'f', v, 'i');
        const auto magnitude = mask(bits, 0x7fffffff);
        const auto sign = mask(shift_right(bits, 16), 0x8000);
        const auto retained_lsb = mask(shift_right(magnitude, 13), 1);
        const auto rounded = shift_right(add(add(magnitude, str(0xfff)), retained_lsb), 13);
        auto encoded = arithmetic("sub", 'i', rounded, str(112 << 10));

        // At 0.5 the binary32 spacing equals one binary16 subnormal unit.
        // Adding the magnitude there performs the tie-even rounding in fp32.
        const auto abs_float = cast("bitcast", 'i', magnitude, 'f');
        const auto biased = arithmetic("fadd", 'f', abs_float, float_literal(0.5f));
        const auto small = arithmetic("sub", 'i', cast("bitcast", 'f', biased, 'i'), str(0x3f000000));
        encoded = select('i', compare("ult", 'i', magnitude, str(0x38800000)), small, encoded);
        encoded = select('i', compare("uge", 'i', magnitude, str(0x477ff000)), str(0x7c00), encoded);
        encoded = select('i', compare("ugt", 'i', magnitude, str(0x7f800000)), str(0x7e00), encoded);
        return cast("bitcast", 's', from_i32(arithmetic("or", 'i', sign, encoded), 's'), 'h');
    }
    // NVIDIA (32.0.16.2140) gives fptoui float to i64 a low word of all ones
    // from 2^32 up. A float has 24 significant bits, so every step here is exact.
    std::string float_to_ulong(const std::string& v) {
        const auto high = cast("fptoui", 'f', arithmetic("fmul", 'f', v, float_literal(0x1p-32f)), 'i');
        const auto taken = arithmetic("fmul", 'f', cast("uitofp", 'i', high, 'f'), float_literal(0x1p32f));
        const auto low = cast("fptoui", 'f', arithmetic("fsub", 'f', v, taken), 'i');
        const auto value = arithmetic("or", 'l', cast("zext", 'i', low, 'l'),
                                      arithmetic("shl", 'l', cast("zext", 'i', high, 'l'), "32"));
        return select('l', emit("fcmp oge float " + v + ", " + float_literal(0x1p64f)), "-1", value);
    }
    std::string convert(char from, bool from_signed, const std::string& v, char to, bool to_signed) {
        if (is_float(from) && is_float(to)) {
            if (from == to) return v;
            return from == 'h' ? cast("fpext", from, v, to) : float_to_half(v);
        }
        if (is_float(from)) {
            if (to == 'l') need_int64();
            if (to == 'b') return emit(std::string("fcmp une ") + ll(from) + " " + v + ", " + number(from, 0));
            if (const auto width = narrow(to)) return mask(cast(to_signed ? "fptosi" : "fptoui", from, v, 'i'), low_bits(width));
            if (from == 'f' && to == 'l' && !to_signed) return float_to_ulong(v);
            return cast(to_signed ? "fptosi" : "fptoui", from, v, to);
        }
        if (is_float(to)) {
            if (from == 'l') need_int64();
            if (narrow(from)) return cast(from_signed ? "sitofp" : "uitofp", 'i', to_i32(from, v, from_signed), to);
            return cast(from_signed ? "sitofp" : "uitofp", from, v, to);
        }
        if (from == to) return v;
        if (to == 'l' && wide_) {
            const auto word = to_i32(from, v, from_signed);
            if (literal(word)) return from_signed ? word : str(uint32_t(std::stoll(word)));
            return cast(from_signed ? "sext" : "zext", 'i', word, 'l');
        }
        return from_i32(to_i32(from, v, from_signed), to);
    }
    // Reinterpret bits. Different lane widths go through little-endian bytes in i32 words.
    std::vector<std::string> bitcast(char from, const std::vector<std::string>& v, char to, size_t count) {
        if (from == to && v.size() == count) return v;
        const unsigned a = scalar_size(from), b = scalar_size(to);
        if (from == 'b' || to == 'b' || uint8_t(from) & 0x80 || uint8_t(to) & 0x80 || a * v.size() != b * count) unsupported("bit cast");
        std::vector<std::string> out;
        if (from == 'l') {
            need_int64();
            for (const auto& x : v) {
                out.push_back(to_i32('l', x, false));
                out.push_back(to_i32('l', arithmetic("lshr", 'l', x, "32"), false));
            }
            return bitcast('i', out, to, count);
        }
        if (to == 'l') {
            need_int64();
            const auto words = bitcast(from, v, 'i', count * 2);
            for (size_t k = 0; k < words.size(); k += 2) {
                const auto lo = convert('i', false, words[k], 'l', false);
                const auto hi = convert('i', false, words[k + 1], 'l', false);
                out.push_back(arithmetic("or", 'l', lo, arithmetic("shl", 'l', hi, "32")));
            }
            return out;
        }
        if (a == b) {
            for (const auto& x : v) out.push_back(from == to ? x : cast("bitcast", from, x, to));
            return out;
        }
        const auto word = [&](char code, const std::string& x) { // value as an integer in an i32
            switch (code) {
            case 'h': return to_i32('s', cast("bitcast", 'h', x, 's'), false);
            case 'f': return cast("bitcast", 'f', x, 'i');
            default: return to_i32(code, x, false);
            }
        };
        const auto unword = [&](const std::string& x, char code) {
            switch (code) {
            case 'h': return cast("bitcast", 's', from_i32(x, 's'), 'h');
            case 'f': return cast("bitcast", 'i', x, 'f');
            default: return from_i32(x, code);
            }
        };
        if (a < b) {
            for (size_t i = 0; i < v.size(); i += b / a) {
                auto packed = word(from, v[i]);
                for (unsigned k = 1; k < b / a; ++k)
                    packed = arithmetic("or", 'i', packed, multiply(word(from, v[i + k]), uint64_t(1) << (8 * a * k)));
                out.push_back(unword(packed, to));
            }
        } else {
            for (const auto& x : v) {
                const auto wide = word(from, x);
                for (unsigned k = 0; k < a / b; ++k) out.push_back(unword(shift_right(wide, 8 * b * k), to));
            }
        }
        return out;
    }

    // --- constants ---
    Value zero(uint32_t id) {
        Value v;
        if (is_pointer(id)) return v;
        const auto& t = m_.types.at(id);
        if (t.kind == Type::Struct || t.kind == Type::Array) {
            const size_t count = t.kind == Type::Struct ? t.members.size() : size_t(t.count);
            for (size_t k=0;k<count;++k) {
                auto child = zero(t.kind == Type::Struct ? t.members[k] : t.element);
                const auto type = t.kind == Type::Struct ? t.members[k] : t.element;
                append_value(v, child, type);
            }
            return v;
        }
        std::vector<Leaf> list;
        leaves(id, 0, list);
        for (auto& leaf : list) v.c.push_back(bits_literal(leaf.code, 0));
        return v;
    }
    void append_value(Value& v, const Value& child, uint32_t type) {
        const size_t first = v.c.size();
        if (is_pointer(type)) {
            v.c.push_back("0");
            v.pointers[first] = {child.root,child.dynamic,child.offset};
        } else {
            v.c.insert(v.c.end(),child.c.begin(),child.c.end());
            for (const auto& [k,p] : child.pointers) v.pointers[first+k] = p;
        }
    }
    Value constant(const Constant& c, const Frame* frame) {
        switch (c.kind) {
        case Constant::Null: case Constant::Undef: return zero(c.type);
        case Constant::Integer: return {{bits_literal(code(c.type), c.bits)}};
        case Constant::Real: return {{bits_literal(code(c.type), c.bits)}};
        case Constant::Data: {
            Value v;
            const char element = code(m_.types.at(c.type).element);
            for (auto item : c.items) v.c.push_back(bits_literal(element, item));
            return v;
        }
        case Constant::Aggregate: {
            Value v;
            for (auto item : c.items) {
                auto part = value(frame, uint32_t(item));
                append_value(v, part, value_type(frame, uint32_t(item)));
            }
            return v;
        }
        case Constant::Global: {
            Value v;
            v.root = global_root(uint32_t(c.bits));
            return v;
        }
        case Constant::Gep: {
            std::vector<Value> indices;
            std::vector<uint32_t> types;
            for (size_t i = 1; i < c.items.size(); ++i) {
                indices.push_back(value(frame, uint32_t(c.items[i])));
                types.push_back(value_type(frame, uint32_t(c.items[i])));
            }
            return address(value(frame, uint32_t(c.items[0])), c.pointee, indices, types);
        }
        case Constant::Cast:
            if (c.opcode == 11 && is_pointer(c.type)) return value(frame, uint32_t(c.items[0]));
            // Before the !air.sampler_states globals, a constexpr sampler was
            // the constant `inttoptr (i64 state to %struct._sampler_t addrspace(2)*)`.
            if (c.opcode == 10 && is_pointer(c.type)) {
                const auto& pointer = m_.types.at(c.type);
                const auto* state = as_constant(frame, uint32_t(c.items[0]));
                const bool sampler = pointer.bits == 2 && (pointer.element == kNone || m_.types.at(pointer.element).name == "struct._sampler_t");
                if (sampler && state && state->kind == Constant::Integer) {
                    Value v;
                    v.root = constant_sampler(state->bits);
                    return v;
                }
            }
            unsupported("constant cast " + str(c.opcode));
        default: unsupported("constant record " + str(c.opcode));
        }
    }
    const Constant* as_constant(const Frame* frame, uint32_t id) const {
        if (id < m_.values.size()) return &m_.values[id];
        if (!frame || id < frame->function->first_constant) return nullptr;
        const auto index = id - frame->function->first_constant;
        return index < frame->function->constants.size() ? &frame->function->constants[index] : nullptr;
    }
    Value value(const Frame* frame, uint32_t id) {
        if (auto* c = as_constant(frame, id)) return constant(*c, frame);
        if (!frame || id - frame->function->first_argument >= frame->values.size() ||
            !frame->known[id - frame->function->first_argument]) unsupported("value order");
        return frame->values[id - frame->function->first_argument];
    }
    uint32_t value_type(const Frame* frame, uint32_t id) const {
        if (auto* c = as_constant(frame, id)) return c->type;
        const auto& f = *frame->function;
        const auto& parameters = m_.types[f.type].members;
        if (id - f.first_argument < parameters.size()) return parameters[id - f.first_argument];
        const auto it = definitions_.find({&f, id});
        if (it == definitions_.end()) unsupported("value order");
        return it->second->type;
    }
    std::map<std::pair<const Function*, uint32_t>, const Instruction*> definitions_;

    // --- memory ---
    // Bytes of a constant initializer.
    void image(uint32_t id, uint64_t at, std::vector<uint8_t>& bytes) {
        const auto& c = m_.values.at(id);
        if (c.kind == Constant::Null || c.kind == Constant::Undef) return;
        if (c.kind == Constant::Aggregate) {
            const auto t = m_.types.at(c.type);
            for (size_t i = 0; i < c.items.size(); ++i)
                image(uint32_t(c.items[i]), at + (t.kind == Type::Struct ? m_.field(c.type, i) : i * m_.size(t.element)), bytes);
            return;
        }
        const auto put = [&](uint32_t type, uint64_t where, uint64_t bits) {
            const auto size = m_.size(type);
            if (where + size > bytes.size() || size > 8) unsupported("constant initializer");
            std::memcpy(bytes.data() + where, &bits, size_t(size));
        };
        if (c.kind == Constant::Integer || c.kind == Constant::Real) put(c.type, at, c.bits);
        else if (c.kind == Constant::Data) {
            const auto element = m_.types.at(c.type).element;
            for (size_t i = 0; i < c.items.size(); ++i) put(element, at + i * m_.size(element), c.items[i]);
        } else unsupported("constant initializer");
    }
    int new_array(uint32_t type, unsigned space, uint64_t repeat = 1) {
        Root root{Root::Array};
        std::vector<Leaf> list;
        const auto t = m_.types.at(type);
        // A single element decides the cell of a large array.
        uint32_t sample = type;
        while (m_.types[sample].kind == Type::Array) sample = m_.types[sample].element;
        // Pointer members take space but no cells: stored_pointers_ keeps them.
        leaves(sample, 0, list, true);
        std::erase_if(list, [](const Leaf& leaf) { return leaf.code == 'p'; });
        if (list.empty() && has_pointer(sample)) list.push_back({'i', 0});
        if (list.empty()) unsupported("empty memory object");
        root.cell = list[0].code;
        for (const auto& leaf : list) {
            if (leaf.code == root.cell) continue;
            root.cell = scalar_size(leaf.code) == 4 && scalar_size(root.cell) == 4 ? 'i' : 'w';
        }
        if (root.cell == 'b' || root.cell == 'c' || root.cell == 'l' || root.cell == 'w') root.cell = 'i';
        root.cells = (m_.size(type) * repeat + scalar_size(root.cell) - 1) / scalar_size(root.cell);
        root.space = space;
        root.name = (space == 3 ? "@g" : space == 2 ? "@c" : "%a") + std::to_string(roots_.size());
        roots_.push_back(root);
        return int(roots_.size() - 1);
    }
    std::string array_type(const Root& r) { return "[" + std::to_string(r.cells) + " x " + ll(r.cell) + "]"; }
    int global_root(uint32_t index) {
        if (auto it = global_roots_.find(index); it != global_roots_.end()) return it->second;
        const auto& g = m_.globals.at(index);
        if (m_.types.at(g.type).kind == Type::Pointer || m_.types.at(g.type).kind == Type::Opaque) unsupported("global " + g.name);
        if (g.address_space != 2 && g.address_space != 3) unsupported("global variable " + g.name);
        const int id = new_array(g.type, g.address_space);
        global_roots_[index] = id;
        auto& root = roots_[id];
        if (g.address_space == 3) {
            // Groupshared, like the arrays below, only when the body uses it.
            constant_globals_.emplace_back(root.name, root.name + " = external addrspace(3) global " + array_type(root) + ", align " + str(scalar_size(root.cell)) + "\n");
            return id;
        }
        // Function constant specialization computed some constant globals (air_constants.cpp).
        const auto specialized = m_.global_bytes.find(index);
        if (g.initializer == kNone && specialized == m_.global_bytes.end()) unsupported("external constant " + g.name);
        root.constant = true;
        std::vector<uint8_t> bytes(size_t(root.cells * scalar_size(root.cell)));
        if (specialized != m_.global_bytes.end())
            std::memcpy(bytes.data(), specialized->second.data(), std::min(bytes.size(), specialized->second.size()));
        else image(g.initializer, 0, bytes);
        root.image = bytes;
        std::string items;
        for (uint64_t i = 0; i < root.cells; ++i) {
            uint64_t bits = 0;
            std::memcpy(&bits, bytes.data() + i * scalar_size(root.cell), scalar_size(root.cell));
            items += (i ? ", " : "") + typed(root.cell, bits_literal(root.cell, bits));
        }
        constant_globals_.emplace_back(root.name, root.name + " = internal unnamed_addr constant " + array_type(root) + " [" + items +
                                       "], align " + str(scalar_size(root.cell)) + "\n");
        return id;
    }
    Value address(Value pointer, uint32_t pointee, const std::vector<Value>& indices, const std::vector<uint32_t>& types) {
        uint32_t t = pointee;
        for (size_t i = 0; i < indices.size(); ++i) {
            const auto& index = indices[i].c.at(0);
            if (i) {
                const auto& aggregate = m_.types.at(t);
                if (aggregate.kind == Type::Struct) {
                    if (!literal(index)) unsupported("dynamic structure index");
                    const auto field = size_t(std::stoll(index));
                    pointer.offset += int64_t(m_.field(t, field));
                    t = aggregate.members.at(field);
                    continue;
                }
                if (aggregate.kind != Type::Array && aggregate.kind != Type::Vector) unsupported("address computation");
                t = aggregate.element;
            }
            const auto stride = m_.size(t);
            if (literal(index)) {
                const auto n = std::stoll(index);
                pointer.offset += (wide_ && code(types[i]) == 'l' ? int32_t(n) : n) * int64_t(stride);
                continue;
            }
            const auto step = multiply(to_i32(code(types[i]), index, true), stride);
            pointer.dynamic = pointer.dynamic.empty() ? step : add(pointer.dynamic, step);
        }
        return pointer;
    }
    std::string at(const Value& p, uint64_t more = 0) {
        const auto offset = str(int32_t(p.offset + int64_t(more)));
        return p.dynamic.empty() ? offset : add(p.dynamic, offset);
    }
    // The byte offset in the raw view of a buffer root (kBufferBiasWord).
    std::string buffer_at(const Value& p, uint64_t more = 0) {
        const auto offset = at(p, more);
        Root& r = roots_[p.root];
        if (r.group >= 0) return offset; // members are bound at their stored offset
        if (r.buffer_bias.empty()) {
            auto word = constant_word(kBufferBiasWord + r.slot / 16, kBufferBiasWord + 2);
            // Move the slot's two bits directly to byte offset bits 2 and 3.
            const unsigned shift = (r.slot % 16) * 2;
            if (!shift) word = emit_entry("shl i32 " + word + ", 2");
            else if (shift > 2) word = emit_entry("lshr i32 " + word + ", " + str(shift - 2));
            r.buffer_bias = emit_entry("and i32 " + word + ", 12");
        }
        return add(offset, r.buffer_bias);
    }
    Root& memory(const Value& p) {
        if (p.root < 0) unsupported("null or unknown pointer access");
        // A run-time choice of textures or samplers is used only in a texture
        // call (texture_call).
        if (!p.choices.empty()) unsupported("access through a run-time choice of resources");
        if (!p.buffers.empty()) unsupported("write or call through a run-time choice of buffers");
        return roots_[p.root];
    }
    // A pointer kept in thread memory (an alloca of a structure with a
    // reference or resource member that optimization left in memory). Such
    // a place is followed at translation time: it must sit at a static offset
    // and every store to it must store the same pointer (a null pointer
    // gives way to the other one), so a load reads that pointer.
    std::map<std::pair<int, int64_t>, Value> stored_pointers_;
    bool thread_slot(const Value& p) const {
        if (p.root < 0 || !p.dynamic.empty()) return false;
        const Root& r = roots_[p.root];
        return r.kind == Root::Array && r.space == 0 && !r.constant;
    }
    // An aggregate with pointer members in thread memory: scalars go to
    // memory, pointers to stored_pointers_.
    std::string place(const Value& p) const {
        if (p.root < 0) return "an unknown place";
        const Root& r = roots_[p.root];
        return "root kind " + std::to_string(int(r.kind)) + " space " + std::to_string(r.space) + (r.constant ? " constant" : "") +
               (p.dynamic.empty() ? " static offset" : " dynamic offset");
    }
    Value load_with_pointers(const Value& p, uint32_t type) {
        if (!thread_slot(p)) unsupported("load of an aggregate with pointers from " + place(p));
        std::vector<Leaf> list;
        leaves(type, 0, list, true);
        const Root r = memory(p);
        Value v;
        for (size_t k = 0; k < list.size(); ++k) {
            if (list[k].code != 'p') { v.c.push_back(load_array(r, list[k].code, at(p, list[k].offset))); continue; }
            const auto found = stored_pointers_.find({p.root, p.offset + int64_t(list[k].offset)});
            if (found == stored_pointers_.end()) unsupported("pointer loaded from thread memory before a store");
            v.c.push_back("0");
            v.pointers[k] = {found->second.root, found->second.dynamic, found->second.offset};
        }
        return v;
    }
    void store_with_pointers(const Value& p, uint32_t type, const Value& v) {
        if (!thread_slot(p)) unsupported("store of an aggregate with pointers to " + place(p));
        std::vector<Leaf> list;
        leaves(type, 0, list, true);
        const Root r = memory(p);
        for (size_t k = 0; k < list.size(); ++k) {
            if (list[k].code != 'p') { store_array(r, list[k].code, at(p, list[k].offset), v.c.at(k)); continue; }
            Value slot{{}, p.root, {}, p.offset + int64_t(list[k].offset)}, pointer;
            if (const auto found = v.pointers.find(k); found != v.pointers.end())
                pointer = Value{{}, found->second.root, found->second.dynamic, found->second.offset};
            store_pointer(slot, pointer);
        }
    }
    void store_pointer(const Value& p, const Value& v) {
        if (!thread_slot(p)) unsupported("pointer stored in memory");
        if (!v.choices.empty() || !v.buffers.empty()) unsupported("run-time choice of resources in thread memory");
        Value kept{{}, v.root, v.dynamic, v.offset};
        const bool null = kept.root < 0 && kept.dynamic.empty();
        auto [at, fresh] = stored_pointers_.try_emplace({p.root, p.offset}, kept);
        if (fresh || null) return;
        if (at->second.root < 0 && at->second.dynamic.empty()) { at->second = kept; return; }
        if (at->second.root != kept.root || at->second.dynamic != kept.dynamic || at->second.offset != kept.offset)
            unsupported("different pointers stored at one place in thread memory");
    }
    // Register spaces (air_to_dxil.h).
    static unsigned space_of(const Root& r) {
        if (r.kind == Root::Sampler || (r.kind == Root::Buffer && r.space == 5)) return r.space;
        if (r.mip_of >= 0) return 16 + unsigned(r.mip_of);
        return r.name == "attachment" ? 4 : r.kind == Root::Buffer ? 1 : 0;
    }
    // A resource member of an argument buffer: a pointer loaded from the
    // structure an air.indirect_buffer argument points to. It becomes a
    // binding of its own; the renderer reads the member's handle from the
    // buffer contents when it binds (gpuAddress, gpuResourceID). That needs a
    // constant offset: arrays indexed at run time are not bound this way.
    Value load_member(const Value& p, uint32_t type) {
        if (!p.buffers.empty()) unsupported("pointer loaded through a run-time choice of buffers");
        // An element of a resource array bound directly: the array's root with
        // the element number as the offset, or as `dynamic` when computed.
        if (p.root >= 0 && resource_arrays_.contains(p.root)) {
            const auto& r = roots_[p.root];
            Value v;
            v.root = p.root;
            if (p.dynamic.empty()) {
                if (p.offset < 0 || p.offset % 8 || uint64_t(p.offset) / 8 >= r.range) unsupported("resource array element at offset " + str(p.offset));
                v.offset = p.offset / 8;
            } else {
                v.dynamic = arithmetic("lshr", 'i', at(p), "3");
            }
            return v;
        }
        const auto found = p.root >= 0 ? indirect_.find(p.root) : indirect_.end();
        if (found == indirect_.end()) unsupported(std::string("pointer loaded from ") + (p.root < 0 ? "an unknown place" : p.dynamic.empty() ? "memory" : "memory at a dynamic offset") +
                                                  (p.root >= 0 ? " of kind " + str(int64_t(roots_[p.root].kind)) + " space " + str(int64_t(roots_[p.root].space)) : std::string()));
        if (!p.dynamic.empty()) return load_member_array(p, type, found->second);
        // An array of resources is consecutive handles; each element used is
        // a binding of its own, with the [[id]] that follows the first's.
        auto member = found->second.upper_bound(uint64_t(p.offset));
        if (member == found->second.begin()) unsupported("argument buffer pointer at offset " + str(p.offset));
        --member;
        const uint64_t within = uint64_t(p.offset) - member->first;
        if (within % 8 || within / 8 >= member->second.count) unsupported("argument buffer pointer at offset " + str(p.offset));
        auto made = member->second.roots.find(within);
        if (made == member->second.roots.end()) {
            argument_group_ = int(roots_[p.root].slot);
            argument_offset_ = unsigned(p.offset);
            argument_element_ = member->second.first_id + unsigned(within / 8);
            Value value;
            try { value = argument(*member->second.node, type); } catch (...) { argument_group_ = -1; throw; }
            argument_group_ = -1;
            if (value.root < 0) unsupported("argument buffer member kind");
            made = member->second.roots.emplace(within, value.root).first;
        }
        Value v;
        v.root = made->second;
        return v;
    }
    // An element, chosen at run time, of a member array of textures or
    // samplers: the whole array takes consecutive registers.
    Value load_member_array(const Value& p, uint32_t type, std::map<uint64_t, IndirectMember>& members) {
        auto member = p.offset < 0 ? members.begin() : members.upper_bound(uint64_t(p.offset));
        if (member == members.begin()) unsupported("argument buffer resource at a dynamic offset");
        --member;
        auto& m = member->second;
        const uint64_t within = uint64_t(p.offset) - member->first;
        // The same member of the other elements of an array of structures has
        // the same node. Which structure is meant cannot be told apart here.
        const auto alike = std::count_if(members.begin(), members.end(), [&](const auto& other) { return other.second.node == m.node; });
        if (m.count < 2 || m.count > 128 || within % 8 || within / 8 >= m.count || alike != 1)
            unsupported("argument buffer resource at a dynamic offset");
        constexpr uint64_t whole = UINT64_MAX;
        auto made = m.roots.find(whole);
        if (made == m.roots.end()) {
            argument_group_ = int(roots_[p.root].slot);
            argument_offset_ = unsigned(member->first);
            argument_element_ = m.first_id;
            argument_count_ = unsigned(m.count);
            Value value;
            try { value = argument(*m.node, type); } catch (...) { argument_group_ = -1; argument_count_ = 1; throw; }
            argument_group_ = -1;
            argument_count_ = 1;
            if (value.root < 0 || !resource_arrays_.contains(value.root)) unsupported("argument buffer array of buffers indexed at run time");
            made = m.roots.emplace(whole, value.root).first;
        }
        Value v;
        v.root = made->second;
        v.dynamic = arithmetic("lshr", 'i', member->first ? arithmetic("sub", 'i', at(p), str(member->first)) : at(p), "3");
        return v;
    }
    // The resource members of an argument buffer by offset. A member that is a
    // structure (metal::array is one) has the [[id]] its own members count from
    // in place of a node; each element of an array of them takes as many ids.
    // Returns the id after the last.
    unsigned indirect_members(const Metadata& info, uint64_t offset, unsigned first_id, std::map<uint64_t, IndirectMember>& out) {
        unsigned next = first_id;
        const Metadata* nested = nullptr;
        for (size_t i = 0; i < info.items.size();) {
            const auto key = m_.text(info, i);
            if (key == "air.struct_type_info" && i + 1 < info.items.size()) {
                nested = &m_.node(info.items[i + 1]);
                i += 2;
                continue;
            }
            if (!key.empty() || i + 5 > info.items.size()) unsupported("argument buffer layout " + std::string(key));
            const uint64_t at = offset + m_.integer(info, i), size = m_.integer(info, i + 1), listed = m_.integer(info, i + 2);
            i += 5;
            const Metadata* inner = std::exchange(nested, nullptr);
            if (i + 1 >= info.items.size() || m_.text(info, i) != "air.indirect_argument") continue;
            const uint32_t described = info.items[i + 1];
            i += 2;
            if (described < m_.metadata.size() && m_.metadata[described].kind == Metadata::Node) {
                IndirectMember member{&m_.node(described), std::max<uint64_t>(1, listed), first_id};
                for (size_t j = 0; j + 2 < member.node->items.size(); ++j) // [[id]], elements
                    if (m_.text(*member.node, j) == "air.location_index") {
                        member.count = std::max(member.count, m_.integer(*member.node, j + 2));
                        next = std::max(next, first_id + unsigned(m_.integer(*member.node, j + 1) + member.count));
                    }
                out[at] = std::move(member);
            } else if (inner) {
                unsigned id = first_id + unsigned(m_.integer(info, i - 1));
                for (uint64_t k = 0; k < std::max<uint64_t>(1, listed); ++k) id = indirect_members(*inner, at + k * size, id, out);
                next = std::max(next, id);
            }
        }
        return next;
    }
    // A sampler argument, or a constexpr sampler: a constant global listed in
    // !air.sampler_states. Equal states share one register.
    // Whether v points at the start of an 8-byte constant global listed in
    // !air.sampler_states: a constexpr sampler state.
    bool sampler_state_constant(const Value& v) {
        if (v.root < 0 || !v.dynamic.empty() || v.offset || !v.choices.empty() || roots_[v.root].image.size() != 8) return false;
        uint32_t global = kNone;
        for (const auto& [index, root] : global_roots_) if (root == v.root) global = index;
        if (global == kNone) return false;
        if (const auto* states = m_.find_named("air.sampler_states"))
            for (auto id : *states) {
                const auto& n = m_.node(id);
                if (n.items.size() < 2 || m_.text(n, 0) != "air.sampler_state") continue;
                const auto value = m_.value(n, 1);
                if (value < m_.values.size() && m_.values[value].kind == Constant::Global && m_.values[value].bits == global) return true;
            }
        return false;
    }
    int sampler_root(const Value& v, const std::string& full, bool& pixel) {
        pixel = false;
        if (v.root >= 0 && roots_[v.root].kind == Root::Sampler) {
            const auto& r = roots_[v.root];
            pixel = r.pixel || (r.sampler_state.empty() && r.group < 0 && r.slot < 32 && (options_.pixel_samplers >> r.slot & 1));
            return v.root;
        }
        if (v.root < 0) unsupported(full + " without a sampler argument (the sampler is not a resource)");
        if (!v.dynamic.empty() || v.offset)
            unsupported(full + " without a sampler argument (" + (v.dynamic.empty() ? "byte " + str(v.offset) : std::string("a dynamic element")) +
                        " of " + roots_[v.root].name + ", " + str(roots_[v.root].image.size()) + " bytes)");
        uint32_t global = kNone;
        for (const auto& [index, root] : global_roots_) if (root == v.root) global = index;
        bool listed = false;
        if (const auto* states = m_.find_named("air.sampler_states"); states && global != kNone)
            for (auto id : *states) {
                const auto& n = m_.node(id);
                if (n.items.size() < 2 || m_.text(n, 0) != "air.sampler_state") continue;
                const auto value = m_.value(n, 1);
                if (value < m_.values.size() && m_.values[value].kind == Constant::Global && m_.values[value].bits == global) listed = true;
            }
        const auto& image = roots_[v.root].image;
        if (!listed || image.size() != 8)
            unsupported(full + " without a sampler argument (" + roots_[v.root].name + ", " +
                        (listed ? "a sampler state of " + str(image.size()) + " bytes" : "not in !air.sampler_states") + ")");
        uint64_t state = 0;
        std::memcpy(&state, image.data(), 8);
        const int root = constant_sampler(state);
        pixel = roots_[root].pixel;
        return root;
    }
    // The root of a constexpr sampler state; equal states share one.
    // Whether v is a whole texture or sampler. D3D12 resolves a handle when it
    // compiles the shader, so a choice between them at run time is a number
    // (Value::choices): 21D61 MetalFilter colorCubeFragment2D picks one of its
    // constexpr samplers, and AppleMetalGLRenderer passes a sampler2D argument
    // of a GLSL function as the number of a texture and sampler pair.
    bool whole_resource(const Value& v) {
        if (!v.choices.empty()) return true;
        if (v.root < 0 || !v.dynamic.empty() || v.offset) return false;
        const auto& r = roots_[v.root];
        return ((r.kind == Root::Texture || r.kind == Root::Sampler) && !resource_arrays_.contains(v.root)) || sampler_state_constant(v);
    }
    static void add_choices(std::vector<int>& list, const Value& v) {
        const auto one = v.choices.empty() ? std::vector<int>{v.root} : v.choices;
        for (int root : one) if (std::find(list.begin(), list.end(), root) == list.end()) list.push_back(root);
    }
    // Whether v points into a buffer, or into one of several.
    bool buffer_pointer(const Value& v) const {
        return v.choices.empty() && v.root >= 0 && roots_[v.root].kind == Root::Buffer;
    }
    static void add_buffers(std::vector<int>& list, const Value& v) {
        const auto one = v.buffers.empty() ? std::vector<int>{v.root} : v.buffers;
        for (int root : one) if (std::find(list.begin(), list.end(), root) == list.end()) list.push_back(root);
    }
    // As choice(), of the buffer v points into.
    std::string buffer_choice(const Value& v, const std::vector<int>& list, std::string& text) {
        Value one;
        one.root = v.root;
        one.choices = v.buffers;
        one.dynamic = v.which;
        return choice(one, list, text);
    }
    // The position in `list` of the resource v stands for. `text` takes the
    // instructions that find it when v is itself a choice.
    std::string choice(const Value& v, const std::vector<int>& list, std::string& text) {
        const auto at = [&](int root) {
            const auto found = std::find(list.begin(), list.end(), root);
            if (found == list.end()) unsupported("pointer to different memory objects");
            return str(int64_t(found - list.begin()));
        };
        if (v.choices.empty()) return at(v.root);
        auto result = at(v.choices.back());
        for (size_t k = v.choices.size() - 1; k-- > 0;) {
            const auto is = name(), next = name();
            text += "  " + is + " = icmp eq i32 " + v.dynamic + ", " + str(int64_t(k)) + "\n  " + next + " = select i1 " + is +
                    ", i32 " + at(v.choices[k]) + ", i32 " + result + "\n";
            result = next;
        }
        return result;
    }
    // A state outside the known fields (such as 0x807bff0000081449, the
    // private Bicubic min/mag filter of 21D61 CMCapture's fragmentTransformYYYY,
    // docs/analysis/air-bicubic-plan.md) was accepted by Apple's compiler:
    // the pipeline links on a device. Its sampling arithmetic is not known,
    // so the function is marked unexecutable (Translation::unexecutable) and
    // a nearest/clamp placeholder that no draw or dispatch reaches takes the
    // register.
    int constant_sampler(uint64_t state) {
        bool pixel = false, comparison = false;
        std::string terms;
        try {
            terms = constant_sampler_terms(state, pixel, comparison);
        } catch (const std::runtime_error& e) {
            if (out_.unexecutable.empty()) out_.unexecutable = e.what();
            pixel = comparison = false;
            terms = "s_address::clamp_to_edge, t_address::clamp_to_edge, r_address::clamp_to_edge, "
                    "min_filter::nearest, mag_filter::nearest, mip_filter::none";
        }
        return constant_sampler_terms_root(terms, pixel, comparison);
    }
    int constant_sampler_terms_root(const std::string& terms, bool pixel, bool comparison) {
        for (size_t k = 0; k < roots_.size(); ++k)
            if (roots_[k].kind == Root::Sampler && roots_[k].sampler_state == terms && roots_[k].pixel == pixel) return int(k);
        unsigned slot = 0;
        for (const auto& r : roots_) slot += r.kind == Root::Sampler && !r.sampler_state.empty();
        if (slot >= 16) unsupported("more than 16 constexpr samplers");
        Root r{Root::Sampler, slot};
        r.space = 2;
        r.sampler_state = terms;
        r.comparison = comparison; // a SamplerComparisonState, for sample_compare only
        r.pixel = pixel;
        r.name = "constexpr sampler";
        roots_.push_back(std::move(r));
        return int(roots_.size() - 1);
    }
    std::string cell_pointer(const Root& r, const std::string& index) {
        const std::string space = r.space == 3 ? " addrspace(3)*" : "*";
        return std::string(ll(r.cell)) + space + " " + emit("getelementptr " + array_type(r) + ", " + array_type(r) + space + " " + r.name +
                    ", i32 0, i32 " + index);
    }
    std::string load_cell(const Root& r, const std::string& index) {
        return emit(std::string("load ") + ll(r.cell) + ", " + cell_pointer(r, index) + ", align " + str(scalar_size(r.cell)));
    }
    std::string load_array(const Root& r, char code, const std::string& offset) {
        const unsigned want = scalar_size(code), have = scalar_size(r.cell);
        const auto index = shift_right(offset, unsigned(std::countr_zero(have)));
        if (want == have) return bitcast(r.cell, {load_cell(r, index)}, code, 1)[0];
        if (want > have) {
            std::vector<std::string> parts;
            for (unsigned i = 0; i < want / have; ++i) parts.push_back(load_cell(r, add(index, str(i))));
            if (code == 'l' && !wide_) return load_array(r, 'i', offset);
            return bitcast(r.cell, parts, code, 1)[0];
        }
        if (code == 'l') unsupported("64-bit memory access");
        auto wide = bitcast(r.cell, {load_cell(r, index)}, have == 4 ? 'i' : 's', 1)[0];
        if (have == 2) wide = to_i32('s', wide, false);
        const auto shift = multiply(mask(offset, have - 1), 8);
        auto part = literal(shift) ? shift_right(wide, unsigned(std::stoll(shift))) : arithmetic("lshr", 'i', wide, shift);
        if (code == 'h') return cast("bitcast", 's', from_i32(part, 's'), 'h');
        return from_i32(part, code);
    }
    void store_array(const Root& r, char code, const std::string& offset, const std::string& v) {
        const unsigned want = scalar_size(code), have = scalar_size(r.cell);
        const auto index = shift_right(offset, unsigned(std::countr_zero(have)));
        const auto put = [&](const std::string& cell, const std::string& x) {
            const auto pointer = cell_pointer(r, cell);
            line(std::string("store ") + ll(r.cell) + " " + x + ", " + pointer + ", align " + str(have));
        };
        if (want == have) { put(index, bitcast(code, {v}, r.cell, 1)[0]); return; }
        if (want > have) {
            const auto parts = bitcast(code, {v}, r.cell, want / have);
            for (unsigned i = 0; i < parts.size(); ++i) put(add(index, str(i)), parts[i]);
            return;
        }
        if (r.space == 3 && want == 2 && have == 4) {
            for (const auto& [slot, root] : threadgroup_arguments_)
                if (roots_[root].name == r.name && !(short_cells_ & (1u << slot))) throw NeedShortCells{slot};
        }
        if (r.space == 3 || have != 4) unsupported("small store into shared threadgroup memory");
        const auto old = bitcast(r.cell, {load_cell(r, index)}, 'i', 1)[0];
        const auto shift = multiply(mask(offset, 3), 8);
        auto part = code == 'h' ? to_i32('s', cast("bitcast", 'h', v, 's'), false) : to_i32(code, v, false);
        const auto hole = arithmetic("xor", 'i', arithmetic("shl", 'i', want == 1 ? "255" : "65535", shift), "-1");
        part = arithmetic("or", 'i', arithmetic("and", 'i', old, hole), arithmetic("shl", 'i', part, shift));
        put(index, bitcast('i', {part}, r.cell, 1)[0]);
    }
    const std::string& buffer_handle(int root) {
        auto& r = roots_[root];
        if (r.slot == kNone) unsupported("use of a disabled resource with no binding");
        if (r.handle.empty()) {
            auto& list = r.kind == Root::Sampler ? samplers_ : r.writable ? uavs_ : srvs_;
            r.handle = "%h" + std::to_string(root);
            // The handles are created at the end, when the members of
            // argument buffers have their registers.
            if (!options_.wave_size)
                declarations_["createHandle"] = "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1\n";
            r.range_id = int(list.size());
            list.push_back(root);
            if (r.kind == Root::Buffer) uses_raw_ = true;
            if (r.writable) uses_uav_ = true;
        }
        return r.handle;
    }
    std::string handle(int root) { return "%dx.types.Handle " + buffer_handle(root); }
    // The handle of the texture or sampler a value refers to: for an element of
    // a resource array, one made for that element where it is used.
    std::string handle(const Value& v, int root) {
        // The range handle already addresses element zero.
        if (v.root != root || (v.dynamic.empty() && !v.offset) || !resource_arrays_.contains(root)) return handle(root);
        buffer_handle(root); // declares the range
        auto& r = roots_[root];
        std::string index;
        // An index past the array is undefined in Metal; keep it inside the range.
        if (v.dynamic.empty()) index = str(v.offset);
        else index = binary_op(40, 'i', v.dynamic, str(int64_t(r.range) - 1));
        const auto name = "%e" + str(int64_t(element_handles_.size()));
        const auto marker = "@@element" + str(int64_t(element_handles_.size())) + "@@";
        element_handles_.push_back({marker, name, root, index});
        line(marker);
        return "%dx.types.Handle " + name;
    }
    // Turns the element number into the register; returns what computes it.
    std::string element_register(ElementHandle& e) {
        const auto slot = int64_t(roots_[e.root].slot);
        if (literal(e.index)) e.index = str(std::stoll(e.index) + slot);
        else if (slot) {
            const auto text = "  " + e.name + ".r = add i32 " + e.index + ", " + str(slot) + "\n";
            e.index = e.name + ".r";
            return text;
        }
        return {};
    }
    std::string result_type(char code) {
        const std::string type = std::string("%dx.types.ResRet.") + overload(code);
        auto& definition = types_[type];
        if (definition.empty()) {
            const std::string e = ll(code);
            definition = type + " = type { " + e + ", " + e + ", " + e + ", " + e + ", i32 }\n";
        }
        return type;
    }
    std::vector<std::string> load(const Value& p, uint32_t type) {
        std::vector<Leaf> list;
        (has_pointer(type) ? unsupported("buffer load of an aggregate with pointers") : leaves(type, 0, list));
        if (!p.buffers.empty()) {
            // Read from each buffer the pointer may be into and keep the one
            // taken: a view returns zero past its end, so the others are safe.
            std::vector<std::string> out;
            for (size_t k = p.buffers.size(); k-- > 0;) {
                Value one = p;
                one.buffers.clear();
                one.which.clear();
                one.root = p.buffers[k];
                auto item = load(one, type);
                if (out.empty()) { out = std::move(item); continue; }
                const auto taken = compare("eq", 'i', p.which, str(int64_t(k)));
                for (size_t n = 0; n < out.size(); ++n) out[n] = select(list[n].code, taken, item[n], out[n]);
            }
            return out;
        }
        const auto kind = memory(p).kind;
        std::vector<std::string> out;
        if (kind == Root::Array) {
            const Root& r = memory(p);
            if (r.constant && p.dynamic.empty() && !r.image.empty()) { // a constant at a static offset
                for (const auto& leaf : list) {
                    const auto where = uint64_t(p.offset) + leaf.offset;
                    if (p.offset < 0 || where + scalar_size(leaf.code) > r.image.size()) unsupported("constant load out of bounds");
                    uint64_t bits = 0;
                    std::memcpy(&bits, r.image.data() + where, scalar_size(leaf.code));
                    out.push_back(bits_literal(leaf.code, bits));
                }
                return out;
            }
            const Root copy = r;
            for (const auto& leaf : list) out.push_back(load_array(copy, leaf.code, at(p, leaf.offset)));
            return out;
        }
        if (kind != Root::Buffer) unsupported("load from a texture or sampler");
        for (size_t i = 0; i < list.size();) {
            const char c = list[i].code;
            if (c == 'c') {
                const auto offset = buffer_at(p, list[i++].offset);
                const auto word = raw_load('i', p.root, mask(offset, ~3u), 1)[0];
                const auto shift = multiply(mask(offset, 3), 8);
                out.push_back(mask(literal(shift) ? shift_right(word, unsigned(std::stoll(shift))) : arithmetic("lshr", 'i', word, shift), 255));
                continue;
            }
            if (c == 'b') unsupported("boolean in a buffer");
            if (c == 'l') {
                need_int64();
                const auto words = raw_load('i', p.root, buffer_at(p, list[i++].offset), 2);
                out.push_back(bitcast('i', words, 'l', 1)[0]);
                continue;
            }
            size_t n = 1;
            while (n < 4 && i + n < list.size() && list[i + n].code == c && list[i + n].offset == list[i].offset + n * scalar_size(c)) ++n;
            auto part = raw_load(c, p.root, buffer_at(p, list[i].offset), unsigned(n));
            out.insert(out.end(), part.begin(), part.end());
            i += n;
        }
        return out;
    }
    std::vector<std::string> raw_load(char c, int root, const std::string& offset, unsigned count) {
        const auto type = result_type(c);
        const auto r = op((std::string("rawBufferLoad.") + overload(c)).c_str(), type, 139, Reads, handle(root) + ", i32 " + offset +
                          ", i32 undef, i8 " + str((1 << count) - 1) + ", i32 " + str(scalar_size(c)));
        std::vector<std::string> out;
        for (unsigned i = 0; i < count; ++i) out.push_back(emit("extractvalue " + type + " " + r + ", " + str(i)));
        return out;
    }
    void store(const Value& p, uint32_t type, const std::vector<std::string>& v) {
        std::vector<Leaf> list;
        (has_pointer(type) ? unsupported("buffer store of an aggregate with pointers") : leaves(type, 0, list));
        if (memory(p).kind == Root::Array) {
            const Root r = memory(p);
            for (size_t i = 0; i < list.size(); ++i) store_array(r, list[i].code, at(p, list[i].offset), v[i]);
            return;
        }
        if (memory(p).kind != Root::Buffer || !memory(p).writable) unsupported("store into read-only memory");
        for (size_t i = 0; i < list.size();) {
            const char c = list[i].code;
            if (c == 'c') {
                // Neighbouring bytes may be written by other threads.
                const auto offset = buffer_at(p, list[i].offset);
                const auto word = mask(offset, ~3u), shift = multiply(mask(offset, 3), 8);
                const auto hole = arithmetic("xor", 'i', arithmetic("shl", 'i', "255", shift), "-1");
                atomic_buffer(1, p.root, word, hole);
                atomic_buffer(2, p.root, word, arithmetic("shl", 'i', v[i], shift));
                ++i;
                continue;
            }
            if (c == 'b') unsupported("buffer store type");
            if (c == 'l') {
                // SM 6.2 raw buffers operate on 32-bit words.
                const auto words = bitcast('l', {v[i]}, 'i', 2);
                op("rawBufferStore.i32", "void", 140, Writes, handle(p.root) + ", i32 " + buffer_at(p, list[i].offset) +
                   ", i32 undef, i32 " + words[0] + ", i32 " + words[1] + ", i32 undef, i32 undef, i8 3, i32 4");
                ++i;
                continue;
            }
            size_t n = 1;
            while (n < 4 && i + n < list.size() && list[i + n].code == c && list[i + n].offset == list[i].offset + n * scalar_size(c)) ++n;
            std::string arguments = handle(p.root) + ", i32 " + buffer_at(p, list[i].offset) + ", i32 undef";
            for (size_t k = 0; k < 4; ++k) arguments += ", " + typed(c, k < n ? v[i + k] : "undef");
            op((std::string("rawBufferStore.") + overload(c)).c_str(), "void", 140, Writes,
               arguments + ", i8 " + str((1 << n) - 1) + ", i32 " + str(scalar_size(c)));
            i += n;
        }
    }
    std::string atomic_buffer(int operation, int root, const std::string& offset, const std::string& v) {
        if (!roots_[root].writable) unsupported("atomic on a read-only buffer");
        return op("atomicBinOp.i32", "i32", 78, Writes, handle(root) + ", i32 " + str(operation) + ", i32 " + offset +
                  ", i32 undef, i32 undef, i32 " + v);
    }
    std::string atomic(const Value& p, const std::string& operation, std::string v) {
        // D3D12_ATOMIC_OP order of dx.op.atomicBinOp, and the LLVM atomicrmw names.
        static const std::pair<const char*, const char*> names[] = {{"add", "add"}, {"and", "and"}, {"or", "or"}, {"xor", "xor"},
            {"min.s", "min"}, {"max.s", "max"}, {"min.u", "umin"}, {"max.u", "umax"}, {"xchg", "xchg"}};
        std::string key = operation;
        if (key.starts_with("sub")) { v = literal(v) ? str(-int32_t(std::stoll(v))) : arithmetic("sub", 'i', "0", v); key = "add"; }
        if (key.starts_with("add")) key = "add";
        for (int i = 0; i < 9; ++i) {
            if (key != names[i].first) continue;
            if (memory(p).kind == Root::Buffer) return atomic_buffer(i, p.root, buffer_at(p), v);
            const Root r = memory(p);
            if (r.kind != Root::Array || scalar_size(r.cell) != 4 || r.cell == 'f') unsupported("atomic memory object");
            return emit(std::string("atomicrmw ") + names[i].second + " " +
                        cell_pointer(r, shift_right(at(p), 2)) + ", i32 " + v + " seq_cst");
        }
        unsupported("atomic operation " + operation);
    }

    // --- textures ---
    static TextureShape shape_of(const std::string& type) {
        // DXIL resource kinds: 1D 1, 2D 2, 2DMS 3, 3D 4, Cube 5, 1DArray 6, 2DArray 7, 2DMSArray 8, CubeArray 9, TypedBuffer 10.
        static const std::map<std::string, TextureShape> shapes = {
            {"texture1d", {1, 1, 1}}, {"texture1d_array", {6, 1, 1, true}}, {"texture2d", {2, 2, 2}}, {"depth2d", {2, 2, 2}},
            {"texture2d_array", {7, 2, 2, true}}, {"depth2d_array", {7, 2, 2, true}}, {"texture3d", {4, 3, 3}},
            {"texturecube", {5, 3, 0}}, {"depthcube", {5, 3, 0}}, {"texturecube_array", {9, 3, 0, true}}, {"depthcube_array", {9, 3, 0, true}},
            {"texture2d_ms", {3, 2, 2, false, true}}, {"depth2d_ms", {3, 2, 2, false, true}},
            {"texture2d_ms_array", {8, 2, 2, true, true}}, {"texture_buffer", {10, 1, 0}}};
        const auto it = shapes.find(type.substr(0, type.find('<')));
        if (it == shapes.end()) unsupported("texture type " + type);
        return it->second;
    }
    // HLSL has no writable cube: a UAV of one is a 2D array of faces, six for
    // each cube in Metal's order, which is D3D's (+X, -X, +Y, -Y, +Z, -Z).
    static TextureShape writable_shape(TextureShape s) {
        if (s.kind == 5 || s.kind == 9) s = {7, 2, 0, s.array, false, true};
        return s;
    }
    std::string coordinates(const TextureShape& s, const std::vector<std::string>& c, const std::string& array) {
        std::vector<std::string> list(c.begin(), c.begin() + s.coordinates);
        if (s.array) list.push_back(convert('i', false, array, 'f', false));
        std::string text;
        for (size_t i = 0; i < 4; ++i) text += ", float " + (i < list.size() ? list[i] : "undef");
        return text;
    }
    std::string sample_offsets(const TextureShape& s, const std::vector<std::string>& offset, unsigned count = 3) {
        std::string text;
        for (unsigned i = 0; i < count; ++i) {
            // Shader model 6.7 programmable offsets (AdvancedTextureOps) take
            // a value instead of an immediate; like Metal's they are texels
            // of the sampled level in [-8, 7].
            if (i < s.offsets && i < offset.size() && !literal(offset[i])) {
                if (!options_.advanced_texture_ops)
                    unsupported("dynamic sample offset requires D3D12 AdvancedTextureOps and shader model 6.7");
                out_.shader_minor = 7;
                programmable_offsets_ = true;
            }
            text += ", i32 " + (i < s.offsets ? (i < offset.size() ? offset[i] : "0") : "undef");
        }
        return text;
    }
    bool srgb_capable(const Root& texture) const {
        return out_.stage == 'c' && texture.kind == Root::Texture && texture.component == 'f' &&
               texture.writable && texture.shape.kind != 10 && texture.slot < 128 && texture.group < 0;
    }
    std::string srgb_bound(const Root& texture, const Value& v) {
        // One bit per bound UAV. Match the descriptor index, including
        // arrays that straddle a 32-slot word boundary.
        if (texture.range == 1 || v.dynamic.empty()) {
            const unsigned slot = texture.slot + (texture.range == 1 ? 0 : unsigned(v.offset));
            return compare("ne", 'i', mask(constant_word(4 + slot / 32, 8), 1u << (slot % 32)), "0");
        }
        const auto slot = add(str(texture.slot), binary_op(40, 'i', v.dynamic, str(texture.range - 1)));
        auto word = constant_word(4 + texture.slot / 32, 8);
        for (unsigned w = texture.slot / 32 + 1; w <= (texture.slot + texture.range - 1) / 32; ++w)
            word = select('i', compare("uge", 'i', slot, str(w * 32)), constant_word(4 + w, 8), word);
        return compare("ne", 'i', mask(arithmetic("lshr", 'i', word, mask(slot, 31)), 1), "0");
    }
    // IEC 61966-2-1. D3D12 typed UAVs expose encoded bytes as UNORM.
    // Apply the transfer to RGB at the load/store, leaving alpha linear.
    std::string srgb_channel(const std::string& x, const std::string& bound, bool encode) {
        const auto n = [](double v) { return number('f', v); };
        const auto base = encode ? x : arithmetic("fdiv", 'f', arithmetic("fadd", 'f', x, n(0.055)), n(1.055));
        auto power = unary(21, 'f', arithmetic("fmul", 'f', unary(23, 'f', base), n(encode ? 1.0 / 2.4 : 2.4)));
        if (encode) power = arithmetic("fsub", 'f', arithmetic("fmul", 'f', power, n(1.055)), n(0.055));
        const auto low = arithmetic(encode ? "fmul" : "fdiv", 'f', x, n(12.92));
        const auto linear = compare("ole", 'f', x, n(encode ? 0.0031308 : 0.04045));
        return select('f', bound, select('f', linear, low, power), x);
    }
    Value texture_result(const std::string& type, const std::string& r, char component, uint32_t wanted, const std::string& srgb = {}) {
        // The last element of a newer { vector, i8 } result is the sparse residency.
        uint32_t t = wanted;
        const bool residency = m_.types.at(t).kind == Type::Struct;
        if (residency) t = m_.types[t].members.at(0);
        const char to = code(t);
        Value v;
        for (uint64_t i = 0; i < lanes(t); ++i) {
            auto x = emit("extractvalue " + type + " " + r + ", " + str(int64_t(i)));
            if (i < 3 && !srgb.empty()) x = srgb_channel(x, srgb, false);
            v.c.push_back(convert(component, true, x, to, true));
        }
        if (residency) v.c.push_back("1");
        return v;
    }
    // A texture call through a run-time choice of resources: make it with each
    // of them and keep the result of the one picked. Every call runs, in the
    // same control flow, so derivatives are those of the single call.
    Value chosen_call(const std::string& full, const std::string& name, const Instruction& i, const std::vector<Value>& a,
                      const std::vector<uint32_t>& types, size_t which) {
        if (name.starts_with("write_")) unsupported("write into a texture picked at run time");
        const auto& chosen = a[which];
        std::vector<Leaf> list; // the texel, and the residency of a { vector, i8 } result
        leaves(i.type, 0, list);
        Value result;
        for (size_t k = 0; k < chosen.choices.size(); ++k) {
            auto args = a;
            args[which] = Value{};
            args[which].root = chosen.choices[k];
            const auto one = texture_call(full, name, i, args, types);
            if (k == 0) { result = one; continue; }
            const auto picked = compare("eq", 'i', chosen.dynamic, str(int64_t(k)));
            for (size_t c = 0; c < result.c.size(); ++c)
                if (one.c.at(c) != result.c[c]) result.c[c] = select(list.at(c).code, picked, one.c[c], result.c[c]);
        }
        return result;
    }
    Value texture_call(const std::string& full, const std::string& name, const Instruction& i, const std::vector<Value>& a,
                       const std::vector<uint32_t>& types) {
        if (!a.at(0).choices.empty()) return chosen_call(full, name, i, a, types, 0);
        if (name.starts_with("is_null_texture")) return {{memory(a[0]).null_texture ? "true" : "false"}}; // of a choice
        const auto& texture_root = memory(a.at(0));
        if (texture_root.kind != Root::Texture) unsupported(full + " without a texture argument");
        if (texture_root.null_texture) {
            if (name.starts_with("write_")) return {};
            if (name.starts_with("get_")) return {{"0"}};
            return zero(i.type);
        }
        const int root = a[0].root;
        const TextureShape s = texture_root.shape;
        const char component = texture_root.component == 'f' ? 'f' : 'i';
        const bool writable = texture_root.writable;
        size_t next = 1;
        const auto scalar = [&](size_t index) { return a.at(index).c.at(0); };
        const auto with = [&](const char* function) { return std::string(function) + "." + overload(component); };
        const bool depth = name.find("_depth_") != std::string::npos;
        if (name.starts_with("read_") || name.starts_with("write_")) {
            const bool writes = name[0] == 'w';
            if (depth) { // the i32 1 of every depth texture call, as below
                if (writes || m_.types.at(types.at(next)).kind != Type::Int || scalar(next) != "1") unsupported(full);
                ++next;
            }
            if (writes && !writable) unsupported("write into a read-only texture");
            std::vector<std::string> c;
            const char coordinate = code(types.at(next));
            for (const auto& x : a.at(next).c) c.push_back(to_i32(coordinate, x, false));
            ++next;
            if (c.size() != s.coordinates) unsupported(full + " coordinates");
            const auto slice = [&] { const auto x = to_i32(code(types.at(next)), scalar(next), false); ++next; return x; };
            if (s.faces) { // the face, then the cube of an array
                auto face = slice();
                c.push_back(s.array ? add(multiply(slice(), 6), face) : face);
            } else if (s.array) c.push_back(slice());
            std::string position;
            for (size_t k = 0; k < 3; ++k) position += ", i32 " + (k < c.size() ? c[k] : "undef");
            const auto srgb = srgb_capable(texture_root) ? srgb_bound(texture_root, a[0]) : std::string{};
            if (writes) {
                const char from = code(types.at(next));
                auto v = a.at(next++).c;
                const auto at = next < a.size() && s.kind != 10 ? to_i32(code(types.at(next)), scalar(next), false) : std::string("0");
                std::string values;
                for (size_t k = 0; k < 4; ++k) {
                    auto x = k < v.size() ? convert(from, true, v[k], component, true) : bits_literal(component, 0);
                    if (k < 3 && !srgb.empty()) x = srgb_channel(x, srgb, true);
                    values += ", " + typed(component, x);
                }
                op(with("textureStore").c_str(), "void", 67, Writes, level_handle(a[0], root, at) + position + values + ", i8 15");
                return {};
            }
            std::string level = s.kind == 10 ? "undef" : "0";
            if (s.kind != 10 && next < a.size()) level = to_i32(code(types.at(next)), scalar(next), false);
            std::string texture = s.kind == 10 ? handle(a[0], root) : std::string();
            if (writable) {
                loads_uav_ = true;
                if (s.kind != 10) texture = level_handle(a[0], root, level);
                level = "undef";
            } else if (s.kind != 10) texture = handle(a[0], root);
            const auto type = result_type(component);
            const auto r = s.kind == 10
                ? op(with("bufferLoad").c_str(), type, 68, Reads, texture + ", i32 " + c[0] + ", i32 undef")
                : op(with("textureLoad").c_str(), type, 66, Reads, texture + ", i32 " + level + position + ", i32 undef, i32 undef, i32 undef");
            return texture_result(type, r, component, i.type, srgb);
        }
        if (name.starts_with("get_")) {
            const bool levels = name.starts_with("get_num_mip"), has_level = a.size() > 1 && !s.samples;
            types_["%dx.types.Dimensions"] = "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n";
            const auto at = has_level && s.kind != 10 ? to_i32(code(types.at(1)), scalar(1), false) : std::string("0");
            if (writable && levels) unsupported(full + " of a writable texture");
            const auto r = op("getDimensions", "%dx.types.Dimensions", 72, Reads, (writable ? level_handle(a[0], root, at) : handle(a[0], root)) + ", i32 " +
                              (writable || s.samples || s.kind == 10 ? "undef" : at));
            int field = name.starts_with("get_width") ? 0 : name.starts_with("get_height") ? 1 : name.starts_with("get_depth") ? 2 :
                        name.starts_with("get_array_size") ? int(s.coordinates == 3 ? 2 : s.coordinates) :
                        levels || name.starts_with("get_num_samples") ? 3 : -1;
            if (field < 0) unsupported(full);
            const auto size = emit("extractvalue %dx.types.Dimensions " + r + ", " + str(field));
            return {{s.faces && field == 2 ? emit("udiv i32 " + size + ", 6") : size}};
        }
        if (writable) unsupported("sampling of a writable texture");
        if (!a.at(next).choices.empty()) return chosen_call(full, name, i, a, types, next);
        bool pixel = false;
        const Value sampler_value = a.at(next);
        int sampler = sampler_root(a.at(next++), full, pixel);
        const bool grad = name.find("_grad") != std::string::npos, gather = name.starts_with("gather_");
        const bool compares = name.starts_with("sample_compare_");
        if (!gather && !name.starts_with("sample_")) unsupported(full);
        // compare_func takes part only in sample_compare and gather_compare (Metal
        // Shading Language, sampler state): other calls use the state without it.
        if (!compares && roots_[sampler].comparison && !roots_[sampler].sampler_state.empty()) {
            auto terms = roots_[sampler].sampler_state;
            terms.erase(terms.find(", compare_func::"));
            sampler = constant_sampler_terms_root(terms, roots_[sampler].pixel, false);
        }
        // No integer format can be filtered (Metal Feature Set Tables), yet Apps
        // sample them with a linear state (KSENv12ToRgba16bitFragMain of Kwaiying
        // reads the planes of a ten bit picture so). It takes the nearest texel
        // here, as sampler_descriptors has it for a sampler argument.
        if (component != 'f' && !gather && roots_[sampler].sampler_state.find("filter::linear") != std::string::npos) {
            auto terms = roots_[sampler].sampler_state;
            for (size_t at; (at = terms.find("filter::linear")) != std::string::npos;) terms.replace(at, 14, "filter::nearest");
            sampler = constant_sampler_terms_root(terms, roots_[sampler].pixel, roots_[sampler].comparison);
        }
        if (component == 'f') roots_[sampler].float_sampler = true;
        if (depth) {
            // Depth textures have an i32 1 here (seen with sample_compare_depth_2d).
            if (m_.types.at(types.at(next)).kind != Type::Int || scalar(next) != "1") unsupported(full);
            ++next;
        }
        std::vector<std::string> position;
        for (const auto& x : a.at(next).c) position.push_back(convert(code(types[next]), true, x, 'f', true));
        ++next;
        if (position.size() != s.coordinates) unsupported(full + " coordinates");
        if (pixel) {
            // coord::pixel: texel coordinates of level 0 (Metal Shading Language
            // §2.10 restricts them to 1D/2D textures without arrays or mipmaps).
            // D3D12 samplers only take normalized coordinates.
            // A gather takes the four texels around the same normalized point.
            // Apple's compiler also accepts them for a 3D texture (21D61
            // MetalFilter cubeColorConvertFrag): texels of level 0 in each of
            // the three dimensions, normalized the same way; and for arrays
            // (21D61 MPSNeuralNetwork), whose slice is no coordinate.
            if ((s.kind != 1 && s.kind != 2 && s.kind != 4 && s.kind != 6 && s.kind != 7) || compares) unsupported(full + " with pixel coordinates");
            types_["%dx.types.Dimensions"] = "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n";
            const auto size = op("getDimensions", "%dx.types.Dimensions", 72, Reads, handle(a[0], root) + ", i32 0");
            for (size_t k = 0; k < position.size(); ++k) {
                const auto extent = convert('i', false, emit("extractvalue %dx.types.Dimensions " + size + ", " + str(int64_t(k))), 'f', true);
                // An integer pixel coordinate is on the lower boundary
                // of a nearest texel. Normalization (e.g. 7/24) can move
                // it to the preceding one. Sample its centre instead.
                if (!gather && roots_[sampler].pixel &&
                    roots_[sampler].sampler_state.find("min_filter::nearest, mag_filter::nearest") != std::string::npos)
                    position[k] = arithmetic("fadd", 'f', unary(27, 'f', position[k]), number('f', 0.5));
                position[k] = arithmetic("fdiv", 'f', position[k], extent);
            }
        }
        std::string array;
        if (s.array) array = to_i32(code(types.at(next)), scalar(next), false), ++next;
        const auto where = coordinates(s, position, array);
        std::string reference;
        if (compares) reference = convert(code(types.at(next)), true, scalar(next), 'f', true), ++next;
        std::vector<std::string> dx, dy;
        if (grad) {
            dx = a.at(next).c;
            dy = a.at(next + 1).c;
            next += 2;
            // Newer AIR sample_texture_2d_grad signatures place an optional
            // float between the two derivatives and the offset-present bit.
            // Zero is the verified default. Keep other values explicit until
            // their meaning is confirmed against a non-default Metal input.
            if (next < a.size() && m_.types.at(types[next]).kind == Type::Float) {
                if (scalar(next) != float_literal(0)) unsupported(full + " nonzero gradient option");
                ++next;
            }
        }
        std::vector<std::string> offset;
        if (s.offsets) {
            if (m_.types.at(types.at(next)).kind != Type::Int || m_.types[types[next]].bits != 1) unsupported(full + " arguments");
            ++next; // whether an offset was written in the source
            offset = a.at(next++).c;
        }
        const auto type = result_type(component);
        const auto head = handle(a[0], root) + ", " + handle(sampler_value, sampler) + where;
        if (gather) {
            // A depth texture has one component; its last argument is the access.
            const auto channel = next < a.size() && !depth ? scalar(next) : std::string("0");
            return texture_result(type, op(with("textureGather").c_str(), type, 73, Reads, head + sample_offsets(s, offset, 2) +
                                           ", i32 " + channel), component, i.type);
        }
        if (component != 'f') {
            // Integer textures are sampled with point filtering and without a
            // border (as sampler_descriptors requires of a sampler argument).
            if (const auto& state = roots_[sampler].sampler_state; state.find("clamp_to_zero") != std::string::npos)
                unsupported("integer texture sampling with constexpr sampler " + state);
            if (!options_.advanced_texture_ops) unsupported("integer texture sampling requires D3D12 AdvancedTextureOps and shader model 6.7");
            if (compares || depth) unsupported("integer texture comparison");
            roots_[sampler].integer_sampler = true;
            out_.shader_minor = 7;
        }
        // SampleCmpLevel (shader model 6.7 AdvancedTextureOps); HLSL compares
        // with a bias or gradients only from 6.8 on.
        const auto compare_at = [&](const std::string& level) {
            if (!options_.advanced_texture_ops) unsupported(full + " at a level requires D3D12 AdvancedTextureOps and shader model 6.7");
            out_.shader_minor = 7;
            programmable_offsets_ = true;
            return texture_result(type, op("sampleCmpLevel.f32", type, 224, Reads, head + sample_offsets(s, offset) + ", float " + reference +
                                           ", float " + level), 'f', i.type);
        };
        if (compares) {
            // A constexpr sampler compares only with its own compare_func.
            if (!roots_[sampler].sampler_state.empty() && !roots_[sampler].comparison) unsupported(full + " with a constexpr sampler without compare_func");
            roots_[sampler].comparison = true;
        }
        if (grad && compares) return compare_at(gradient_level(s, handle(a[0], root), position, dx, dy));
        if (grad) {
            std::string slopes;
            for (const auto* d : {&dx, &dy}) for (size_t k = 0; k < 3; ++k) slopes += ", float " + (k < d->size() ? (*d)[k] : "undef");
            return texture_result(type, op(with("sampleGrad").c_str(), type, 63, Reads, head + sample_offsets(s, offset) + slopes + ", float undef"), component, i.type);
        }
        if (next + 1 >= a.size()) unsupported(full + " arguments");
        const auto is_level = scalar(next);
        const auto amount = convert(code(types[next + 1]), true, scalar(next + 1), 'f', true);
        next += 2;
        if (!literal(is_level)) unsupported("dynamic level selection");
        // A minimum LOD clamp follows in newer language versions.
        std::string clamp = "undef";
        if (next < a.size() && m_.types.at(types[next]).kind == Type::Float && scalar(next) != float_literal(0)) clamp = scalar(next);
        const auto offsets = sample_offsets(s, offset);
        if (compares) {
            if (amount != float_literal(0) && (is_level == "true" || out_.stage != 'p')) return compare_at(amount);
            if (amount != float_literal(0)) { // a bias
                std::vector<std::string> along, down;
                for (const auto& x : position) along.push_back(unary(83, 'f', x)), down.push_back(unary(84, 'f', x));
                return compare_at(fast("fadd", 'f', gradient_level(s, handle(a[0], root), position, along, down), amount));
            }
            if (is_level == "true" || out_.stage != 'p')
                return texture_result(type, op("sampleCmpLevelZero.f32", type, 65, Reads, head + offsets + ", float " + reference), 'f', i.type);
            return texture_result(type, op("sampleCmp.f32", type, 64, Reads, head + offsets + ", float " + reference + ", float " + clamp), 'f', i.type);
        }
        // Only fragment functions have derivatives. Elsewhere Metal selects the base level.
        if (is_level == "true" || out_.stage != 'p')
            return texture_result(type, op(with("sampleLevel").c_str(), type, 62, Reads, head + offsets + ", float " + amount), component, i.type);
        if (amount == float_literal(0))
            return texture_result(type, op(with("sample").c_str(), type, 60, Reads, head + offsets + ", float " + clamp), component, i.type);
        return texture_result(type, op(with("sampleBias").c_str(), type, 61, Reads, head + offsets + ", float " + amount + ", float " + clamp), component, i.type);
    }

    // The level of detail of a sample at `position` with these derivatives: the
    // longer of the two in texels of level 0. A cube's are those of the
    // coordinates on the face of the direction, which divide by the major axis.
    std::string gradient_level(const TextureShape& s, const std::string& texture, const std::vector<std::string>& position,
                               std::vector<std::string> dx, std::vector<std::string> dy) {
        types_["%dx.types.Dimensions"] = "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n";
        const auto size = op("getDimensions", "%dx.types.Dimensions", 72, Reads, texture + ", i32 0");
        const auto extent = [&](size_t k) { return convert('i', false, emit("extractvalue %dx.types.Dimensions " + size + ", " + str(int64_t(k))), 'f', true); };
        const bool cube = s.kind == 5 || s.kind == 9;
        if (cube) {
            std::vector<std::string> length;
            for (const auto& x : position) length.push_back(unary(6, 'f', x));
            const auto first = emit("and i1 " + compare("oge", 'f', length[0], length[1]) + ", " + compare("oge", 'f', length[0], length[2]));
            const auto second = compare("oge", 'f', length[1], length[2]);
            const auto major = [&](const std::vector<std::string>& v) { return select('f', first, v[0], select('f', second, v[1], v[2])); };
            const auto axis = major(position), square = fast("fmul", 'f', number('f', 2), fast("fmul", 'f', axis, axis));
            for (auto* d : {&dx, &dy}) {
                const auto along = major(*d);
                for (size_t k = 0; k < 3; ++k) // 0 for the major axis itself
                    (*d)[k] = fast("fdiv", 'f', fast("fsub", 'f', fast("fmul", 'f', (*d)[k], axis), fast("fmul", 'f', position[k], along)), square);
            }
        }
        std::vector<std::string> squares;
        for (const auto* d : {&dx, &dy}) {
            std::string sum;
            for (size_t k = 0; k < position.size(); ++k) {
                const auto texels = fast("fmul", 'f', (*d)[k], extent(cube ? 0 : k)), part = fast("fmul", 'f', texels, texels);
                sum = sum.empty() ? part : fast("fadd", 'f', sum, part);
            }
            squares.push_back(sum);
        }
        return fast("fmul", 'f', number('f', 0.5), unary(23, 'f', binary_op(35, 'f', squares[0], squares[1])));
    }

    // --- intrinsics ---
    std::string fma(char code, const std::string& a, const std::string& b, const std::string& c) {
        auto result = op((std::string("tertiary.") + overload(code)).c_str(), ll(code), 46, Pure, typed(code, a) + ", " + typed(code, b) + ", " + typed(code, c));
        // A call without the fast flags may not be split or regrouped: dxc says so of HLSL's `precise`. The Metal compiler
        // makes such calls of what leads to an invariant position (MTLCompileOptions.preserveInvariance).
        if (exact_) code_.back().insert(code_.back().size() - 1, ", !dx.precise " + node("!{i32 1}"));
        return result;
    }
    bool has_matrices_ = false;
    bool exact_ = false; // the call being translated has no fast flags
    std::string fast(const char* operation, char code, const std::string& x, const std::string& y) {
        return emit(std::string(operation) + " fast " + ll(code) + " " + x + ", " + y);
    }
    std::string select(char code, const std::string& condition, const std::string& x, const std::string& y) {
        if (condition == "true") return x;
        if (condition == "false") return y;
        return emit("select i1 " + condition + ", " + typed(code, x) + ", " + typed(code, y));
    }
    std::string compare(const char* predicate, char code, const std::string& x, const std::string& y) {
        const auto a = int_literal(code, x), b = int_literal(code, y);
        if (a && b) {
            const unsigned w = int_width(code);
            const uint64_t m = UINT64_MAX >> (64 - w), ua = uint64_t(*a) & m, ub = uint64_t(*b) & m;
            const int64_t sa = int64_t(ua << (64 - w)) >> (64 - w), sb = int64_t(ub << (64 - w)) >> (64 - w);
            const std::string_view p = predicate;
            const bool r = p == "eq" ? ua == ub : p == "ne" ? ua != ub : p == "ugt" ? ua > ub : p == "uge" ? ua >= ub :
                           p == "ult" ? ua < ub : p == "ule" ? ua <= ub : p == "sgt" ? sa > sb : p == "sge" ? sa >= sb :
                           p == "slt" ? sa < sb : sa <= sb;
            return r ? "true" : "false";
        }
        return emit(std::string(is_float(code) ? "fcmp " : "icmp ") + predicate + " " + ll(code) + " " + x + ", " + y);
    }
    std::string clamp(char c, const std::string& x, const std::string& low, const std::string& high) {
        if (low == number(c, 0) && high == number(c, 1)) return unary(7, c, x);
        return binary_op(36, c, binary_op(35, c, x, low), high);
    }
    // One lane of a component-wise floating point function. Empty when unknown.
    std::string math(const std::string& f, char c, const std::vector<std::string>& a) {
        static const std::map<std::string, int> direct = {{"fabs", 6}, {"abs", 6}, {"saturate", 7}, {"cos", 12}, {"sin", 13}, {"tan", 14},
            {"acos", 15}, {"asin", 16}, {"atan", 17}, {"cosh", 18}, {"sinh", 19}, {"tanh", 20}, {"exp2", 21}, {"fract", 22}, {"log2", 23},
            {"sqrt", 24}, {"rsqrt", 25}, {"rint", 26}, {"floor", 27}, {"ceil", 28}, {"trunc", 29}};
        const auto n = [&](double v) { return number(c, v); };
        if (a.size() == 1) {
            const auto& x = a[0];
            if (auto it = direct.find(f); it != direct.end()) return unary(it->second, c, x);
            if (f == "exp") return unary(21, c, fast("fmul", c, x, n(1.4426950408889634)));
            if (f == "exp10") return unary(21, c, fast("fmul", c, x, n(3.3219280948873623)));
            if (f == "log") return fast("fmul", c, unary(23, c, x), n(0.6931471805599453));
            if (f == "log10") return fast("fmul", c, unary(23, c, x), n(0.30102999566398120));
            // Inverse hyperbolic functions through the natural logarithm.
            const auto ln = [&](const std::string& v) { return fast("fmul", c, unary(23, c, v), n(0.6931471805599453)); };
            if (f == "asinh") {
                const auto magnitude = unary(6, c, x);
                const auto r = ln(fast("fadd", c, magnitude, unary(24, c, fast("fadd", c, fast("fmul", c, x, x), n(1)))));
                return select(c, compare("olt", c, x, n(0)), arithmetic("fsub", c, n(-0.0), r), r);
            }
            if (f == "acosh") return ln(fast("fadd", c, x, unary(24, c, fast("fsub", c, fast("fmul", c, x, x), n(1)))));
            if (f == "atanh") return fast("fmul", c, n(0.5), ln(fast("fdiv", c, fast("fadd", c, n(1), x), fast("fsub", c, n(1), x))));
            if (f == "sign") {
                const auto above = compare("ogt", c, x, n(0)), below = compare("olt", c, x, n(0));
                return select(c, above, n(1), select(c, below, n(-1), n(0)));
            }
            // Metal Shading Language table 6.3: the sine of pi times x.
            if (f == "sinpi" || f == "cospi" || f == "tanpi")
                return unary(f == "cospi" ? 12 : f == "sinpi" ? 13 : 14, c, fast("fmul", c, x, n(3.14159265358979323846)));
            if (f == "round") { // halfway cases away from zero
                const auto r = unary(29, c, arithmetic("fadd", c, unary(6, c, x), n(0.5)));
                return select(c, compare("olt", c, x, n(0)), arithmetic("fsub", c, n(-0.0), r), r);
            }
        } else if (a.size() == 2) {
            const auto &x = a[0], &y = a[1];
            if (f == "fmax" || f == "max") return binary_op(35, c, x, y);
            if (f == "fmin" || f == "min") return binary_op(36, c, x, y);
            if (f == "pow" || f == "powr") return unary(21, c, fast("fmul", c, y, unary(23, c, x)));
            if (f == "fmod") return emit(std::string("frem fast ") + ll(c) + " " + x + ", " + y);
            // Only the GLSL compiler of the system calls it (GLSL ES 3.00 section 8.3: x - y * floor(x / y)).
            if (f == "mod") return fast("fsub", c, x, fast("fmul", c, y, unary(27, c, fast("fdiv", c, x, y))));
            if (f == "fdim") return select(c, compare("ogt", c, x, y), arithmetic("fsub", c, x, y), n(0));
            if (f == "step") return select(c, compare("olt", c, y, x), n(0), n(1));
            if (f == "copysign") {
                const auto magnitude = unary(6, c, x);
                return select(c, compare("olt", c, y, n(0)), arithmetic("fsub", c, n(-0.0), magnitude), magnitude);
            }
            if (f == "atan2") { // (y, x), quadrant correction as in HLSL
                const auto &py = a[0], &px = a[1];
                const auto base = unary(17, c, fast("fdiv", c, py, px));
                const auto left = compare("olt", c, px, n(0)), zero_x = compare("oeq", c, px, n(0));
                const auto up = compare("oge", c, py, n(0)), down = compare("olt", c, py, n(0));
                auto r = select(c, emit("and i1 " + left + ", " + up), fast("fadd", c, base, n(3.14159265358979)), base);
                r = select(c, emit("and i1 " + left + ", " + down), fast("fadd", c, base, n(-3.14159265358979)), r);
                r = select(c, emit("and i1 " + zero_x + ", " + down), n(-1.5707963267949), r);
                return select(c, emit("and i1 " + zero_x + ", " + up), n(1.5707963267949), r);
            }
        } else if (a.size() == 3) {
            if (f == "clamp") return clamp(c, a[0], a[1], a[2]);
            if (f == "fmin3" || f == "fmax3") return binary_op(f == "fmin3" ? 36 : 35, c, a[0], binary_op(f == "fmin3" ? 36 : 35, c, a[1], a[2]));
            if (f == "fmedian3") // the larger of the smaller of two and the smaller of their larger and the third
                return binary_op(35, c, binary_op(36, c, a[0], a[1]), binary_op(36, c, binary_op(35, c, a[0], a[1]), a[2]));
            if (f == "mix") return fast("fadd", c, a[0], fast("fmul", c, fast("fsub", c, a[1], a[0]), a[2]));
            if (f == "fma" || f == "mad") return fma(c, a[0], a[1], a[2]);
            if (f == "smoothstep") {
                const auto t = unary(7, c, fast("fdiv", c, fast("fsub", c, a[2], a[0]), fast("fsub", c, a[1], a[0])));
                return fast("fmul", c, fast("fmul", c, t, t), fast("fsub", c, n(3), fast("fmul", c, n(2), t)));
            }
        }
        return {};
    }
    // Metal extract_bits(x, offset, bits) and insert_bits(base, insert, offset, bits)
    // on one lane; offset and bits are 32-bit. The field is moved to the top of
    // 32 bits and back, so that a whole word (offset 0, 32 bits) needs no shift
    // by 32. Narrow types are computed in 32 bits (sign- or zero-extended).
    std::string bit_field(bool insert, bool is_signed, char c, const std::vector<std::string>& values,
                          const std::string& offset, const std::string& bits) {
        if (c == 'l') {
            need_int64();
            const auto at = convert('i', false, offset, c, false);
            const auto n = convert('i', false, bits, c, false);
            // Neither zero nor a full-width field should shift by 64.
            const auto down = arithmetic("and", c, arithmetic("sub", c, "64", n), "63");
            const auto up = arithmetic("and", c, arithmetic("sub", c, down, at), "63");
            const auto empty = compare("eq", c, n, "0");
            if (!insert) return select(c, empty, "0", arithmetic(is_signed ? "ashr" : "lshr", c,
                                                                  arithmetic("shl", c, values[0], up), down));
            const auto shift = arithmetic("and", c, at, "63");
            const auto mask = arithmetic("shl", c, arithmetic("lshr", c, "-1", down), shift);
            const auto keep = arithmetic("and", c, values[0], arithmetic("xor", c, mask, "-1"));
            const auto part = arithmetic("and", c, mask, arithmetic("shl", c, values[1], shift));
            return select(c, empty, values[0], arithmetic("or", c, keep, part));
        }
        std::vector<std::string> x;
        for (const auto& v : values) x.push_back(to_i32(c, v, is_signed));
        std::string r;
        if (!insert) {
            const auto up = arithmetic("sub", 'i', arithmetic("sub", 'i', "32", offset), bits);
            const auto field = arithmetic(is_signed ? "ashr" : "lshr", 'i', arithmetic("shl", 'i', x[0], up),
                                          arithmetic("sub", 'i', "32", bits));
            r = select('i', compare("eq", 'i', bits, "0"), "0", field);
        } else {
            const auto ones = select('i', compare("eq", 'i', bits, "32"), "-1",
                                     arithmetic("sub", 'i', arithmetic("shl", 'i', "1", bits), "1"));
            const auto mask = arithmetic("shl", 'i', ones, offset);
            r = arithmetic("or", 'i', arithmetic("and", 'i', x[0], arithmetic("xor", 'i', mask, "-1")),
                           arithmetic("and", 'i', arithmetic("shl", 'i', x[1], offset), mask));
        }
        return from_i32(r, c);
    }
    std::string integer64_math(const std::string& f, bool sign, const std::vector<std::string>& a) {
        need_int64();
        const auto& x = a.at(0);
        const auto bin = [&](const char* op, const std::string& p, const std::string& q) { return arithmetic(op, 'l', p, q); };
        if (f == "popcount" || f == "clz" || f == "ctz" || f == "reverse_bits" || f == "bswap") {
            const auto words = bitcast('l', {x}, 'i', 2);
            const auto lo = integer_math(f, false, 'i', {words[0]}), hi = integer_math(f, false, 'i', {words[1]});
            if (f == "reverse_bits" || f == "bswap") return bitcast('i', {hi, lo}, 'l', 1)[0];
            const auto n = f == "popcount" ? add(lo, hi) :
                f == "clz" ? select('i', compare("eq", 'i', words[1], "0"), add("32", lo), hi) :
                             select('i', compare("eq", 'i', words[0], "0"), add("32", hi), lo);
            return convert('i', false, n, 'l', false);
        }
        if (f == "abs") return sign ? select('l', compare("slt", 'l', x, "0"), bin("sub", "0", x), x) : x;
        if (a.size() < 2) return {};
        const auto& y = a[1];
        const auto extreme = [&](bool min, const std::string& p, const std::string& q) {
            return select('l', compare(sign ? "slt" : "ult", 'l', p, q), min ? p : q, min ? q : p);
        };
        if (f == "min" || f == "max") return extreme(f == "min", x, y);
        if (f == "clamp") return extreme(true, extreme(false, x, y), a.at(2));
        if (f == "abs_diff") return bin("sub", extreme(false, x, y), extreme(true, x, y));
        if (f == "hadd" || f == "rhadd") {
            const auto half = bin(sign ? "ashr" : "lshr", bin("xor", x, y), "1");
            return f == "hadd" ? bin("add", bin("and", x, y), half) : bin("sub", bin("or", x, y), half);
        }
        if (f == "rotate") return bin("or", bin("shl", x, bin("and", y, "63")),
                                            bin("lshr", x, bin("and", bin("sub", "0", y), "63")));
        if (f == "mad") return bin("add", bin("mul", x, y), a.at(2));
        if (f == "mul_hi" || f == "mulhi" || f == "mad_hi") {
            // Four 32x32 products. Each partial cross sum still fits in 64 bits.
            const auto lo = [&](const std::string& p) { return bin("and", p, "4294967295"); };
            const auto hi = [&](const std::string& p) { return bin("lshr", p, "32"); };
            const auto xl = lo(x), xh = hi(x), yl = lo(y), yh = hi(y);
            const auto u = bin("add", bin("mul", xh, yl), hi(bin("mul", xl, yl)));
            const auto v = bin("add", bin("mul", xl, yh), lo(u));
            auto r = bin("add", bin("mul", xh, yh), bin("add", hi(u), hi(v)));
            if (sign) for (size_t k = 0; k < 2; ++k)
                r = bin("sub", r, select('l', compare("slt", 'l', a[k], "0"), a[1-k], "0"));
            return f == "mad_hi" ? bin("add", r, a.at(2)) : r;
        }
        return {};
    }
    std::string integer_math(const std::string& f, bool is_signed, char c, const std::vector<std::string>& a) {
        if (c == 'l') return integer64_math(f, is_signed, a);
        // i8 and the 16-bit forms are computed in 32 bits.
        std::vector<std::string> x;
        for (const auto& v : a) x.push_back(to_i32(c, v, is_signed));
        std::string r;
        if (f == "min") r = binary_op(is_signed ? 38 : 40, 'i', x[0], x[1]);
        else if (f == "max") r = binary_op(is_signed ? 37 : 39, 'i', x[0], x[1]);
        else if (f == "clamp") r = binary_op(is_signed ? 38 : 40, 'i', binary_op(is_signed ? 37 : 39, 'i', x[0], x[1]), x[2]);
        else if (f == "abs") r = is_signed ? binary_op(37, 'i', x[0], arithmetic("sub", 'i', "0", x[0])) : x[0];
        else if (f == "popcount") r = op("unaryBits.i32", "i32", 31, Pure, "i32 " + to_i32(c, a[0], false));
        else if (f == "reverse_bits") {
            r = unary(30, 'i', to_i32(c, a[0], false));
            if (scalar_size(c) < 4) r = shift_right(r, 32 - 8 * scalar_size(c));
        } else if ((f == "clz" || f == "ctz") && c != 'l') {
            // Of the type's own width: a zero gives all of it.
            const auto word = to_i32(c, a[0], false);
            const unsigned width = 8 * scalar_size(c);
            r = op("unaryBits.i32", "i32", f == "clz" ? 33 : 32, Pure, "i32 " + word);
            if (f == "clz" && width < 32) r = arithmetic("sub", 'i', r, str(int64_t(32 - width)));
            r = select('i', compare("eq", 'i', word, "0"), str(int64_t(width)), r);
        } else if ((f == "min3" || f == "max3" || f == "median3") && x.size() == 3) {
            const int least = is_signed ? 38 : 40, most = is_signed ? 37 : 39;
            if (f == "median3") r = binary_op(most, 'i', binary_op(least, 'i', x[0], x[1]), binary_op(least, 'i', binary_op(most, 'i', x[0], x[1]), x[2]));
            else r = binary_op(f == "min3" ? least : most, 'i', x[0], binary_op(f == "min3" ? least : most, 'i', x[1], x[2]));
        } else if (f == "abs_diff") {
            r = arithmetic("sub", 'i', binary_op(is_signed ? 37 : 39, 'i', x[0], x[1]), binary_op(is_signed ? 38 : 40, 'i', x[0], x[1]));
        } else if (f == "hadd" || f == "rhadd") { // (x + y) >> 1, or rounded up, without the carry
            const auto half = arithmetic(is_signed ? "ashr" : "lshr", 'i', arithmetic("xor", 'i', x[0], x[1]), "1");
            r = f == "hadd" ? add(arithmetic("and", 'i', x[0], x[1]), half) : arithmetic("sub", 'i', arithmetic("or", 'i', x[0], x[1]), half);
        } else if (f == "rotate" && c != 'l') { // to the left, by y bits
            const unsigned width = 8 * scalar_size(c);
            const auto word = to_i32(c, a[0], false), amount = arithmetic("and", 'i', to_i32(c, a[1], false), str(int64_t(width - 1)));
            const auto back = arithmetic("and", 'i', arithmetic("sub", 'i', "0", amount), str(int64_t(width - 1)));
            r = arithmetic("or", 'i', arithmetic("shl", 'i', word, amount), arithmetic("lshr", 'i', word, back));
        } else if (f == "mul_hi" && c != 'l') {
            const unsigned width = 8 * scalar_size(c);
            if (width < 32) r = arithmetic(is_signed ? "ashr" : "lshr", 'i', arithmetic("mul", 'i', x[0], x[1]), str(int64_t(width)));
            else { // in halves; a negative factor counts 2^32 too much of the other
                const auto low = [&](const std::string& v) { return arithmetic("and", 'i', v, "65535"); };
                const auto high = [&](const std::string& v) { return arithmetic("lshr", 'i', v, "16"); };
                const auto times = [&](const std::string& p, const std::string& q) { return arithmetic("mul", 'i', p, q); };
                const auto cross = times(low(x[0]), high(x[1])), other = times(high(x[0]), low(x[1]));
                const auto middle = add(add(high(times(low(x[0]), low(x[1]))), low(cross)), low(other));
                r = add(add(times(high(x[0]), high(x[1])), high(cross)), add(high(other), high(middle)));
                if (is_signed) for (size_t k = 0; k < 2; ++k)
                    r = arithmetic("sub", 'i', r, select('i', compare("slt", 'i', x[k], "0"), x[1 - k], "0"));
            }
        } else if (f == "bswap" && scalar_size(c) == 4) {
            const auto odd = arithmetic("and", 'i', x[0], "16711935"), even = arithmetic("and", 'i', x[0], "-16711936");
            const auto swapped = arithmetic("or", 'i', arithmetic("shl", 'i', odd, "8"), arithmetic("lshr", 'i', even, "8"));
            r = arithmetic("or", 'i', arithmetic("shl", 'i', swapped, "16"), arithmetic("lshr", 'i', swapped, "16"));
        } else return {};
        return from_i32(r, c);
    }
    // Forms that the optimizer of a newer compiler puts in place of plain instructions.
    Value llvm_intrinsic(const std::string& full, const Instruction& i, const std::vector<Value>& a) {
        static const std::map<std::string, std::pair<const char*, bool>> integers = {{"smax", {"max", true}}, {"smin", {"min", true}},
            {"umax", {"max", false}}, {"umin", {"min", false}}, {"abs", {"abs", true}}, {"ctpop", {"popcount", false}},
            {"ctlz", {"clz", false}}, {"cttz", {"ctz", false}}, {"bitreverse", {"reverse_bits", false}},
            {"bswap", {"bswap", false}}};
        static const std::map<std::string, const char*> floats = {{"fabs", "fabs"}, {"floor", "floor"}, {"ceil", "ceil"}, {"trunc", "trunc"},
            {"rint", "rint"}, {"round", "round"}, {"sqrt", "sqrt"}, {"minnum", "fmin"}, {"maxnum", "fmax"}, {"copysign", "copysign"},
            {"fma", "fma"}, {"fmuladd", "fma"}};
        // llvm.memcpy, memmove and memset of a constant length: whole words,
        // then the bytes left over. Everything is read before it is written.
        if (full.starts_with("llvm.memcpy.") || full.starts_with("llvm.memmove.") || full.starts_with("llvm.memset.")) {
            const bool set = full.starts_with("llvm.memset.");
            if (a.size() < 3 || !literal(a[2].c.at(0))) unsupported(full + " of a dynamic length");
            const auto length = std::stoull(a[2].c[0]);
            if (length > 4096) unsupported(full + " of " + str(length) + " bytes");
            if (set && !literal(a[1].c.at(0))) unsupported(full + " of a dynamic value");
            const uint32_t fill = set ? uint32_t(std::stoll(a[1].c[0])) & 255 : 0;
            const uint32_t word = m_.integer_type(32), byte = m_.integer_type(8);
            const auto step = [&](const Value& p, uint64_t at) {
                Value q = p;
                q.offset += int64_t(at);
                // Cells are addressed by index: a word copy needs word offsets.
                if (memory(q).kind == Root::Array && q.dynamic.empty() && (q.offset & 3) && length - at >= 4)
                    unsupported(full + " at an unaligned offset");
                return q;
            };
            std::vector<std::string> values;
            uint64_t at = 0;
            for (; at + 4 <= length; at += 4) values.push_back(set ? str(int32_t(fill * 0x01010101u)) : load(step(a[1], at), word).at(0));
            for (; at < length; ++at) values.push_back(set ? str(fill) : load(step(a[1], at), byte).at(0));
            size_t k = 0;
            for (at = 0; at + 4 <= length; at += 4) store(step(a[0], at), word, {values[k++]});
            for (; at < length; ++at) store(step(a[0], at), byte, {values[k++]});
            return {};
        }
        const auto name = full.substr(5, full.find('.', 5) - 5);
        if (i.type == kNone || (!integers.contains(name) && !floats.contains(name) && name != "fshl" && name != "fshr")) unsupported(full);
        const char c = code(i.type);
        // abs, ctlz and cttz have a second operand: what the minimum or zero gives
        const size_t operands = name == "abs" || name == "ctlz" || name == "cttz" ? 1 : a.size();
        Value v;
        for (size_t k = 0; k < lanes(i.type); ++k) {
            std::vector<std::string> lane;
            for (size_t n = 0; n < operands; ++n) lane.push_back(a[n].c.at(k));
            std::string r;
            if (const auto it = integers.find(name); it != integers.end()) r = integer_math(it->second.first, it->second.second, c, lane);
            else if (floats.contains(name)) r = math(floats.at(name), c, lane);
            else if (name[0] == 'f' && (c == 'i' || c == 'l')) { // two words shifted as one, one of them kept
                if (c == 'l') need_int64();
                const bool left = name == "fshl";
                const auto width = int_width(c);
                const auto amount = arithmetic("and", c, lane[2], str(width - 1)), rest = arithmetic("and", c, arithmetic("sub", c, str(width), amount), str(width - 1));
                const auto both = arithmetic("or", c, arithmetic("shl", c, lane[0], left ? amount : rest), arithmetic("lshr", c, lane[1], left ? rest : amount));
                r = select(c, compare("eq", c, amount, "0"), lane[left ? 0 : 1], both);
            }
            if (r.empty()) unsupported(full);
            v.c.push_back(std::move(r));
        }
        return v;
    }
    // --- SIMD-groups ---
    // A Metal SIMD-group is a D3D wave (Metal Shading Language §6.9, DXIL
    // wave operations of shader model 6.0): its lanes are WaveGetLaneIndex,
    // its width WaveGetLaneCount, which MTLComputePipelineState reports as
    // threadExecutionWidth. Lanes outside the active set read undefined
    // values in both APIs.
    std::string lane_index() { return op("waveGetLaneIndex", "i32", 111, Reads, ""); }
    std::string lane_count() {
        return options_.wave_size ? str(options_.wave_size) : op("waveGetLaneCount", "i32", 112, Pure, "");
    }
    std::string read_lane(char c, const std::string& v, const std::string& lane) {
        return op((std::string("waveReadLaneAt.") + overload(c)).c_str(), ll(c), 117, Writes, typed(c, v) + ", i32 " + lane);
    }
    // A quad is four consecutive lanes (lane & 3), in fragment functions the
    // 2x2 pixels: x + 2y in both APIs. Fragment quads hold helper lanes,
    // which take part in quad operations but not in wave operations.
    std::string read_quad(char c, const std::string& v, const std::string& quad_lane) {
        if (out_.stage != 'p') return read_lane(c, v, add(mask(lane_index(), ~3u), quad_lane));
        const auto read = [&](const std::string& at) {
            return op((std::string("quadReadLaneAt.") + overload(c)).c_str(), ll(c), 122, Writes, typed(c, v) + ", i32 " + at);
        };
        if (literal(quad_lane)) return read(str(std::stoll(quad_lane) & 3));
        std::string r = read("3");
        for (int k = 2; k >= 0; --k) r = select(c, compare("eq", 'i', quad_lane, str(k)), read(str(k)), r);
        return r;
    }
    // Whether each of the four lanes of this lane's quad is active (kernels).
    std::array<std::string, 4> quad_active() {
        types_["%dx.types.fouri32"] = "%dx.types.fouri32 = type { i32, i32, i32, i32 }\n";
        const auto ballot = op("waveActiveBallot", "%dx.types.fouri32", 116, Writes, "i1 true");
        const auto base = mask(lane_index(), ~3u);
        const auto word_index = emit("lshr i32 " + base + ", 5");
        std::string word = emit("extractvalue %dx.types.fouri32 " + ballot + ", 3");
        for (int k = 2; k >= 0; --k)
            word = select('i', compare("eq", 'i', word_index, str(k)), emit("extractvalue %dx.types.fouri32 " + ballot + ", " + str(k)), word);
        const auto bits = emit("lshr i32 " + word + ", " + mask(base, 31u));
        std::array<std::string, 4> active;
        for (int k = 0; k < 4; ++k) active[k] = compare("ne", 'i', mask(k ? emit("lshr i32 " + bits + ", " + str(k)) : bits, 1u), "0");
        return active;
    }
    // A writable texture at a mipmap level other than 0. A UAV views one level,
    // so the texture also gets a view per level, chosen by the level as an
    // array is by its index; levels past the texture's are not written (Metal
    // leaves them undefined). Kernels only: the render root signature is fixed.
    static constexpr unsigned kMipViews = 16; // D3D12 textures have at most 15 levels
    Value mip_level(int root, const std::string& level) {
        if (out_.stage != 'c') unsupported("writable texture at a mipmap level outside a kernel");
        auto [it, fresh] = mip_roots_.try_emplace(root, -1);
        if (fresh) {
            Root r = roots_[root];
            if (r.group >= 0 || r.range != 1) unsupported("mipmap level of an argument buffer or array texture");
            r.handle.clear();
            r.mip_of = int(r.slot);
            r.slot = 0;
            r.range = kMipViews;
            r.range_id = -1;
            roots_.push_back(std::move(r));
            it->second = int(roots_.size()) - 1;
            resource_arrays_[it->second] = nullptr;
        }
        Value v;
        v.root = it->second;
        if (!literal(level)) v.dynamic = level;
        else if (const auto l = std::stoll(level); l < 0 || l >= kMipViews) unsupported("texture mipmap level " + level);
        else v.offset = l;
        return v;
    }
    // The handle of a writable texture at `level`, or of the texture itself at level 0.
    std::string level_handle(const Value& texture, int root, const std::string& level) {
        if (level == "0") return handle(texture, root);
        const auto v = mip_level(root, level);
        return handle(v, v.root);
    }
    // A TGSM fence alone does not rendezvous the subwaves of WARP.
    // Strengthen a SIMD barrier only if every execution of it is paired
    // one-to-one with the same subsequent threadgroup barrier. The region
    // in between must have no other entry or exit and no opaque calls.
    bool group_rendezvous(const Frame& frame, const Instruction& barrier) {
        if (options_.partial_groups) return false;
        const auto& blocks = frame.function->blocks;
        std::vector<uint32_t> work{frame.block};
        std::vector<bool> inside(blocks.size());
        inside[frame.block] = true;
        uint32_t end = kNone;
        for (size_t n = 0; n < work.size(); ++n) {
            const auto b = work[n];
            const auto& block = blocks.at(b);
            const auto first = n ? 0 : size_t(&barrier - block.code.data()) + 1;
            for (size_t k = first; k < block.code.size(); ++k) {
                const auto& call = block.code[k];
                if (call.op != Op::Call) continue;
                const auto& fn = m_.functions.at(size_t(m_.values.at(call.code).bits));
                if (!fn.declaration) return false;
                if (fn.name == "air.wg.barrier") {
                    if (end != kNone) return false;
                    end = b;
                    break;
                }
            }
            if (end == b) continue;
            const auto next = successors(block);
            if (next.empty()) return false;
            for (auto to : next) {
                if (!to || to == frame.block) return false;
                if (!inside.at(to)) { inside[to] = true; work.push_back(to); }
            }
        }
        if (end == kNone) return false;
        for (size_t b = 0; b < blocks.size(); ++b) {
            if (inside[b] && b != end) continue;
            for (auto to : successors(blocks[b]))
                if (inside.at(to) && to != frame.block) return false;
        }
        return true;
    }

    Value wave_intrinsic(const Frame& frame, const std::string& full, const std::vector<std::string>& parts, const Instruction& i,
                         const std::vector<Value>& a, const std::vector<uint32_t>& types) {
        const auto& name = parts[0];
        if (name == "simdgroup") { // simdgroup.barrier(mem_flags, scope)
            // D3D has no SIMD-group execution barrier: a wave's lanes exchange
            // values through wave operations. The memory flags order device
            // (UAV) and threadgroup accesses as Metal's mem_flags ask.
            if (parts.size() < 2 || parts[1] != "barrier" || a.empty()) unsupported(full);
            if (!literal(a[0].c[0])) unsupported("dynamic barrier flags");
            const auto flags = std::stoll(a[0].c[0]);
            const int mode = (flags & 5 ? 2 : 0) | (flags & 2 ? 8 : 0);
            if (!mode) return {};
            if (out_.stage != 'c') unsupported(full + " with memory flags outside a kernel");
            const bool sync = (mode & 8) && group_rendezvous(frame, i);
            op("barrier", "void", 80, Duplicate, "i32 " + str(mode | int(sync)));
            return {};
        }
        const bool quad = name.starts_with("quad_");
        const std::string what = name.substr(5);
        const char c = what == "is_first" || what == "all" || what == "any" ? 'b' : code(i.type);
        const bool is_signed = std::find(parts.begin(), parts.end(), "s") != parts.end();
        const auto scalar = [&](size_t k) { return to_i32(code(types.at(k)), a.at(k).c.at(0), false); };
        const auto each = [&](auto&& f) {
            Value v;
            for (const auto& x : a.at(0).c) v.c.push_back(f(x));
            return v;
        };
        if (what == "is_first") {
            if (quad) unsupported(full);
            return {{op("waveIsFirstLane", "i1", 110, Writes, "")}};
        }
        if (what == "all" || what == "any") {
            if (quad) unsupported(full);
            return {{op(what == "all" ? "waveAllTrue" : "waveAnyTrue", "i1", what == "all" ? 114 : 113, Writes, "i1 " + a.at(0).c.at(0))}};
        }
        if (what == "broadcast_first") {
            if (quad) unsupported(full);
            return each([&](const std::string& x) {
                return op((std::string("waveReadLaneFirst.") + overload(c)).c_str(), ll(c), 118, Writes, typed(c, x));
            });
        }
        // Lane permutations: the lane each lane reads.
        std::string source, fill;
        const std::string width = quad ? "4" : lane_count();
        const std::string lane = quad ? mask(lane_index(), 3) : lane_index();
        if (what == "broadcast" || what == "shuffle") source = scalar(1);
        else if (what == "shuffle_xor") source = arithmetic("xor", 'i', lane, scalar(1));
        else if (what == "shuffle_down" || what == "shuffle_up") {
            // Metal: the upper (down) or lower (up) delta lanes keep their own value.
            const auto delta = scalar(1);
            if (what == "shuffle_down") {
                const auto to = add(lane, delta);
                source = select('i', compare("ult", 'i', to, width), to, lane);
            } else {
                source = select('i', compare("uge", 'i', lane, delta), arithmetic("sub", 'i', lane, delta), lane);
            }
        } else if (what == "shuffle_rotate_down" || what == "shuffle_rotate_up") {
            const auto delta = arithmetic("urem", 'i', scalar(1), width);
            const auto moved = what == "shuffle_rotate_down" ? add(lane, delta) : add(lane, arithmetic("sub", 'i', width, delta));
            source = arithmetic("urem", 'i', moved, width);
        } else if (what == "shuffle_and_fill_down" || what == "shuffle_and_fill_up") {
            // (data, filling_data, delta[, modulo]): segments of `modulo`
            // lanes (the whole group without it); lanes past a segment's
            // edge read filling_data of the lane the shift wraps to.
            const auto delta = scalar(2);
            const auto segment = a.size() > 3 ? scalar(3) : width;
            const auto local = arithmetic("urem", 'i', lane, segment), base = arithmetic("sub", 'i', lane, local);
            std::string inside, wrapped;
            if (what == "shuffle_and_fill_down") {
                const auto to = add(local, delta);
                inside = compare("ult", 'i', to, segment);
                wrapped = add(base, arithmetic("urem", 'i', to, segment));
            } else {
                inside = compare("uge", 'i', local, delta);
                wrapped = add(base, arithmetic("urem", 'i', add(local, arithmetic("sub", 'i', segment, arithmetic("urem", 'i', delta, segment))), segment));
            }
            Value v;
            for (size_t k = 0; k < a.at(0).c.size(); ++k) {
                const auto own = quad ? read_quad(c, a[0].c[k], wrapped) : read_lane(c, a[0].c[k], wrapped);
                const auto filled = quad ? read_quad(c, a[1].c.at(k), wrapped) : read_lane(c, a[1].c.at(k), wrapped);
                v.c.push_back(select(c, inside, own, filled));
            }
            return v;
        }
        if (!source.empty()) return each([&](const std::string& x) { return quad ? read_quad(c, x, source) : read_lane(c, x, source); });

        // Reductions over the active lanes.
        static const std::map<std::string, int> reductions = {{"sum", 0}, {"product", 1}, {"min", 2}, {"max", 3}};
        static const std::map<std::string, int> bits = {{"and", 0}, {"or", 1}, {"xor", 2}};
        const bool ordered = what == "min" || what == "max";
        if (c == 'l' && ordered) unsupported(full + " of 64-bit integers");
        if (c == 'b') unsupported(full);
        if (const auto it = reductions.find(what); it != reductions.end()) {
            if (quad) {
                if (c == 'c' && ordered) unsupported(full + " of 8-bit integers");
                const auto combine = [&](const std::string& r, const std::string& y) {
                    if (is_float(c)) return it->second == 0 ? fast("fadd", c, r, y) : it->second == 1 ? fast("fmul", c, r, y)
                                            : binary_op(it->second == 2 ? 36 : 35, c, r, y);
                    if (it->second < 2) return arithmetic(it->second ? "mul" : "add", c, r, y);
                    return select(c, compare((std::string(is_signed ? "s" : "u") + (it->second == 2 ? "lt" : "gt")).c_str(), c, r, y), r, y);
                };
                // The four lanes of a fragment quad, helpers included, are all present.
                if (out_.stage == 'p') return each([&](const std::string& x) {
                    std::string r = read_quad(c, x, "0");
                    for (int k = 1; k < 4; ++k) r = combine(r, read_quad(c, x, str(k)));
                    return r;
                });
                // Elsewhere a quad is four consecutive lanes and takes its active
                // threads only (Metal Shading Language §6.9.2), in lane order so
                // that every lane gets the same result.
                const auto active = quad_active();
                return each([&](const std::string& x) {
                    std::string r = read_quad(c, x, "0"), have = active[0];
                    for (int k = 1; k < 4; ++k) {
                        const auto y = read_quad(c, x, str(k));
                        r = select(c, active[k], select(c, have, combine(r, y), y), r);
                        have = emit("or i1 " + have + ", " + active[k]);
                    }
                    return r; // the lane itself is active, so some lane was taken
                });
            }
            return each([&](const std::string& x) {
                // i8 lanes live in i32: min and max compare them extended.
                const char w = c == 'c' ? 'i' : c;
                const auto value = c == 'c' && ordered ? to_i32('c', x, is_signed) : x;
                const auto r = op((std::string("waveActiveOp.") + overload(w)).c_str(), ll(w), 119, Writes,
                                  typed(w, value) + ", i8 " + str(it->second) + ", i8 " + (is_signed || is_float(c) ? "0" : "1"));
                return c == 'c' ? from_i32(r, 'c') : r;
            });
        }
        if (const auto it = bits.find(what); it != bits.end()) {
            if (quad || is_float(c)) unsupported(full);
            return each([&](const std::string& x) {
                return op((std::string("waveActiveBit.") + overload(c)).c_str(), ll(c), 120, Writes, typed(c, x) + ", i8 " + str(it->second));
            });
        }
        if (what.starts_with("prefix_")) { // prefix_<inclusive|exclusive>_<sum|product>
            if (quad) unsupported(full);
            const bool inclusive = what.starts_with("prefix_inclusive_");
            const auto kind = what.substr(what.rfind('_') + 1);
            if (kind != "sum" && kind != "product") unsupported(full);
            return each([&](const std::string& x) {
                const auto r = op((std::string("wavePrefixOp.") + overload(c)).c_str(), ll(c), 121, Writes,
                                  typed(c, x) + ", i8 " + (kind == "sum" ? "0" : "1") + ", i8 " + (is_signed || is_float(c) ? "0" : "1"));
                if (!inclusive) return c == 'c' ? from_i32(r, 'c') : r;
                if (is_float(c)) return fast(kind == "sum" ? "fadd" : "fmul", c, r, x);
                return c == 'c' ? from_i32(arithmetic(kind == "sum" ? "add" : "mul", 'i', r, x), 'c')
                                : arithmetic(kind == "sum" ? "add" : "mul", c, r, x);
            });
        }
        unsupported(full);
    }

    // 21D61 metal_simdgroup_matrix uses a 64-element vector as storage.
    // The public load/store API addresses a complete row-major tile. Some
    // kernels also access thread_elements()[0..1] directly. In the latter
    // ABI each lane contributes two adjacent columns. Both row pitches
    // (16 and 32) in cnnConvArrayGeneralA14 use this same permutation:
    // lane bits 4,2,1 select the row, bits 3,0 select the column pair.
    void require_matrix_wave() {
        const auto& g = options_.threadgroup;
        if (out_.stage != 'c' || options_.compute_width != 32 || options_.partial_groups ||
            (uint64_t(g[0]) * g[1] * g[2]) % 32)
            unsupported("distributed 8x8 matrix without complete 32-lane waves");
    }
    void check_matrix_element(uint32_t type, const Value& index) {
        if (!has_matrices_ || lanes(type) != 64 || !is_float(code(type))) return;
        require_matrix_wave();
        if (index.c.at(0) != "0" && index.c[0] != "1") unsupported("8x8 matrix thread element");
    }
    std::pair<std::string, std::string> matrix_position() {
        const auto lane = lane_index();
        return {add(shift_right(mask(lane, 6), 1), shift_right(mask(lane, 16), 2)),
                add(multiply(mask(lane, 1), 2), shift_right(mask(lane, 8), 1))};
    }
    Value matrix_product(const std::vector<Value>& a, const std::vector<uint32_t>& types,
                         char result, bool distributed) {
        const auto component = [&](unsigned operand, unsigned index) {
            return convert(code(types.at(operand)), false, a.at(operand).c.at(index), 'f', false);
        };
        Value v;
        if (distributed) {
            require_matrix_wave();
            const auto lane = lane_index();
            const auto row = mask(lane, 22), col = mask(lane, 9);
            std::string left[2], right[2], sum[2];
            for (unsigned j = 0; j < 2; ++j) {
                left[j] = component(0, j);
                right[j] = component(1, j);
                sum[j] = a.size() == 3 ? component(2, j) : number('f', 0);
            }
            for (unsigned k = 0; k < 8; ++k) {
                const auto x = add(row, str((k >> 1 & 1) | ((k & 4) << 1)));
                const auto y = add(col, str(((k & 3) << 1) | ((k & 4) << 2)));
                const auto l = read_lane('f', left[k & 1], x);
                for (unsigned j = 0; j < 2; ++j)
                    sum[j] = fma('f', l, read_lane('f', right[j], y), sum[j]);
            }
            for (const auto& s : sum) v.c.push_back(convert('f', false, s, result, false));
        } else {
            for (unsigned r = 0; r < 8; ++r) {
                for (unsigned c = 0; c < 8; ++c) {
                    auto sum = a.size() == 3 ? component(2, 8 * r + c) : number('f', 0);
                    for (unsigned k = 0; k < 8; ++k)
                        sum = fma('f', component(0, 8 * r + k), component(1, 8 * k + c), sum);
                    v.c.push_back(convert('f', false, sum, result, false));
                }
            }
        }
        return v;
    }
    Value matrix(const std::string& name, const Instruction& i, const std::vector<Value>& a,
                 const std::vector<uint32_t>& types) {
        const bool store_tile = name == "store";
        const auto type = store_tile ? types.at(0) : i.type;
        const char c = code(type);
        if (lanes(type) != 64 || !is_float(c) || out_.stage != 'c') unsupported("8x8 matrix type");
        const bool distributed = options_.compute_width == 32 && !options_.partial_groups &&
            (uint64_t(options_.threadgroup[0]) * options_.threadgroup[1] * options_.threadgroup[2]) % 32 == 0;
        Value v;
        if (name == "multiply" || name == "multiply_accumulate") {
            if (a.size() != (name == "multiply" ? 2u : 3u)) unsupported("8x8 matrix product");
            for (auto t : types) if (lanes(t) != 64 || !is_float(code(t))) unsupported("8x8 matrix operand");
            v = matrix_product(a, types, c, distributed);
        } else {
            const bool init = name == "init_diag" || name == "init_filled";
            if ((!init && !store_tile && name != "load") || a.size() != (init ? 1u : store_tile ? 5u : 4u))
                unsupported("8x8 matrix " + name);
            const auto [row, col] = distributed ? matrix_position() : std::pair<std::string, std::string>{};
            const auto arg = unsigned(store_tile);
            for (unsigned n = 0; n < (distributed ? 2u : 64u); ++n) {
                const auto r = distributed ? row : str(n / 8), x = distributed ? add(col, str(n)) : str(n % 8);
                if (init) {
                    v.c.push_back(name == "init_filled" ? a[0].c.at(0) :
                                  select(c, compare("eq", 'i', r, x), a[0].c.at(0), number(c, 0)));
                    continue;
                }
                auto p = a[arg];
                const auto pitch = to_i32('l', a[arg + 1].c.at(0), false);
                const auto& origin = a[arg + 2].c;
                const auto& transpose = a[arg + 3].c.at(0);
                const auto u = add(to_i32('l', origin.at(0), false), select('i', transpose, r, x));
                const auto y = add(to_i32('l', origin.at(1), false), select('i', transpose, x, r));
                const auto element = add(arithmetic("mul", 'i', y, pitch), u);
                p.dynamic = add(at(p), multiply(element, scalar_size(c)));
                p.offset = 0;
                if (store_tile) store(p, m_.types[type].element, {a[0].c.at(n)});
                else v.c.push_back(load(p, m_.types[type].element).at(0));
            }
        }
        if (!store_tile) v.c.resize(64, number(c, 0));
        return v;
    }

    // 21D61 AIR: sizeof/alignof(T), destination (base, row and column
    // strides, extent), source (same), signed source origin, clamp mode.
    // cnnConvArrayGeneralA14 has both this transfer and a scalar fallback:
    // the edge of the weights tile is zero padded, not edge replicated.
    Value copy_tile(const std::string& full, const std::vector<Value>& a) {
        if (out_.stage != 'c' || a.size() != 12 || a[0].c != a[1].c ||
            (a[0].c.at(0) != "2" && a[0].c[0] != "4") || a[11].c.at(0) != "0" ||
            memory(a[2]).kind != Root::Array || memory(a[2]).space != 3 ||
            memory(a[6]).kind != Root::Buffer) unsupported(full + " layout or clamp mode");
        const Root dst = memory(a[2]);
        const bool half = a[0].c[0] == "2";
        const char c = half ? 's' : 'i';
        const auto size = scalar_size(c);
        const auto word = [&](unsigned n, unsigned k = 0) { return to_i32('l', a[n].c.at(k), false); };
        const auto width = word(5), height = word(5, 1);
        const auto total = arithmetic("mul", 'i', width, height);
        const auto index = name(), next = name();
        const auto before = label_, loop = "copy" + index.substr(1), body = loop + "body", done = loop + "end";
        line("br label %" + loop);
        start(loop);
        line(index + " = phi i32 [ 0, %" + before + " ], [ " + next + ", %" + loop + "write ]");
        line("br i1 " + compare("ult", 'i', index, total) + ", label %" + body + ", label %" + done);
        start(body);
        const auto x = arithmetic("urem", 'i', index, width), y = arithmetic("udiv", 'i', index, width);
        const auto offset = [&](unsigned arg, const std::string& col, const std::string& row) {
            return multiply(add(arithmetic("mul", 'i', row, word(arg)),
                                arithmetic("mul", 'i', col, word(arg + 1))), size);
        };
        need_int64();
        const auto sx = arithmetic("add", 'l', cast("zext", 'i', x, 'l'), a[10].c.at(0));
        const auto sy = arithmetic("add", 'l', cast("zext", 'i', y, 'l'), a[10].c.at(1));
        const auto valid = arithmetic("and", 'b', compare("ult", 'l', sx, a[9].c.at(0)), compare("ult", 'l', sy, a[9].c.at(1)));
        line("br i1 " + valid + ", label %" + loop + "read, label %" + loop + "write");
        start(loop + "read");
        const auto src = add(buffer_at(a[6]), offset(7, to_i32('l', sx, false), to_i32('l', sy, false)));
        const auto value = raw_load(c, a[6].root, src, 1)[0];
        line("br label %" + loop + "write");
        start(loop + "write");
        const auto padded = emit(std::string("phi ") + ll(c) + " [ 0, %" + body + " ], [ " + value + ", %" + loop + "read ]");
        store_array(dst, c, add(at(a[2]), offset(3, x, y)), padded);
        line(next + " = add i32 " + index + ", 1");
        line("br label %" + loop);
        start(done);
        // Synchronous lowering. Each participating lane has completed
        // its own copy. No group rendezvous in a SIMD-uniform branch.
        return {};
    }

    Value intrinsic(const Frame& frame, const std::string& full, const Instruction& i,
                    const std::vector<Value>& a, const std::vector<uint32_t>& types) {
        exact_ = !i.fast;
        // The two AGX Winograd operands use the same fragment ABI as
        // thread_elements(): first matrix by spatial row, second by
        // channel pair, then the accumulator in the output coordinates.
        if (full == "llvm.agx2.f32matmad8x8.v2f32" || full == "llvm.agx2.f16matmad8x8.v2f16") {
            const char c = full.starts_with("llvm.agx2.f32") ? 'f' : 'h';
            if (a.size() != 3 || lanes(i.type) != 2 || code(i.type) != c) unsupported(full);
            for (auto t : types) if (lanes(t) != 2 || code(t) != c) unsupported(full);
            return matrix_product(a, types, c, true);
        }
        if (full.starts_with("llvm.")) {
            if (full.starts_with("llvm.lifetime") || full.starts_with("llvm.dbg") || full.starts_with("llvm.assume")) return {};
            return llvm_intrinsic(full, i, a);
        }
        if (!full.starts_with("air.")) unsupported("function " + full);
        if (options_.patch.type && full == "air.get_num_patch_control_points" && a.empty() && code(i.type) == 's')
            return integers(i.type, {patch_count()});
        if (full == "air.simdgroup_async_copy_2d.p3i8.p1i8") return copy_tile(full, a);
        if (full == "air.is_null_simdgroup_event" && a.size() == 1 && a[0].root < 0) return {{"true"}};
        if (full == "air.wait_simdgroup_events" && out_.stage == 'c' && a.size() == 2) {
            op("barrier", "void", 80, Duplicate, "i32 8"); // TGSM fence, no group sync
            return {};
        }
        if (full == "air.is_function_constant_defined") {
            // Answered by specialization: whether the function constant has a value.
            uint32_t id = i.args.at(0);
            while (id < m_.values.size() && m_.values[id].kind == Constant::Cast) id = uint32_t(m_.values[id].items.at(0));
            uint32_t global = kNone;
            if (id < m_.values.size() && m_.values[id].kind == Constant::Global) global = uint32_t(m_.values[id].bits);
            // A reference passed to a function (21D61 MPSNeuralNetwork).
            else if (id >= m_.values.size() && !a.empty())
                for (const auto& [index, root] : global_roots_) if (root == a[0].root) global = index;
            const auto it = m_.constant_defined.find(global);
            if (it == m_.constant_defined.end()) unsupported(full + " of a value that is no function constant");
            return {{it->second ? "true" : "false"}};
        }
        std::string f = full.substr(4);
        if (f.starts_with("fast_")) f = f.substr(5);
        else if (f.starts_with("precise_")) f = f.substr(8);
        std::vector<std::string> parts;
        for (size_t at = 0; at <= f.size();) {
            auto end = f.find('.', at);
            if (end == std::string::npos) end = f.size();
            parts.push_back(f.substr(at, end - at));
            at = end + 1;
        }
        const auto& name = parts[0];
        if (name.starts_with("simdgroup_matrix_8x8_"))
            return matrix(name.substr(sizeof("simdgroup_matrix_8x8_") - 1), i, a, types);
        if (name == "convert") { // convert.<to kind>.<to>.<from kind>.<from>
            if (parts.size() < 5) unsupported(full);
            char from = code(types.at(0));
            const char to = code(i.type);
            // 21D61 promotes patch_control_point::size() from ushort to
            // size_t before converting to float. The low word is the whole
            // unsigned value only for a proven zero extension from <= 32 bits.
            // The Int64Ops retry has real i64 operands, including this cast.
            if (options_.patch.type && !wide_ && from == 'l' && parts[3] == "u" && is_float(to)) {
                if (auto it = definitions_.find({frame.function, i.args.at(0)}); it != definitions_.end()) {
                    const auto& def = *it->second;
                    if (def.op == Op::Cast && def.code == 1 && scalar_size(code(value_type(&frame, def.args.at(0)))) <= 4)
                        from = 'i';
                }
            }
            Value v;
            for (const auto& x : a[0].c) v.c.push_back(convert(from, parts[3] == "s", x, to, parts[1] == "s"));
            return v;
        }
        // The packed colours, laid out as their pixel formats are in memory:
        // RGB10A2Unorm with red in the low bits, B5G6R5Unorm with blue there.
        if ((name == "pack" || name == "unpack") && parts.size() == 4 && parts[1] == "unorm" && (parts[2] == "rgb10a2" || parts[2] == "rgb565")) {
            struct Field { unsigned at, width; };
            static constexpr Field deep[] = {{0, 10}, {10, 10}, {20, 10}, {30, 2}}, small[] = {{11, 5}, {5, 6}, {0, 5}};
            const std::span<const Field> fields = parts[2] == "rgb565" ? std::span<const Field>(small) : std::span<const Field>(deep);
            const char from = code(types.at(0)), to = code(i.type);
            const auto full_scale = [](const Field& f) { return double((1u << f.width) - 1); };
            if (name == "unpack") {
                if (is_float(from) || !is_float(to) || lanes(i.type) != fields.size()) unsupported(full);
                const auto word = to_i32(from, a.at(0).c.at(0), false);
                Value v;
                for (const auto& f : fields) {
                    const auto bits = mask(f.at ? arithmetic("lshr", 'i', word, str(int64_t(f.at))) : word, (1u << f.width) - 1);
                    v.c.push_back(convert('f', true, arithmetic("fmul", 'f', convert('i', false, bits, 'f', true), number('f', 1.0 / full_scale(f))), to, true));
                }
                return v;
            }
            if (!is_float(from) || is_float(to) || a.at(0).c.size() != fields.size()) unsupported(full);
            std::string word;
            for (size_t k = 0; k < fields.size(); ++k) {
                const auto& f = fields[k];
                auto x = unary(7, 'f', convert(from, true, a[0].c[k], 'f', true));
                x = convert('f', false, unary(26, 'f', arithmetic("fmul", 'f', x, number('f', full_scale(f)))), 'i', false);
                if (f.at) x = arithmetic("shl", 'i', x, str(int64_t(f.at)));
                word = word.empty() ? x : arithmetic("or", 'i', word, x);
            }
            return {{from_i32(word, to)}};
        }
        // T sincos(T x, thread T& cosine): the sine is the result.
        if (name == "sincos" && a.size() == 2 && i.type != kNone && is_pointer(types.at(1))) {
            const char c = code(i.type);
            if (!is_float(c) || a[0].c.size() != lanes(i.type)) unsupported(full);
            Value sine;
            std::vector<std::string> cosine;
            for (const auto& x : a[0].c) sine.c.push_back(unary(13, c, x)), cosine.push_back(unary(12, c, x));
            store(a[1], i.type, cosine);
            return sine;
        }
        // x times 2 to the k, in two steps: neither leaves the exponents of a float.
        if (name == "ldexp" && a.size() == 2 && i.type != kNone && code(types.at(1)) == 'i' && a[1].c.size() == lanes(i.type)) {
            const char c = code(i.type);
            Value v;
            for (size_t k = 0; k < a[0].c.size(); ++k) {
                auto x = convert(c, true, a[0].c[k], 'f', true);
                const auto power = binary_op(38, 'i', binary_op(37, 'i', a[1].c[k], "-252"), "254");
                const auto half = arithmetic("ashr", 'i', power, "1");
                for (const auto& part : {half, arithmetic("sub", 'i', power, half)})
                    x = arithmetic("fmul", 'f', x, emit("bitcast i32 " + arithmetic("shl", 'i', add(part, "127"), "23") + " to float"));
                v.c.push_back(convert('f', true, x, c, true));
            }
            return v;
        }
        // Metal Shading Language §6.14 unpack_{unorm,snorm}{4x8,2x16}_to_float:
        // lane k is bits [k*w, k*w+w) of the 32-bit argument, scaled to
        // [0, 1] (unorm, / (2^w-1)) or [-1, 1] (snorm, max(-1, x / (2^(w-1)-1))).
        if (name == "unpack" && parts.size() >= 2) {
            const auto& format = parts[1];
            const bool snorm = format.starts_with("snorm");
            const unsigned width = format.ends_with("4x8") ? 8 : format.ends_with("2x16") ? 16 : 0;
            if ((!snorm && !format.starts_with("unorm")) || !width || code(types.at(0)) != 'i') unsupported(full);
            const char to = code(i.type);
            const auto word = a.at(0).c.at(0);
            Value v;
            for (unsigned k = 0; k < 32 / width; ++k) {
                std::string x;
                if (snorm) {
                    x = arithmetic("ashr", 'i', arithmetic("shl", 'i', word, str(int64_t(32 - width - k * width))), str(int64_t(32 - width)));
                    x = arithmetic("fmul", 'f', convert('i', true, x, 'f', true), number('f', 1.0 / double((1u << (width - 1)) - 1)));
                    x = select('f', compare("olt", 'f', x, number('f', -1.0)), number('f', -1.0), x);
                } else {
                    x = arithmetic("and", 'i', arithmetic("lshr", 'i', word, str(int64_t(k * width))), str(int64_t((1u << width) - 1)));
                    x = arithmetic("fmul", 'f', convert('i', false, x, 'f', true), number('f', 1.0 / double((1u << width) - 1)));
                }
                v.c.push_back(convert('f', true, x, to, true));
            }
            return v;
        }
        // Metal Shading Language §6.14 pack_float_to_{unorm,snorm}{4x8,2x16}:
        // lane k, clamped to [0, 1] or [-1, 1] and scaled to an integer (round
        // to nearest even, §8.7), is bits [k*w, k*w+w) of the result.
        if (name == "pack" && parts.size() >= 2) {
            const auto& format = parts[1];
            const bool snorm = format.starts_with("snorm");
            const unsigned width = format.ends_with("4x8") ? 8 : format.ends_with("2x16") ? 16 : 0;
            const char from = code(types.at(0));
            if ((!snorm && !format.starts_with("unorm")) || !width || !is_float(from) || a.at(0).c.size() != 32 / width ||
                (parts.size() > 2 && !parts[2].starts_with("v")) || code(i.type) != 'i') unsupported(full);
            const double scale = snorm ? double((1u << (width - 1)) - 1) : double((1u << width) - 1);
            std::string word = "0";
            for (unsigned k = 0; k < 32 / width; ++k) {
                auto x = convert(from, true, a[0].c[k], 'f', true);
                x = binary_op(36, 'f', binary_op(35, 'f', x, number('f', snorm ? -1.0 : 0.0)), number('f', 1.0));
                x = unary(26, 'f', arithmetic("fmul", 'f', x, number('f', scale)));
                const auto bits = mask(convert('f', true, x, 'i', true), (1u << width) - 1);
                const auto placed = k ? arithmetic("shl", 'i', bits, str(int64_t(k * width))) : bits;
                word = k ? arithmetic("or", 'i', word, placed) : placed;
            }
            return {{word}};
        }
        if (name == "dot") {
            const char c = code(i.type);
            const auto n = a[0].c.size();
            if (n > 4 || !is_float(c)) unsupported(full);
            if (n == 1) return {{fast("fmul", c, a[0].c[0], a[1].c[0])}}; // GLSL has it, and with it the system's GLSL compiler
            std::string arguments;
            for (const auto* v : {&a[0], &a[1]}) for (const auto& x : v->c) arguments += (arguments.empty() ? "" : ", ") + typed(c, x);
            return {{op(("dot" + str(int64_t(n)) + "." + overload(c)).c_str(), ll(c), int(52 + n), Pure, arguments)}};
        }
        // The GLSL compiler of the system calls it for textureProj (21D61
        // libGLProgrammability 0x2182ddbec): one vector, of which the sample
        // takes the first lanes and a comparison the third.
        if (name == "projective_coordinates" && a.size() == 1 && i.type != kNone && is_float(code(i.type)) && a[0].c.size() > 1) {
            Value v;
            for (const auto& x : a[0].c) v.c.push_back(fast("fdiv", code(i.type), x, a[0].c.back()));
            return v;
        }
        if (name == "any" || name == "all") {
            std::string r = a[0].c[0];
            for (size_t k = 1; k < a[0].c.size(); ++k) r = emit(std::string(name == "any" ? "or" : "and") + " i1 " + r + ", " + a[0].c[k]);
            return {{r}};
        }
        if (name == "discard_fragment") { op("discard", "void", 82, Writes, "i1 true"); return {}; }
        if (name == "dfdx" || name == "dfdy" || name == "fwidth") {
            if (out_.stage != 'p') unsupported(full + " outside a fragment function");
            const char c = code(i.type);
            Value v;
            for (const auto& x : a[0].c) {
                if (name == "fwidth") v.c.push_back(fast("fadd", c, unary(6, c, unary(83, c, x)), unary(6, c, unary(84, c, x))));
                else if (name == "dfdx") v.c.push_back(unary(83, c, x));
                else {
                    // A yInvert pass (bit 4 of word 2) draws flipped in y.
                    const auto y = unary(84, c, x);
                    v.c.push_back(select(c, compare("ne", 'i', mask(constant_word(2, 3), 16), "0"), fast("fsub", c, number(c, 0), y), y));
                }
            }
            return v;
        }
        if (name.starts_with("simd_") || name.starts_with("quad_") || name == "simdgroup") return wave_intrinsic(frame, full, parts, i, a, types);
        if (name == "wg" && parts.size() > 1 && parts[1] == "barrier") {
            // Metal mem_flags: device 1, threadgroup 2, texture 4. DXIL: sync 1, UAV 2, threadgroup memory 8.
            if (!literal(a[0].c[0])) unsupported("dynamic barrier flags");
            const auto flags = std::stoll(a[0].c[0]);
            const int mode = 1 | (flags & 5 ? 2 : 0) | (flags & 2 || !flags ? 8 : 0);
            op("barrier", "void", 80, Duplicate, "i32 " + str(mode));
            return {};
        }
        if (name == "atomic") { // atomic.<global|local>.<operation>[.<sign>].<type>
            if (parts.back() == "i64") unsupported("64-bit atomic operation " + full);
            if (parts.size() < 4 || parts.back() != "i32") unsupported(full);
            std::string operation = parts[2];
            if (operation == "load") return {load(a[0], i.type)};
            if (operation == "store") {
                const uint32_t word = m_.integer_type(32);
                store(a[0], word, a[1].c);
                return {};
            }
            if (operation == "cmpxchg") unsupported(full);
            if (operation == "min" || operation == "max") operation += "." + parts[3];
            return {{atomic(a[0], operation, a[1].c[0])}};
        }
        // Metal Shading Language §6.12.15 null texture functions: a null
        // texture has no resource; reads and samples return zero, sizes are
        // zero and writes do nothing.
        if (name.starts_with("get_null_texture") || name.starts_with("get_null_depth")) {
            Root r{Root::Texture};
            r.null_texture = true;
            r.name = "null texture";
            roots_.push_back(std::move(r));
            Value v;
            v.root = int(roots_.size() - 1);
            return v;
        }
        if (name.starts_with("is_null_texture")) {
            if (!a[0].choices.empty()) return chosen_call(full, name, i, a, types, 0);
            const auto& r = memory(a.at(0));
            if (r.kind != Root::Texture) unsupported(full + " without a texture argument");
            // A texture argument is bound by the client; this translation
            // cannot see a nil binding.
            return {{r.null_texture ? "true" : "false"}};
        }
        // Metal Shading Language, fragment functions: the sample's place in the
        // pixel from its upper left corner, and the samples of the attachments.
        // D3D12 counts from the centre; its standard patterns are the default
        // ones of the device (Metal.m getDefaultSamplePositions).
        if (name == "get_sample_position") {
            if (out_.stage != 'p' || a.empty() || lanes(i.type) != 2) unsupported(full);
            types_["%dx.types.SamplePos"] = "%dx.types.SamplePos = type { float, float }\n";
            const auto p = op("renderTargetGetSamplePosition", "%dx.types.SamplePos", 76, Reads, "i32 " + a[0].c.at(0));
            Value v;
            for (int k = 0; k < 2; ++k)
                v.c.push_back(convert('f', true, emit("fadd float " + emit("extractvalue %dx.types.SamplePos " + p + ", " + str(k)) + ", 5.000000e-01"), code(i.type), true));
            return v;
        }
        if (name == "get_num_samples") {
            if (out_.stage != 'p') unsupported(full);
            return {{op("renderTargetGetSampleCount", "i32", 77, Reads, "")}};
        }
        if (name.find("_texture_") != std::string::npos || name.find("_depth_") != std::string::npos || name.starts_with("get_")) {
            return texture_call(full, name, i, a, types);
        }
        if (name == "extract_bits" || name == "insert_bits") {
            const bool insert = name[0] == 'i';
            const size_t values = insert ? 2 : 1;
            const char c = code(i.type);
            if (i.type == kNone || is_float(c) || a.size() != values + 2) unsupported(full);
            for (size_t k = 0; k < values; ++k) if (code(types.at(k)) != c || a[k].c.size() != lanes(i.type)) unsupported(full);
            const auto word = [&](size_t index, size_t lane) {
                const auto& x = a.at(index).c;
                return to_i32(code(types.at(index)), x.at(x.size() > 1 ? lane : 0), false);
            };
            Value v;
            for (size_t k = 0; k < lanes(i.type); ++k) {
                std::vector<std::string> lane;
                for (size_t n = 0; n < values; ++n) lane.push_back(a[n].c[k]);
                v.c.push_back(bit_field(insert, parts.size() > 1 && parts[1] == "s", c, lane, word(values, k), word(values + 1, k)));
            }
            return v;
        }
        // A hint: whether the compiler knows the value to be the same in every
        // thread, so that MPSCore can take a shorter way. It never has to know.
        if (name == "is_uniform") return {{"false"}};
        if ((name == "clz" || name == "ctz") && a.size() == 2 && i.type != kNone && !is_pointer(types.at(1)) &&
            m_.types.at(types[1]).kind == Type::Int && m_.types[types[1]].bits == 1) {
            // Whether a zero may give anything. It gives the width here.
            Value v;
            for (const auto& x : a[0].c) v.c.push_back(integer_math(name, false, code(i.type), {x}));
            return v;
        }
        if (name == "isnan" || name == "isinf" || name == "isfinite") {
            const char c = code(types.at(0));
            Value v;
            for (const auto& x : a[0].c)
                v.c.push_back(op((std::string("isSpecialFloat.") + overload(c)).c_str(), "i1", name == "isnan" ? 8 : name == "isinf" ? 9 : 10, Pure, typed(c, x)));
            return v;
        }
        if (i.type != kNone && !types.empty() && m_.types.at(i.type).kind != Type::Struct && !is_pointer(i.type)) {
            const char c = code(i.type);
            bool same = true;
            for (size_t k = 0; k < a.size(); ++k) same = same && !is_pointer(types[k]) && code(types[k]) == c && a[k].c.size() == lanes(i.type);
            if (same) {
                Value v;
                for (uint64_t k = 0; k < lanes(i.type); ++k) {
                    std::vector<std::string> lane;
                    for (const auto& x : a) lane.push_back(x.c[size_t(k)]);
                    auto r = is_float(c) ? math(name, c, lane)
                                         : integer_math(name, parts.size() > 1 && parts[1] == "s", c, lane);
                    if (r.empty()) unsupported(full);
                    v.c.push_back(std::move(r));
                }
                return v;
            }
        }
        unsupported(full);
    }

    // --- instructions ---
    std::string binary(uint32_t opcode, char c, bool fast_math, const std::string& x, const std::string& y) {
        static const char* integers[] = {"add", "sub", "mul", "udiv", "sdiv", "urem", "srem", "shl", "lshr", "ashr", "and", "or", "xor"};
        if (opcode > 12) unsupported("binary operator " + str(opcode));
        if (is_float(c)) {
            const char* name = opcode == 0 ? "fadd" : opcode == 1 ? "fsub" : opcode == 2 ? "fmul" : opcode == 4 ? "fdiv" : opcode == 6 ? "frem" : nullptr;
            if (!name) unsupported("binary operator " + str(opcode));
            return fast_math ? fast(name, c, x, y) : arithmetic(name, c, x, y);
        }
        // The low half of a 64-bit result needs only the low halves of these
        // operands. Keep the existing address arithmetic in 32 bits.
        if (c == 'l' && !(opcode <= 2 || opcode >= 10 || (opcode == 7 && literal(y) && std::stoull(y) < 32))) need_int64();
        if (const auto width = narrow(c)) {
            const bool is_signed = opcode == 4 || opcode == 6 || opcode == 9;
            const auto r = arithmetic(integers[opcode], 'i', to_i32(c, x, is_signed), opcode == 9 ? y : to_i32(c, y, is_signed));
            return opcode <= 2 || opcode == 7 || is_signed ? mask(r, low_bits(width)) : r;
        }
        return arithmetic(integers[opcode], c, x, y);
    }
    std::string comparison(uint32_t predicate, char c, bool fast_math, const std::string& x, const std::string& y) {
        static const char* floats[] = {"false", "oeq", "ogt", "oge", "olt", "ole", "one", "ord", "uno", "ueq", "ugt", "uge", "ult", "ule", "une", "true"};
        static const char* integers[] = {"eq", "ne", "ugt", "uge", "ult", "ule", "sgt", "sge", "slt", "sle"};
        if (predicate < 16) {
            if (predicate == 0 || predicate == 15) return floats[predicate];
            return emit(std::string("fcmp ") + (fast_math ? "fast " : "") + floats[predicate] + " " + ll(c) + " " + x + ", " + y);
        }
        if (predicate < 32 || predicate > 41) unsupported("comparison predicate");
        if (c == 'l') need_int64();
        const bool is_signed = predicate >= 38;
        if (narrow(c)) return compare(integers[predicate - 32], 'i', to_i32(c, x, is_signed), to_i32(c, y, is_signed));
        return compare(integers[predicate - 32], c, x, y);
    }
    size_t leaf_index(uint32_t type, const std::vector<uint32_t>& path, uint32_t& found) {
        size_t at = 0;
        for (auto index : path) {
            const auto& t = m_.types.at(type);
            if (t.kind == Type::Struct) {
                for (uint32_t k = 0; k < index; ++k) at += leaf_count(t.members.at(k));
                type = t.members.at(index);
            } else { at += index * leaf_count(t.element); type = t.element; }
        }
        found = type;
        return at;
    }
    static std::vector<std::string> slice(const std::vector<std::string>& v, size_t at, size_t count) {
        return {v.begin() + ptrdiff_t(at), v.begin() + ptrdiff_t(at + count)};
    }
    Value instruction(const Frame& frame, const Instruction& i) {
        const auto get = [&](size_t k) { return value(&frame, i.args.at(k)); };
        const auto type_of = [&](size_t k) { return value_type(&frame, i.args.at(k)); };
        Value v;
        switch (i.op) {
        case Op::Binary: {
            const auto x = get(0), y = get(1);
            const char c = code(i.type);
            for (size_t k = 0; k < x.c.size(); ++k) v.c.push_back(binary(i.code, c, i.fast, x.c[k], y.c[k]));
            return v;
        }
        case Op::Negate: {
            const char c = code(i.type);
            for (const auto& x : get(0).c) v.c.push_back(arithmetic("fsub", c, number(c, -0.0), x));
            return v;
        }
        case Op::Freeze: return get(0);
        case Op::Cast: {
            auto x = get(0);
            const auto from_type = type_of(0);
            if (is_pointer(i.type) || is_pointer(from_type)) {
                if (is_pointer(i.type) && is_pointer(from_type)) return x;
                unsupported("pointer and integer conversion");
            }
            const char from = code(from_type), to = code(i.type);
            if (i.code == 11) return {bitcast(from, x.c, to, size_t(lanes(i.type)))};
            // trunc zext sext fptoui fptosi uitofp sitofp fptrunc fpext
            if (i.code > 8) unsupported("cast " + str(i.code));
            const bool from_signed = i.code == 2 || i.code == 6, to_signed = i.code == 4;
            for (const auto& s : x.c) v.c.push_back(convert(from, from_signed, s, to, to_signed));
            return v;
        }
        case Op::Gep: {
            if (!get(0).choices.empty()) unsupported("address in a run-time choice of resources");
            std::vector<Value> indices;
            std::vector<uint32_t> types;
            for (size_t k = 1; k < i.args.size(); ++k) { indices.push_back(get(k)); types.push_back(type_of(k)); }
            return address(get(0), i.code, indices, types);
        }
        case Op::Select: {
            const auto x = get(0), y = get(1), condition = get(2);
            if (is_pointer(i.type)) {
                if (condition.c[0] == "true") return x;
                if (condition.c[0] == "false") return y;
                if ((!x.choices.empty() || !y.choices.empty() || x.root != y.root) && whole_resource(x) && whole_resource(y)) {
                    // 21D61 VideoStabilizationV2 fragmentTransformYYYY selects a
                    // constexpr sampler by a function constant.
                    add_choices(v.choices, y);
                    add_choices(v.choices, x);
                    v.root = v.choices[0];
                    std::string text;
                    const auto first = choice(x, v.choices, text), second = choice(y, v.choices, text);
                    if (!text.empty()) code_.push_back(text);
                    v.dynamic = emit("select i1 " + condition.c[0] + ", i32 " + first + ", i32 " + second);
                    return v;
                }
                if ((!x.buffers.empty() || !y.buffers.empty() || x.root != y.root) && buffer_pointer(x) && buffer_pointer(y)) {
                    add_buffers(v.buffers, x);
                    add_buffers(v.buffers, y);
                    v.root = v.buffers[0];
                    std::string text;
                    const auto first = buffer_choice(x, v.buffers, text), second = buffer_choice(y, v.buffers, text);
                    if (!text.empty()) code_.push_back(text);
                    v.which = emit("select i1 " + condition.c[0] + ", i32 " + first + ", i32 " + second);
                    const auto from = at(x), other = at(y);
                    v.dynamic = from == other ? from : emit("select i1 " + condition.c[0] + ", i32 " + from + ", i32 " + other);
                    return v;
                }
                if (x.root != y.root || x.root < 0) unsupported("selection between different memory objects");
                v.root = x.root;
                v.dynamic = emit("select i1 " + condition.c[0] + ", i32 " + at(x) + ", i32 " + at(y));
                return v;
            }
            std::vector<Leaf> list;
            (has_pointer(i.type) ? unsupported("select of an aggregate with pointers") : leaves(i.type, 0, list));
            for (size_t k = 0; k < x.c.size(); ++k)
                v.c.push_back(x.c[k] == y.c[k] ? x.c[k] : select(list[k].code, condition.c[condition.c.size() > 1 ? k : 0], x.c[k], y.c[k]));
            return v;
        }
        case Op::Extract: {
            const auto x = get(0), index = get(1);
            check_matrix_element(type_of(0), index);
            if (literal(index.c[0])) {
                const auto k = size_t(std::stoull(index.c[0]));
                return {{k < x.c.size() ? x.c[k] : bits_literal(code(i.type), 0)}};
            }
            const auto wanted = to_i32(code(type_of(1)), index.c[0], false);
            auto r = x.c.back();
            for (size_t k = x.c.size() - 1; k-- > 0;) r = select(code(i.type), compare("eq", 'i', wanted, str(int64_t(k))), x.c[k], r);
            return {{r}};
        }
        case Op::Insert: {
            auto x = get(0);
            const auto item = get(1), index = get(2);
            check_matrix_element(i.type, index);
            if (literal(index.c[0])) {
                const auto k = size_t(std::stoull(index.c[0]));
                if (k < x.c.size()) x.c[k] = item.c[0];
                return x;
            }
            const auto wanted = to_i32(code(type_of(2)), index.c[0], false);
            for (size_t k = 0; k < x.c.size(); ++k) x.c[k] = select(code(i.type), compare("eq", 'i', wanted, str(int64_t(k))), item.c[0], x.c[k]);
            return x;
        }
        case Op::Shuffle: {
            auto x = get(0);
            const auto y = get(1), order = get(2);
            x.c.insert(x.c.end(), y.c.begin(), y.c.end());
            for (const auto& s : order.c) {
                const auto k = uint32_t(std::stoll(s));
                v.c.push_back(k < x.c.size() ? x.c[k] : bits_literal(code(i.type), 0));
            }
            return v;
        }
        case Op::Compare: {
            if (is_pointer(type_of(0))) unsupported("pointer comparison");
            const auto x = get(0), y = get(1);
            const char c = code(type_of(0));
            for (size_t k = 0; k < x.c.size(); ++k) v.c.push_back(comparison(i.code, c, i.fast, x.c[k], y.c[k]));
            return v;
        }
        case Op::Alloca: {
            const auto count = get(0);
            if (!literal(count.c[0])) unsupported("dynamic stack allocation");
            v.root = new_array(i.code, 0, uint64_t(std::stoull(count.c[0])));
            const auto& r = roots_[v.root];
            prologue_ += "  " + r.name + " = alloca " + array_type(r) + ", align " + str(scalar_size(r.cell)) + "\n";
            return v;
        }
        case Op::Load:
            if (is_pointer(i.type)) {
                const auto p = get(0);
                if (thread_slot(p)) {
                    const auto found = stored_pointers_.find({p.root, p.offset});
                    if (found == stored_pointers_.end()) unsupported("pointer loaded from thread memory before a store");
                    return found->second;
                }
                return load_member(p, i.type);
            }
            if (has_pointer(i.type)) return load_with_pointers(get(0), i.type);
            return {load(get(0), i.type)};
        case Op::Store:
            if (is_pointer(i.code)) { store_pointer(get(0), get(1)); return {}; }
            if (has_pointer(i.code)) { store_with_pointers(get(0), i.code, get(1)); return {}; }
            store(get(0), i.code, get(1).c);
            return {};
        case Op::ExtractValue: {
            uint32_t found;
            const auto k = leaf_index(type_of(0), i.extra, found);
            const auto x = get(0);
            if (is_pointer(found)) {
                const auto p = x.pointers.find(k);
                if (p != x.pointers.end()) return {{},p->second.root,p->second.dynamic,p->second.offset};
                // Texture/sampler entry arguments are represented directly by
                // one resource root, although AIR wraps them in a record.
                if (k == 0 && x.root >= 0) return x;
                unsupported("missing aggregate pointer");
            }
            Value out{slice(x.c, k, leaf_count(found))};
            for (const auto& [j,p] : x.pointers) if (j >= k && j < k+leaf_count(found)) out.pointers[j-k] = p;
            return out;
        }
        case Op::InsertValue: {
            auto x = get(0);
            const auto item = get(1);
            uint32_t found;
            const auto k = leaf_index(type_of(0), i.extra, found);
            const auto count = leaf_count(found);
            std::erase_if(x.pointers,[&](const auto& p) { return p.first >= k && p.first < k+count; });
            if (!item.choices.empty() || !item.buffers.empty()) unsupported("run-time choice of resources inside an aggregate");
            if (is_pointer(found)) x.pointers[k] = {item.root,item.dynamic,item.offset};
            else {
                std::copy(item.c.begin(), item.c.end(), x.c.begin() + ptrdiff_t(k));
                for (const auto& [j,p] : item.pointers) x.pointers[k+j] = p;
            }
            return x;
        }
        case Op::Call: {
            const auto& callee = m_.functions.at(size_t(m_.values.at(i.code).bits));
            std::vector<Value> arguments;
            std::vector<uint32_t> types;
            for (auto id : i.args) {
                if (id == kNone) { arguments.push_back({}); types.push_back(kNone); continue; }
                arguments.push_back(value(&frame, id));
                types.push_back(value_type(&frame, id));
            }
            if (i.code == control_function_) return control_point(i, arguments, types);
            if (!callee.declaration) return inline_call(callee, std::move(arguments));
            return intrinsic(frame, callee.name, i, arguments, types);
        }
        case Op::AtomicRmw: {
            static const char* names[] = {"xchg", "add", "sub", "and", "", "or", "xor", "max.s", "min.s", "max.u", "min.u"};
            if (i.code >= std::size(names) || !*names[i.code]) unsupported("atomic operation " + str(i.code));
            return {{atomic(get(0), names[i.code], get(1).c[0])}};
        }
        case Op::Fence: unsupported("fence");
        default: unsupported("instruction");
        }
    }

    // --- control flow ---
    static std::vector<uint32_t> successors(const Block& b) {
        if (b.code.empty()) unsupported("empty block");
        const auto& last = b.code.back();
        return last.op == Op::Branch || last.op == Op::Switch ? last.extra : std::vector<uint32_t>{};
    }
    static std::vector<uint32_t> order(const Function& f) { // reverse post order: definitions first
        std::vector<uint32_t> post;
        std::vector<char> seen(f.blocks.size());
        std::vector<std::pair<uint32_t, size_t>> stack{{0, 0}};
        seen.at(0) = 1;
        while (!stack.empty()) {
            auto& [block, next] = stack.back();
            const auto list = successors(f.blocks[block]);
            if (next == list.size()) { post.push_back(block); stack.pop_back(); continue; }
            const auto target = list[list.size() - ++next];
            if (target >= f.blocks.size()) unsupported("branch target");
            if (!seen[target]) { seen[target] = 1; stack.push_back({target, 0}); }
        }
        std::reverse(post.begin(), post.end());
        return post;
    }
    Value inline_call(const Function& f, std::vector<Value> arguments) {
        if (++depth_ > 64) unsupported("recursion");
        Frame frame;
        frame.function = &f;
        frame.id = next_++;
        size_t count = f.first_constant - f.first_argument + f.constants.size();
        for (const auto& b : f.blocks) for (const auto& i : b.code) if (i.result != kNone) {
            count = std::max<size_t>(count, i.result - f.first_argument + 1);
            definitions_[{&f, i.result}] = &i;
        }
        frame.values.resize(count);
        frame.known.resize(count);
        for (size_t k = 0; k < arguments.size(); ++k) { frame.values[k] = std::move(arguments[k]); frame.known[k] = 1; }
        frame.exits.resize(f.blocks.size());
        frame.exit_chunks.resize(f.blocks.size());
        const auto blocks = order(f);
        std::vector<char> live(f.blocks.size());
        live.at(0) = 1;
        frame.done.assign(f.blocks.size(), 0);
        frame.skipped.assign(f.blocks.size(), 0);
        const auto reach = [&](uint32_t from, uint32_t to) { live.at(to) = 1; ++frame.taken[{from, to}]; };
        const auto label = [&](uint32_t b) { return "b" + std::to_string(frame.id) + "_" + std::to_string(b); };
        const std::string finish = "r" + std::to_string(frame.id);
        std::vector<PendingPhi> phis;
        std::vector<std::pair<std::string, Value>> returns;
        size_t return_count = 0;
        for (auto b : blocks) return_count += f.blocks[b].code.back().op == Op::Return;
        for (size_t position = 0; position < blocks.size(); ++position) {
            const auto b = blocks[position];
            if (!live[b]) { frame.skipped[b] = 1; continue; }
            frame.block = b;
            if (b) start(label(b));
            for (const auto& i : f.blocks[b].code) {
                const auto set = [&](Value v) {
                    if (i.result == kNone) return;
                    frame.values[i.result - f.first_argument] = std::move(v);
                    frame.known[i.result - f.first_argument] = 1;
                };
                if (i.op == Op::Phi) { set(phi(frame, i, phis)); continue; }
                if (i.op == Op::Return) {
                    returns.push_back({label_, i.args.empty() ? Value{} : value(&frame, i.args[0])});
                    if (return_count > 1 || position + 1 != blocks.size()) line("br label %" + finish);
                    continue;
                }
                // Such as the default of a switch over every value (RenderBox
                // uber_fragment). DXIL has no unreachable: it returns.
                if (i.op == Op::Unreachable) { line("ret void"); continue; }
                if (i.op == Op::Branch) {
                    const auto condition = i.args.empty() ? std::string("true") : value(&frame, i.args[0]).c[0];
                    if (condition == "true" || condition == "false") {
                        const auto target = i.extra.at(condition == "true" ? 0 : 1);
                        reach(b, target);
                        line("br label %" + label(target));
                    } else {
                        reach(b, i.extra[0]);
                        reach(b, i.extra[1]);
                        line("br i1 " + condition + ", label %" + label(i.extra[0]) + ", label %" + label(i.extra[1]));
                    }
                    frame.exits[b] = label_;
                    frame.exit_chunks[b] = code_.size() - 1;
                    continue;
                }
                if (i.op == Op::Switch) {
                    const char c = code(i.code);
                    if (c == 'l') need_int64();
                    const auto selector = value(&frame, i.args[0]).c[0];
                    if (const auto known = int_literal(c, selector)) { // a literal selector takes one edge
                        uint32_t target = i.extra[0];
                        for (size_t k = 1; k < i.extra.size(); ++k) {
                            const auto label_value = int_literal(c, value(&frame, i.args[k]).c[0]);
                            if (label_value && *label_value == *known) { target = i.extra[k]; break; }
                        }
                        reach(b, target);
                        line("br label %" + label(target));
                        frame.exits[b] = label_;
                        frame.exit_chunks[b] = code_.size() - 1;
                        continue;
                    }
                    std::string text = "switch " + typed(c, selector) + ", label %" + label(i.extra[0]) + " [";
                    reach(b, i.extra[0]);
                    for (size_t k = 1; k < i.extra.size(); ++k) {
                        text += " " + typed(c, value(&frame, i.args[k]).c[0]) + ", label %" + label(i.extra[k]);
                        reach(b, i.extra[k]);
                    }
                    line(text + " ]");
                    frame.exits[b] = label_;
                    frame.exit_chunks[b] = code_.size() - 1;
                    continue;
                }
                set(instruction(frame, i));
            }
            frame.done[b] = 1;
        }
        for (const auto& p : phis) {
            std::string text;
            // A phi lists a predecessor once per edge (LLVM); folded branches keep fewer edges.
            std::map<uint32_t, unsigned> used;
            for (size_t k = 0; k < p.instruction->args.size(); ++k) {
                const auto from = p.instruction->extra[k];
                const auto edge = frame.taken.find({from, p.block});
                if (edge == frame.taken.end() || used[from]++ >= edge->second) continue;
                const auto v = value(&frame, p.instruction->args[k]);
                std::string operand;
                if (is_pointer(p.instruction->type)) {
                    const auto& own = frame.values[p.instruction->result - f.first_argument];
                    if (!own.choices.empty()) {
                        std::string found;
                        const auto at = choice(v, own.choices, found);
                        // Found at the end of the predecessor, before its terminator.
                        if (!found.empty()) code_.at(frame.exit_chunks.at(from)).insert(0, found);
                        text += (text.empty() ? "[ " : ", [ ") + at + ", %" + frame.exits.at(from) + " ]";
                        continue;
                    }
                    if (!own.buffers.empty() && p.component) {
                        if (!buffer_pointer(v)) unsupported("pointer to different memory objects");
                        std::string found;
                        const auto at = buffer_choice(v, own.buffers, found);
                        if (!found.empty()) code_.at(frame.exit_chunks.at(from)).insert(0, found);
                        text += (text.empty() ? "[ " : ", [ ") + at + ", %" + frame.exits.at(from) + " ]";
                        continue;
                    }
                    if (own.buffers.empty() && (v.root != own.root || !v.buffers.empty())) unsupported("pointer to different memory objects");
                    operand = v.dynamic.empty() ? str(v.offset) : v.dynamic;
                    if (v.offset && !v.dynamic.empty()) {
                        // The sum is made at the end of the predecessor, before its terminator.
                        operand = name();
                        auto& chunk = code_.at(frame.exit_chunks.at(from));
                        chunk.insert(0, "  " + operand + " = add i32 " + v.dynamic + ", " + str(v.offset) + "\n");
                    }
                } else operand = v.c.at(p.component);
                text += (text.empty() ? "[ " : ", [ ") + operand + ", %" + frame.exits.at(from) + " ]";
            }
            code_[p.chunk] += text + "\n";
        }
        --depth_;
        if (returns.empty()) unsupported("function that does not return");
        if (return_count == 1) {
            if (f.blocks[blocks.back()].code.back().op != Op::Return) start(finish);
            return std::move(returns[0].second);
        }
        start(finish);
        Value v = returns[0].second;
        if (!v.pointers.empty()) unsupported("aggregate pointer with multiple returns");
        if (v.root >= 0) unsupported("function returning a pointer");
        const auto result = m_.types[f.type].element;
        std::vector<Leaf> list;
        if (!v.c.empty()) (has_pointer(result) ? unsupported("return of an aggregate with pointers") : leaves(result, 0, list));
        for (size_t k = 0; k < v.c.size(); ++k) {
            bool same = true;
            std::string text = std::string("phi ") + ll(list[k].code) + " ";
            for (size_t n = 0; n < returns.size(); ++n) {
                same = same && returns[n].second.c[k] == returns[0].second.c[k];
                text += (n ? ", [ " : "[ ") + returns[n].second.c[k] + ", %" + returns[n].first + " ]";
            }
            if (!same || !literal(v.c[k])) v.c[k] = emit(text);
        }
        return v;
    }
    Value phi(Frame& frame, const Instruction& i, std::vector<PendingPhi>& phis) {
        Value v;
        std::vector<size_t> incoming;
        // Edges from blocks not yet translated (loop back edges) may still run.
        for (size_t k = 0; k < i.args.size(); ++k) if (frame.may_take(i.extra.at(k))) incoming.push_back(k);
        // Only one edge runs: its value, defined in a block translated before.
        if (incoming.size() == 1 && frame.done.at(i.extra[incoming[0]])) return value(&frame, i.args[incoming[0]]);
        // Every edge that may run comes from a block translated before and
        // brings the same literals (a function constant loaded on each path,
        // 21D61 MPSImage lanczosVerticalScale): the phi is that constant, so
        // branches on it fold and the code they skip is not translated.
        if (!incoming.empty() && !has_pointer(i.type)) {
            bool same = true;
            Value first;
            for (size_t n = 0; n < incoming.size() && same; ++n) {
                if (!frame.done.at(i.extra[incoming[n]])) { same = false; break; }
                auto c = value(&frame, i.args[incoming[n]]);
                same = !c.c.empty() && c.root < 0 && c.dynamic.empty() &&
                       std::all_of(c.c.begin(), c.c.end(), [](const std::string& s) { return literal(s); });
                if (!same) break;
                if (n == 0) first = std::move(c);
                else same = c.c == first.c;
            }
            if (same) return first;
        }
        const auto place = [&](const char* type, size_t component) {
            const auto result = name();
            phis.push_back({code_.size(), &i, component, type, frame.block});
            code_.push_back("  " + result + " = phi " + type + " ");
            return result;
        };
        if (is_pointer(i.type)) {
            // Every operand a whole texture or sampler: the phi picks one.
            std::vector<int> choices;
            bool whole = !incoming.empty();
            for (auto k : incoming) {
                const auto id = i.args[k];
                const auto index = id - frame.function->first_argument;
                if (!as_constant(&frame, id) && !(index < frame.known.size() && frame.known[index])) { whole = false; break; }
                const auto c = value(&frame, id);
                if (!whole_resource(c)) { whole = false; break; }
                add_choices(choices, c);
            }
            if (whole) {
                v.root = choices[0];
                if (choices.size() == 1) return v;
                v.choices = std::move(choices);
                v.dynamic = place("i32", 0); // the position in `choices`, see the operands
                return v;
            }
            // The buffers of the operands known so far; one from a loop's back
            // edge must be among them (checked with the operands).
            std::vector<int> buffers;
            bool known = false;
            for (auto k : incoming) {
                const auto id = i.args[k];
                const auto index = id - frame.function->first_argument;
                if (!as_constant(&frame, id) && !(index < frame.known.size() && frame.known[index])) continue;
                const auto c = value(&frame, id);
                known = true;
                if (v.root < 0) v.root = c.root;
                if (buffer_pointer(c)) add_buffers(buffers, c);
            }
            // Specialization can leave just null pointers in a loop's
            // inactive streams. Keep their null root: the pending phi
            // still checks every back edge and memory() rejects access.
            if (!known) unsupported("pointer phi");
            if (buffers.size() > 1) {
                v.root = buffers[0];
                v.buffers = std::move(buffers);
                v.which = place("i32", 1);
            }
            v.dynamic = place("i32", 0); // the whole byte offset, see the operands
            return v;
        }
        std::vector<Leaf> list;
        (has_pointer(i.type) ? unsupported("phi of an aggregate with pointers") : leaves(i.type, 0, list));
        for (size_t k = 0; k < list.size(); ++k) v.c.push_back(place(ll(list[k].code), k));
        return v;
    }

    // --- entry point and metadata ---
    std::string node(const std::string& text) {
        for (size_t i = 0; i < metadata_.size(); ++i) if (metadata_[i] == text) return "!" + std::to_string(i);
        metadata_.push_back(text);
        return "!" + std::to_string(metadata_.size() - 1);
    }
    struct Element { std::string name; unsigned index = 0; char type = 'f'; unsigned semantic = 0, interpolation = 0, components = 4; int row = 0; bool used = true; };
    std::vector<Element> inputs_, outputs_;
    std::string signature(const std::vector<Element>& list) {
        if (list.empty()) return "null";
        std::string ids;
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& e = list[i];
            const int type = e.type == 'f' ? 9 : e.type == 'i' ? 4 : e.type == 'b' ? 1 : 5;
            const auto usage = e.used ? node("!{i32 3, i32 " + str((1 << e.components) - 1) + "}") : std::string("null");
            ids += (i ? ", " : "") + node("!{i32 " + str(int64_t(i)) + ", !\"" + e.name + "\", i8 " + str(type) + ", i8 " + str(e.semantic) +
                ", " + node("!{i32 " + str(e.index) + "}") + ", i8 " + str(e.interpolation) + ", i32 1, i8 " + str(e.components) +
                ", i32 " + str(e.row) + ", i8 " + str(e.row < 0 ? -1 : 0) + ", " + usage + "}");
        }
        return node("!{" + ids + "}");
    }
    std::string load_input(size_t element, unsigned column, bool geometry = false) {
        const char c = inputs_[element].type == 'f' ? 'f' : 'i';
        return op((std::string("loadInput.") + overload(c)).c_str(), ll(c), 4, Pure, "i32 " + str(int64_t(element)) + ", i32 0, i8 " + str(column) + (geometry ? ", i32 0" : ", i32 undef"));
    }
    void store_output(size_t element, unsigned column, const std::string& v) {
        const char c = outputs_[element].type == 'f' ? 'f' : 'i';
        op((std::string("storeOutput.") + overload(c)).c_str(), "void", 5, Writes,
           "i32 " + str(int64_t(element)) + ", i32 0, i8 " + str(column) + ", " + typed(c, v));
    }
    std::string attribute(const Metadata& n, std::string_view key) const { // value that follows a key
        for (size_t i = 0; i + 1 < n.items.size(); ++i) if (m_.text(n, i) == key) return std::string(m_.text(n, i + 1));
        return {};
    }
    bool has(const Metadata& n, std::string_view key) const {
        for (size_t i = 0; i < n.items.size(); ++i) if (m_.text(n, i) == key) return true;
        return false;
    }
    uint64_t number_after(const Metadata& n, std::string_view key) const {
        for (size_t i = 0; i + 1 < n.items.size(); ++i) if (m_.text(n, i) == key) return m_.integer(n, i + 1);
        throw std::runtime_error("AIR metadata without " + std::string(key));
    }
    char numeric_kind(uint32_t type, const Metadata& n) {
        if (is_float(code(type))) return 'f';
        const auto name = attribute(n, "air.arg_type_name");
        return name.starts_with("u") || name.starts_with("bool") ? 'u' : 'i';
    }
    std::string constant_word(unsigned index, unsigned words) {
        if (!constants_size_) {
            if (!options_.wave_size) {
                legacy_handles_ += "  %constants = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)\n";
                declarations_["createHandle"] = "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1\n";
            }
            declarations_["cbufferLoadLegacy.i32"] = "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) #1\n";
            types_["%dx.types.CBufRet.i32"] = "%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }\n";
        }
        constants_size_ = std::max(constants_size_, words * 4);
        // Root constants are fixed for the invocation. Emit only referenced
        // rows and words in the entry block so they dominate every use.
        auto& word = constant_words_.at(index);
        if (word.empty()) {
            auto& row = constant_rows_[index / 4];
            if (row.empty())
                row = emit_entry("call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %constants, i32 " + str(index / 4) + ")");
            word = emit_entry("extractvalue %dx.types.CBufRet.i32 " + row + ", " + str(index % 4));
        }
        return word;
    }
    // The number of the vertex or instance that the function runs for. Metal
    // counts from the base vertex and base instance, D3D12 from zero.
    std::string run_number(bool vertex, unsigned rate = 1) {
        out_.base_ids = true;
        const auto base = constant_word(vertex ? 0 : 1, 2);
        const unsigned semantic = vertex ? 1 : 2;
        size_t k = 0;
        while (k < inputs_.size() && inputs_[k].semantic != semantic) ++k;
        if (k == inputs_.size()) inputs_.push_back({vertex ? "SV_VertexID" : "SV_InstanceID", 0, 'u', semantic, 0, 1, int(k)});
        auto number = load_input(k, 0);
        if (rate > 1) number = arithmetic("udiv", 'i', number, str(int64_t(rate)));
        return add(number, base);
    }
    // The lanes of an attribute that D3D12's input assembler cannot read. Lanes
    // that the format lacks are 0, the fourth 1, as the input assembler's are.
    Value fetched_attribute(const FetchedAttribute& a, int buffer, uint32_t type) {
        Value p;
        p.root = buffer;
        p.offset = a.offset & ~3u;
        if (a.step == 1) p.dynamic = multiply(run_number(true), a.stride);
        else if (a.step == 2) p.dynamic = multiply(run_number(false, a.rate), a.stride);
        else if (a.step) unsupported("MTLVertexStepFunction " + str(int64_t(a.step)));
        std::map<unsigned, std::string> words;
        const auto field = [&](unsigned at, unsigned bytes) {
            // The binding bias is a multiple of four. With a word stride,
            // the byte lane within each fetched word is known even for an
            // unaligned attribute (e.g. three bytes starting at byte one).
            at += a.offset % 4;
            if ((!a.step || a.stride % 4 == 0) && at % 4 + bytes <= 4) {
                auto& word = words[at / 4];
                if (word.empty()) word = raw_load('i', p.root, buffer_at(p, at & ~3u), 1)[0];
                return bytes == 4 ? word : mask(shift_right(word, at % 4 * 8), (1u << 8 * bytes) - 1);
            }
            const auto offset = buffer_at(p, at);
            const auto word = raw_load('i', p.root, mask(offset, ~3u), 1)[0];
            const auto shift = multiply(mask(offset, 3), 8);
            const auto moved = literal(shift) ? shift_right(word, unsigned(std::stoll(shift))) : arithmetic("lshr", 'i', word, shift);
            return bytes == 4 ? moved : mask(moved, (1u << 8 * bytes) - 1);
        };
        const auto extended = [&](const std::string& x, unsigned bits) { // the low bits as a signed number
            const auto up = str(int64_t(32 - bits));
            return arithmetic("ashr", 'i', arithmetic("shl", 'i', x, up), up);
        };
        const auto scaled = [&](const std::string& x, unsigned bits, bool is_signed) { // to [0, 1] or [-1, 1]
            const auto r = arithmetic("fdiv", 'f', convert('i', is_signed, is_signed ? extended(x, bits) : x, 'f', true),
                                      number('f', double((1u << (bits - is_signed)) - 1)));
            return is_signed ? binary_op(35, 'f', r, number('f', -1)) : r;
        };
        std::vector<std::string> list;
        const char c = code(type);
        const bool whole = (ipa_whole_vertex_format(a.format) && !is_float(c)) || a.format == 43 || a.format == 44;
        // UChar, Char, both normalized, UShort, Short, both normalized, Half:
        // two to four lanes from 1 on, one lane from 45 on.
        const bool one = a.format >= 45 && a.format <= 53;
        if (a.format <= 27 || one) {
            const unsigned family = one ? a.format - 45 : (a.format - 1) / 3, count = one ? 1 : (a.format - 1) % 3 + 2;
            const unsigned bytes = family < 4 ? 1 : 2, kind = family == 8 ? 4 : family % 4;
            for (unsigned k = 0; k < count; ++k) {
                const auto x = field(k * bytes, bytes);
                list.push_back(kind == 4 ? op("legacyF16ToF32", "float", 131, Pure, "i32 " + x) : kind == 0 ? x :
                               kind == 1 ? extended(x, 8 * bytes) : scaled(x, 8 * bytes, kind == 3));
            }
            if (!whole && kind < 2) for (auto& x : list) x = convert('i', kind == 1, x, 'f', true);
        } else if (a.format >= 32 && a.format <= 39) { // Int, UInt
            for (unsigned k = 0; k <= a.format % 4; ++k) list.push_back(whole ? field(4 * k, 4) : convert('i', a.format < 36, field(4 * k, 4), 'f', true));
        } else {
            const auto word = field(0, 4);
            const auto bits = [&](unsigned at, unsigned count) { return mask(shift_right(word, at), (1u << count) - 1); };
            if (a.format == 40) { // Int1010102Normalized, x in the low bits
                for (unsigned k = 0; k < 4; ++k) list.push_back(scaled(bits(10 * k, k < 3 ? 10 : 2), k < 3 ? 10 : 2, true));
            } else if (a.format == 55) { // FloatRGB9E5: 9-bit mantissas times 2^(exponent - 24)
                const auto power = bitcast('i', {arithmetic("shl", 'i', add(bits(27, 5), "103"), "23")}, 'f', 1)[0];
                for (unsigned k = 0; k < 3; ++k) list.push_back(arithmetic("fmul", 'f', convert('i', false, bits(9 * k, 9), 'f', true), power));
            } else if (a.format == 43 || a.format == 44) { // UInt_VertexID, UInt_InstanceID
                list.push_back(word);
            } else unsupported("MTLVertexFormat " + str(int64_t(a.format)));
        }
        if (whole == is_float(c)) unsupported("MTLVertexFormat " + str(int64_t(a.format)) + " for an attribute of another kind");
        Value v;
        for (unsigned k = 0; k < lanes(type); ++k) {
            const auto x = k < list.size() ? list[k] : whole ? (k == 3 ? "1" : "0") : number('f', k == 3);
            v.c.push_back(whole ? from_i32(x, c) : convert('f', true, x, c, true));
        }
        return v;
    }
    Value integers(uint32_t type, const std::vector<std::string>& v) { // i32 values as the argument's type
        Value out;
        for (uint64_t k = 0; k < lanes(type); ++k) out.c.push_back(from_i32(k < v.size() ? v[size_t(k)] : "0", code(type)));
        return out;
    }
    // The domain stage has b0 space3 for the viewport, and b0 space5
    // for the patch draw. Like constant_word, hoist loads out of branches.
    std::string patch_word(unsigned index) {
        auto& word = patch_words_.at(index);
        if (word.empty()) {
            auto& row = patch_rows_[index / 4];
            if (row.empty())
                row = emit_entry("call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %draw, i32 " + str(index / 4) + ")");
            word = emit_entry("extractvalue %dx.types.CBufRet.i32 " + row + ", " + str(index % 4));
        }
        return word;
    }
    int patch_buffer(unsigned slot) {
        for (size_t i = 0; i < roots_.size(); ++i)
            if (roots_[i].kind == Root::Buffer && roots_[i].space == 5 && roots_[i].slot == slot) return int(i);
        Root r{Root::Buffer, slot};
        r.space = 5;
        roots_.push_back(std::move(r));
        return int(roots_.size() - 1);
    }
    std::string patch_count() {
        return options_.patch.points == kNone ? patch_word(8) : str(options_.patch.points);
    }
    std::string patch_id(unsigned lane = 0) { return load_input(0, lane, true); }
    const FetchedAttribute& patch_attribute(const Metadata& n, unsigned step, uint32_t type) {
        const auto loc = number_after(n, "air.location_index");
        const auto& list = options_.fetched;
        const auto it = std::find_if(list.begin(), list.end(), [&](const auto& a) { return a.location == loc; });
        if (it == list.end() || loc >= 31 || it->slot >= 31 || it->step != step || it->rate != 1)
            throw LinkError("missing patch attribute or incompatible step function/rate at " + std::to_string(loc));
        const auto& a = *it;
        // Match metal_tessellation.py attribute_load: exact 32-bit lanes.
        const unsigned count = 1 + a.format % 4;
        const std::string base = a.format < 32 ? "float" : a.format < 36 ? "int" : "uint";
        if (a.format < 28 || a.format > 39 || a.offset % 4 || a.stride % 4 || a.stride > 2048 ||
            uint64_t(a.offset) + count * 4 > a.stride || lanes(type) != count || code(type) != (a.format < 32 ? 'f' : 'i') ||
            attribute(n, "air.arg_type_name") != base + (count == 1 ? "" : str(count)))
            throw LinkError("unsupported patch attribute format, type or layout at " + str(a.location));
        return a;
    }
    Value patch_load(const FetchedAttribute& a, const std::string& index) {
        const auto bias = mask(shift_right(patch_word(9 + a.slot / 16), 2 * (a.slot % 16)), 3);
        const auto at = add(add(multiply(index, a.stride), str(a.offset)), multiply(bias, 4));
        return {raw_load(a.format < 32 ? 'f' : 'i', patch_buffer(2 + a.slot), at, 1 + a.format % 4)};
    }
    Value control_point(const Instruction& i, const std::vector<Value>& args, const std::vector<uint32_t>& types) {
        const auto& result = m_.types.at(i.type);
        if (args.size() != 2 || code(types[0]) != 'i' || lanes(types[0]) != 1 || !is_pointer(types[1]) ||
            args[1].root < 0 || roots_.at(args[1].root).kind != Root::Control || args[1].offset ||
            !args[1].dynamic.empty() || !args[1].choices.empty() || !args[1].buffers.empty() ||
            result.kind != Type::Struct || result.members.size() != control_fields_.size())
            unsupported("patch control point accessor signature or pointer");
        auto cp = add(arithmetic("mul", 'i', patch_id(), patch_count()), args[0].c.at(0));
        if (options_.control_index) {
            const bool half = options_.control_index == 1;
            const auto at = add(patch_word(5), multiply(cp, half ? 2 : 4));
            cp = raw_load('i', patch_buffer(1), mask(at, ~3u), 1)[0];
            if (half) cp = mask(arithmetic("lshr", 'i', cp, multiply(mask(at, 2), 8)), 65535);
        }
        Value v;
        for (const auto* field : control_fields_) {
            const auto part = patch_load(*field, cp);
            v.c.insert(v.c.end(), part.c.begin(), part.c.end());
        }
        return v;
    }
    Value patch_argument(const Metadata& n, uint32_t type);
    Value argument(const Metadata& n, uint32_t type);
    std::string point_geometry(const std::vector<Element>& vertex_outputs, size_t size_slot);
    std::string finish_module(const std::string& resources, const std::string& entry, const std::string& stage, unsigned minor);
    std::vector<std::string> position_; // fragment SV_Position
    const std::vector<std::string>& fragment_position() {
        if (position_.empty()) for (unsigned k = 0; k < 4; ++k) position_.push_back(load_input(0, k));
        return position_;
    }
    // SV_SampleIndex (dx.op.sampleIndex): declared once in the input signature.
    std::string sample_index() {
        if (std::none_of(inputs_.begin(), inputs_.end(), [](const Element& e) { return e.semantic == 12; }))
            inputs_.push_back({"SV_SampleIndex", 0, 'u', 12, 1, 1, -1});
        return op("sampleIndex.i32", "i32", 90, Pure, "");
    }
    // A function constant may determine [[texture(n)]], [[sampler(n)]],
    // [[buffer(n)]] or [[color(n)]], and the length of an array_ref of them
    // (MPSImage does both). In 21D61 AIR the number is then a pointer
    // to the i32 in addrspace(2) written by llvm.global_ctors, not its id.
    uint32_t location_number(const Metadata& n, size_t at) const {
        const auto& c = m_.values.at(m_.value(n, at));
        if (c.kind != Constant::Global) return uint32_t(m_.integer(n, at));
        const auto& g = m_.globals.at(size_t(c.bits));
        const auto& t = m_.types.at(g.type);
        if (!m_.specialized || g.address_space != 2 || t.kind != Type::Int || t.bits != 32) unsupported("nonliteral location");
        const auto it = m_.global_bytes.find(uint32_t(c.bits));
        if (it == m_.global_bytes.end() || it->second.size() != sizeof(uint32_t)) unsupported("unresolved location");
        uint32_t number;
        std::memcpy(&number, it->second.data(), sizeof number);
        return number;
    }
    // [[color(n)]] of an output, or of an argument that reads the attachment.
    unsigned color_slot(const Metadata& n, size_t at) const {
        const auto slot = location_number(n, at);
        if (slot > 7 && m_.values.at(m_.value(n, at)).kind == Constant::Global)
            throw LinkError("specialized color attachment outside the eight there are");
        return unsigned(slot);
    }
    // An argument or output whose function constant predicate is false (air_constants.cpp).
    bool disabled(const Metadata& n) const { return m_.disabled.contains(uint32_t(&n - m_.metadata.data())); }
public:
    std::vector<std::pair<const Metadata*, uint32_t>> output_list(const Metadata& entry, uint32_t result);
    std::vector<Varying> varyings(const Metadata& entry, uint32_t result);
    std::vector<Varying> inputs(const Metadata& entry, const Function& f);
};

std::pair<const Metadata*, char> entry_of(const Module& m) {
    for (auto [name, stage] : {std::pair{"air.vertex", 'v'}, {"air.fragment", 'p'}, {"air.kernel", 'c'}})
        if (auto* list = m.find_named(name)) {
            if (list->size() != 1) unsupported("library module with several entry points");
            return {&m.node(list->at(0)), stage};
        }
    unsupported("function type (only vertex, fragment and kernel)");
}
const Function& entry_function(const Module& m, const Metadata& entry) {
    const auto& v = m.values.at(m.value(entry, 0));
    if (v.kind != Constant::Function) throw std::runtime_error("AIR entry point metadata");
    return m.functions.at(size_t(v.bits));
}

std::vector<std::pair<const Metadata*, uint32_t>> Translator::output_list(const Metadata& entry, uint32_t result) {
    std::vector<std::pair<const Metadata*, uint32_t>> list;
    const auto& outputs = m_.node(entry.items.at(1));
    const auto& t = m_.types.at(result);
    if (outputs.items.empty()) return list;
    if (t.kind != Type::Struct) {
        if (outputs.items.size() != 1) throw std::runtime_error("AIR output metadata");
        list.push_back({&m_.node(outputs.items[0]), result});
        return list;
    }
    if (outputs.items.size() != t.members.size()) unsupported("nested output structure");
    for (size_t i = 0; i < t.members.size(); ++i) list.push_back({&m_.node(outputs.items[i]), t.members[i]});
    return list;
}
std::vector<Varying> Translator::varyings(const Metadata& entry, uint32_t result) {
    std::vector<Varying> list;
    for (const auto& [n, type] : output_list(entry, result)) {
        if (disabled(*n)) continue;
        const auto kind = m_.text(*n, 0);
        // MSL 5.10: the fragment sees the original viewport index even if
        // rasterization clamps it. Link both indices as flat uint varyings,
        // independent of the placement of the D3D system semantics.
        if (kind == "air.viewport_array_index" || kind == "air.render_target_array_index") {
            list.push_back({std::string(kind), 'u', 1});
            continue;
        }
        if (kind != "air.vertex_output") continue;
        if (m_.types[type].kind == Type::Array || m_.types[type].kind == Type::Struct) unsupported("array or structure varying");
        list.push_back({std::string(m_.text(*n, 1)), numeric_kind(type, *n), unsigned(lanes(type))});
    }
    return list;
}

std::vector<Varying> Translator::inputs(const Metadata& entry, const Function& f) {
    std::vector<Varying> list;
    for (auto id : m_.node(entry.items.at(2)).items) {
        const auto& n = m_.node(id);
        const auto type = m_.types.at(f.type).members.at(size_t(m_.integer(n, 0)));
        if (m_.text(n, 1) == "air.fragment_input" && !disabled(n)) list.push_back({std::string(m_.text(n, 2)), numeric_kind(type, n), unsigned(lanes(type))});
    }
    return list;
}

Value Translator::patch_argument(const Metadata& n, uint32_t type) {
    const auto kind = m_.text(n, 1);
    if (kind == "air.position_in_patch") {
        Value value;
        const unsigned count = options_.patch.type == 1 ? 3 : 2;
        if (lanes(type) != count || code(type) != 'f') unsupported("position_in_patch type");
        for (unsigned k = 0; k < count; ++k)
            value.c.push_back(op("domainLocation.f32", "float", 105, Pure, "i8 " + str(k)));
        return value;
    }
    if (kind == "air.patch_id" || kind == "air.instance_id" || kind == "air.base_instance") {
        if (lanes(type) != 1 || (code(type) != 'i' && code(type) != 's')) unsupported("patch ID type");
        return integers(type, {patch_id(kind == "air.patch_id" ? 0 : kind == "air.instance_id" ? 1 : 2)});
    }
    const auto field = [&](const Metadata& node, size_t at, unsigned step, uint32_t t) -> const FetchedAttribute& {
        if (m_.text(node, at) != "air.location_index" || m_.integer(node, at + 2) != 1)
            unsupported("patch attribute array or location");
        const auto& a = patch_attribute(node, step, t);
        if (patch_locations_ & (1u << a.location)) unsupported("duplicate patch attribute");
        patch_locations_ |= 1u << a.location;
        return a;
    };
    if (kind == "air.patch_input") return patch_load(field(n, 2, 3, type), patch_id());
    if (kind == "air.patch_control_point_input") {
        // The compiler supplies the accessor as a function reference. Its
        // mangled name and the name of the control-point type are immaterial.
        const auto& accessor = m_.node(n.items.at(2));
        if (!is_pointer(type) || !options_.patch.points || m_.text(accessor, 0) != "air.patch_control_point_function" ||
            accessor.items.size() != 2 || control_function_ != kNone) unsupported("patch control point input");
        const auto id = m_.value(accessor, 1);
        const auto& c = m_.values.at(id);
        if (c.kind != Constant::Function || !m_.functions.at(size_t(c.bits)).declaration)
            unsupported("patch control point function definition");
        const auto& result = m_.types.at(m_.types.at(m_.functions.at(size_t(c.bits)).type).element);
        if (result.kind != Type::Struct || result.members.size() + 3 != n.items.size())
            unsupported("patch control point field list");
        for (size_t k = 0; k < result.members.size(); ++k)
            control_fields_.push_back(&field(m_.node(n.items[k + 3]), 0, 4, result.members[k]));
        control_function_ = id;
        Value value;
        value.root = int(roots_.size());
        roots_.push_back({Root::Control});
        return value;
    }
    unsupported("domain shader argument " + std::string(kind));
}

Value Translator::argument(const Metadata& n, uint32_t type) {
    if (options_.patch.type) return patch_argument(n, type);
    const auto kind = std::string(m_.text(n, 1));
    const auto root = [&](Root r) {
        r.group = argument_group_;
        r.group_offset = argument_group_ < 0 ? 0 : argument_offset_;
        for (size_t k = 0; k < roots_.size(); ++k) {
            const auto& old = roots_[k];
            if (r.slot == kNone) break; // disabled arguments do not alias one another
            if (old.kind != r.kind || old.slot != r.slot || old.name != r.name || old.group != r.group || old.range != r.range || old.mip_of != r.mip_of) continue;
            if (old.writable != r.writable || old.shape.kind != r.shape.kind || old.component != r.component)
                throw LinkError("incompatible declarations for the same resource binding");
            Value v; v.root = int(k); return v;
        }
        roots_.push_back(std::move(r)); Value v; v.root = int(roots_.size() - 1); return v;
    };
    const auto location_index = [&](size_t at) -> unsigned {
        // No slot, also when the initializer stores -1 or when an argument in
        // use has the same one (one texture slot for each kind of source).
        if (m_.specialized && disabled(n)) return kNone;
        const auto& c = m_.values.at(m_.value(n, at));
        if (c.kind != Constant::Global) return unsigned(m_.integer(n, at));
        if (kind != "air.texture" && kind != "air.sampler" && kind != "air.buffer") unsupported("nonliteral resource location");
        const uint32_t slot = location_number(n, at);
        const unsigned limit = kind == "air.texture" ? 128 : kind == "air.sampler" ? 16 : 31;
        const auto count = location_number(n, at + 1);
        if (slot >= limit || !count || count > limit - slot)
            throw LinkError("specialized resource location outside binding range");
        return slot;
    };
    const auto location = [&] {
        for (size_t i = 0; i + 2 < n.items.size(); ++i) if (m_.text(n, i) == "air.location_index") {
            if (argument_group_ >= 0) return unsigned(m_.integer(n, i + 1)) + argument_element_; // one element of a member
            if (!disabled(n) && location_number(n, i + 2) != 1) unsupported("array of resources");
            return location_index(i + 1);
        }
        throw std::runtime_error("AIR resource without a location");
    };
    // array<T, N> [[texture(n)]] / [[sampler(n)]] bound directly: N registers.
    const auto direct_array = [&]() -> unsigned {
        if (argument_group_ >= 0) return argument_count_;
        for (size_t i = 0; i + 2 < n.items.size(); ++i)
            if (m_.text(n, i) == "air.location_index") return m_.specialized && disabled(n) ? 1 : unsigned(location_number(n, i + 2));
        return 1;
    };
    const auto first_location = [&] {
        if (argument_group_ >= 0) return location();
        for (size_t i = 0; i + 2 < n.items.size(); ++i) if (m_.text(n, i) == "air.location_index") return location_index(i + 1);
        throw std::runtime_error("AIR resource without a location");
    };
    const bool writable = has(n, "air.read_write") || has(n, "air.write");
    // [[raster_order_group]] needs rasterizer ordered views, which are not
    // emitted; the device reports raster order groups as unsupported.
    if (has(n, "air.raster_order_group")) unsupported("raster order group");
    if (kind == "air.buffer") {
        if (m_.types.at(type).bits == 3) {
            // MPSNeuralNetwork 21D61 removes scratch memory through a
            // function constant (convolution) or air.arg_unused (pooling).
            // Neither needs a length. As with disabled device buffers,
            // any surviving access still fails in buffer_handle().
            if (disabled(n) || has(n, "air.arg_unused")) return root({Root::Buffer, kNone, writable});
            // [[threadgroup(n)]]: memory of the length the encoder set with
            // setThreadgroupMemoryLength:atIndex: (MTLComputeCommandEncoder.h),
            // shared by the group. DXIL declares groupshared memory with a
            // static size, so each length set is its own translation.
            const auto index = location();
            if (out_.stage != 'c') unsupported("threadgroup memory argument outside a kernel");
            if (index >= options_.threadgroup_memory.size()) unsupported("threadgroup memory index " + str(index));
            const uint32_t bytes = options_.threadgroup_memory[index];
            if (!bytes) unsupported("threadgroup memory argument " + str(index) + " without a length");
            // An opaque pointer names no element: bytes.
            auto element = m_.types.at(type).element;
            if (short_cells_ & (1u << index)) element = m_.integer_type(16);
            else if (element == kNone) element = m_.integer_type(8);
            if (!m_.size(element)) unsupported("threadgroup memory argument element type");
            if (auto it = threadgroup_arguments_.find(index); it != threadgroup_arguments_.end()) {
                Value v; v.root = it->second; return v;
            }
            const int id = new_array(element, 3, (bytes + m_.size(element) - 1) / m_.size(element));
            const auto& r = roots_[id];
            // A kernel that never touches the memory (21D61 MPSImage
            // MinFilter2Radius0) declares none: DXIL rejects the unused one.
            constant_globals_.emplace_back(r.name, r.name + " = external addrspace(3) global " + array_type(r) + ", align " + str(scalar_size(r.cell)) + "\n");
            threadgroup_arguments_[index] = id;
            Value v; v.root = id; return v;
        }
        return root({Root::Buffer, location(), writable});
    }
    if (kind == "air.indirect_buffer") {
        // An argument buffer. Its plain data is read like any buffer's; the
        // resource members listed by air.struct_type_info (offset, size,
        // array length, type, name, "air.indirect_argument", node) are bound
        // when a pointer is loaded from their offset (load_member).
        if (argument_group_ >= 0) unsupported("argument buffer inside an argument buffer");
        const auto v = root({Root::Buffer, location(), writable});
        auto& members = indirect_[v.root];
        for (size_t i = 0; i + 1 < n.items.size(); ++i)
            if (m_.text(n, i) == "air.struct_type_info") indirect_members(m_.node(n.items[i + 1]), 0, 0, members);
        return v;
    }
    if (kind == "air.texture") {
        auto name = attribute(n, "air.arg_type_name");
        const unsigned count = direct_array();
        if (name.starts_with("array<") && name.rfind(',') != std::string::npos) name = name.substr(6, name.rfind(',') - 6);
        else if (name.starts_with("array_ref<") && name.ends_with('>')) name = name.substr(10, name.size() - 11);
        Root r{Root::Texture, count > 1 ? first_location() : location(), writable};
        if (count > 1 && writable && (argument_group_ >= 0 || out_.stage != 'c' ||
            r.slot >= 128 || count > 128 - r.slot)) unsupported("writable texture array binding");
        r.range = count;
        r.write_only = has(n, "air.write") && !has(n, "air.read_write");
        r.shape = writable ? writable_shape(shape_of(name)) : shape_of(name);
        const auto element = name.substr(name.find('<') + 1);
        r.component = element.starts_with("int") || element.starts_with("short") ? 'i' :
                      element.starts_with("uint") || element.starts_with("ushort") ? 'u' : 'f';
        const auto v = root(std::move(r));
        if (count > 1) resource_arrays_[v.root] = &n;
        return v;
    }
    if (kind == "air.sampler") {
        if (const unsigned count = direct_array(); count > 1) {
            Root r{Root::Sampler, first_location()};
            r.range = count;
            const auto v = root(std::move(r));
            resource_arrays_[v.root] = &n;
            return v;
        }
        return root({Root::Sampler, location()});
    }
    if (kind == "air.vertex_input") {
        for (const auto& a : options_.fetched) if (a.location == location()) {
            return fetched_attribute(a, root({Root::Buffer, a.slot, false}).root, type);
        }
        Element e{"ATTR", location(), numeric_kind(type, n), 0, 0, unsigned(lanes(type)), int(inputs_.size())};
        inputs_.push_back(e);
        Value v;
        const char c = code(type);
        for (unsigned k = 0; k < e.components; ++k) {
            const auto x = load_input(inputs_.size() - 1, k);
            v.c.push_back(e.type == 'f' ? convert('f', true, x, c, true) : from_i32(x, c));
        }
        return v;
    }
    if (kind == "air.vertex_id" || kind == "air.instance_id" || kind == "air.base_vertex" || kind == "air.base_instance") {
        const bool vertex = kind.find("vertex") != std::string::npos;
        if (kind.find("base") == std::string::npos) {
            for (const auto& a : options_.fetched) if (a.format == (vertex ? 43u : 44u))
                return fetched_attribute(a, root({Root::Buffer, a.slot, false}).root, type);
            return integers(type, {run_number(vertex)});
        }
        out_.base_ids = true;
        return integers(type, {constant_word(vertex ? 0 : 1, 2)});
    }
    if (kind == "air.position") {
        auto p = fragment_position();
        // Metal: (x, y, z, 1/w). D3D12: (x, y, z, w).
        p[3] = fast("fdiv", 'f', number('f', 1), p[3]);
        // A yInvert pass (bit 4 of word 2) draws flipped in y: the window y of
        // the pass is the target height (word 3) minus this one.
        if (out_.stage == 'p' && lanes(type) >= 2) {
            const auto inverted = compare("ne", 'i', mask(constant_word(2, 4), 16), "0");
            const auto height = bitcast('i', {constant_word(3, 4)}, 'f', 1)[0];
            p[1] = select('f', inverted, fast("fsub", 'f', height, p[1]), p[1]);
        }
        Value v;
        for (uint64_t k = 0; k < lanes(type); ++k) v.c.push_back(convert('f', true, p[size_t(k)], code(type), true));
        return v;
    }
    if (out_.stage == 'p' && (kind == "air.viewport_array_index" || kind == "air.render_target_array_index")) {
        const auto& list = *options_.vertex_outputs;
        for (size_t i = 0; i < list.size(); ++i) if (list[i].name == kind) {
            inputs_[1+i].used = true;
            return integers(type, {load_input(1+i, 0)});
        }
        if (kind == "air.viewport_array_index") return integers(type, {"0"});
        throw LinkError("fragment render target index is not written by the vertex function");
    }
    if (kind == "air.point_coord") {
        if (out_.stage != 'p' || lanes(type) != 2) unsupported("point coordinate type");
        const size_t index = 1 + options_.vertex_outputs->size();
        // Bit 3 of word 2 of b0, space3 (pixel stage): y' = 1 - y, for a render
        // pass with pointCoordYFlipEnabled (SPI; the GL renderer flips y).
        const auto y = load_input(index, 1);
        const auto flip = compare("ne", 'i', mask(constant_word(2, 3), 8), "0");
        return {{convert('f',true,load_input(index,0),code(type),true),
                 convert('f',true,select('f', flip, fast("fsub", 'f', number('f', 1), y), y),code(type),true)}};
    }
    if (kind == "air.fragment_input") {
        const auto name = std::string(m_.text(n, 2));
        const auto& list = *options_.vertex_outputs;
        size_t index = 0;
        while (index < list.size() && list[index].name != name) ++index;
        if (index == list.size()) throw LinkError("fragment input " + name + " is not written by the vertex function");
        auto& e = inputs_.at(1 + index);
        if ((e.type == 'f') != (numeric_kind(type, n) == 'f')) throw LinkError("fragment input " + name + " has another type than the vertex output");
        const bool flat = has(n, "air.flat"), linear = !has(n, "air.no_perspective");
        if (flat || e.type != 'f') out_.flat_inputs = true;
        if (e.type == 'f') e.interpolation = flat ? 1 : has(n, "air.sample") ? (linear ? 6 : 7) : has(n, "air.centroid") ? (linear ? 3 : 5) : (linear ? 2 : 4);
        e.used = true;
        Value v;
        const char c = code(type);
        for (unsigned k = 0; k < lanes(type); ++k) {
            if (k >= e.components) { v.c.push_back(bits_literal(c, 0)); continue; }
            const auto x = load_input(1 + index, k);
            v.c.push_back(e.type == 'f' ? convert('f', true, x, c, true) : from_i32(x, c));
        }
        return v;
    }
    if (kind == "air.render_target") {
        // Framebuffer fetch: the colour written so far, read from a copy of the attachment.
        // With a multisample pipeline it is the colour of the sample being
        // shaded; reading SV_SampleIndex runs the function once per sample,
        // as Metal does for a function that reads its multisample attachment.
        // An ordered view holds the same colour and takes the colour written
        // here too (TranslateOptions::ordered_attachments).
        const auto slot = color_slot(n, 2);
        const bool multisample = options_.samples > 1, ordered = slot < 8 && (out_.ordered_slots >> slot & 1);
        Root r{Root::Texture, slot};
        r.shape = shape_of(multisample ? "texture2d_ms<float>" : "texture2d<float>");
        const char c = code(type);
        r.component = numeric_kind(type, n);
        r.name = "attachment";
        r.writable = r.ordered = ordered;
        roots_.push_back(r);
        const int id = int(roots_.size() - 1);
        const auto& p = fragment_position();
        const auto x = cast("fptosi", 'f', p[0], 'i'), y = cast("fptosi", 'f', p[1], 'i');
        const char component = r.component == 'f' ? 'f' : 'i';
        const auto result = result_type(component);
        const auto level_or_sample = ordered ? std::string("undef") : multisample ? sample_index() : std::string("0");
        if (ordered) {
            loads_uav_ = true;
            ordered_roots_[slot] = {id, x, y};
        }
        const auto sample = op((std::string("textureLoad.") + overload(component)).c_str(), result, 66, Reads, handle(id) +
                               ", i32 " + level_or_sample + ", i32 " + x + ", i32 " + y + ", i32 undef, i32 undef, i32 undef, i32 undef");
        Value v;
        for (uint64_t k = 0; k < lanes(type); ++k)
            v.c.push_back(convert(component, true, emit("extractvalue " + result + " " + sample + ", " + str(int64_t(k))), c, true));
        return v;
    }
    if (kind == "air.front_facing") {
        inputs_.push_back({"SV_IsFrontFace", 0, 'u', 13, 1, 1, int(inputs_.size())});
        return integers(type, {select('i', compare("ne", 'i', load_input(inputs_.size() - 1, 0), "0"), "1", "0")});
    }
    if (kind == "air.sample_id") return integers(type, {sample_index()});
    if (kind == "air.thread_index_in_simdgroup") return integers(type, {lane_index()});
    if (kind == "air.threads_per_simdgroup") return integers(type, {lane_count()});
    if (kind == "air.thread_index_in_quadgroup") return integers(type, {mask(lane_index(), 3)});
    if (out_.stage == 'c') {
        // Metal numbers SIMD-groups and quads by thread_index_in_threadgroup
        // (Metal Shading Language §5.2.3.6): consecutive indices fill a
        // group, as D3D drivers pack a threadgroup into waves.
        const auto& g = options_.threadgroup;
        const auto threads = str(int64_t(g[0]) * g[1] * g[2]);
        const auto groups = [&](const std::string& width) {
            return arithmetic("udiv", 'i', add(threads, arithmetic("sub", 'i', width, "1")), width);
        };
        if (kind == "air.simdgroup_index_in_threadgroup")
            return integers(type, {arithmetic("udiv", 'i', op("flattenedThreadIdInGroup.i32", "i32", 96, Pure, ""), lane_count())});
        if (kind == "air.simdgroups_per_threadgroup" || kind == "air.dispatch_simdgroups_per_threadgroup")
            return integers(type, {groups(lane_count())});
        if (kind == "air.quadgroup_index_in_threadgroup")
            return integers(type, {shift_right(op("flattenedThreadIdInGroup.i32", "i32", 96, Pure, ""), 2)});
        if (kind == "air.quadgroups_per_threadgroup" || kind == "air.dispatch_quadgroups_per_threadgroup")
            return integers(type, {groups("4")});
    }
    if (out_.stage == 'c') {
        const auto vector = [&](unsigned opcode) {
            std::vector<std::string> v;
            for (uint64_t k = 0; k < lanes(type); ++k) {
                if (opcode == 93 && k < grid_ids_.size() && !grid_ids_[k].empty()) v.push_back(grid_ids_[k]);
                else v.push_back(position(opcode, unsigned(k)));
            }
            return integers(type, v);
        };
        const auto& g = options_.threadgroup;
        if (kind == "air.thread_position_in_grid") return vector(93);
        if (kind == "air.threadgroup_position_in_grid") return vector(94);
        if (kind == "air.thread_position_in_threadgroup") return vector(95);
        if (kind == "air.thread_index_in_threadgroup") return integers(type, {op("flattenedThreadIdInGroup.i32", "i32", 96, Pure, "")});
        if (kind == "air.threads_per_threadgroup" || (kind == "air.dispatch_threads_per_threadgroup"))
            return integers(type, {str(g[0]), str(g[1]), str(g[2])});
        if (kind == "air.threads_per_grid") return integers(type, {constant_word(0, 3), constant_word(1, 3), constant_word(2, 3)});
        if (kind == "air.threadgroups_per_grid") {
            std::vector<std::string> v;
            for (unsigned k = 0; k < 3; ++k)
                v.push_back(arithmetic("udiv", 'i', add(constant_word(k, 3), str(int64_t(g[k]) - 1)), str(g[k])));
            return integers(type, v);
        }
    }
    unsupported("argument " + kind);
}

Translation Translator::run() {
    const auto [entry, stage] = entry_of(m_);
    for (const auto& f : m_.functions)
        if (f.name.starts_with("air.simdgroup_matrix_8x8_")) has_matrices_ = true;
    const auto patch = options_.patch;
    if (stage == 'v' ? vertex_patch(m_) != patch : patch.type != 0)
        throw LinkError("AIR patch domain or control point count disagrees with the pipeline");
    if (patch.type) {
        if (options_.control_index > 2 || options_.wave_size) unsupported("patch index type or wave size");
        inputs_.push_back({"IPA_IDS", 0, 'u', 0, 1, 3, 0});
    }
    out_.stage = stage;
    out_.shader_minor = options_.wave_size ? 6 : 2;
    const auto& f = entry_function(m_, *entry);
    if (f.declaration) throw std::runtime_error("AIR entry point without a body");
    uint64_t flags = 0;
    for (size_t i = 3; i < entry->items.size(); ++i) {
        const auto text = m_.text(*entry, i);
        // [[early_fragment_tests]]: DXIL ForceEarlyDepthStencil (shader flag
        // 0x8). The VectorKit library of 21D61 names it without the "air."
        // prefix, in a node of its own.
        if (text == "air.early_fragment_tests" || text == "early_fragment_tests") flags |= 8;
        else if (text.empty() && m_.metadata.at(entry->items[i]).kind == Metadata::Node) {
            const auto& n = m_.node(entry->items[i]);
            const auto key = m_.text(n, 0);
            if (patch.type && key == "air.patch") continue;
            if (key == "air.max_work_group_size") out_.max_total_threads = unsigned(m_.integer(n, 1));
            else if ((key == "air.early_fragment_tests" || key == "early_fragment_tests") && n.items.size() == 1) flags |= 8;
            else unsupported("function attribute " + std::string(key));
        } else if (!text.empty()) unsupported("function attribute " + std::string(text));
    }
    // 21D61 Metal validateWithDevice (compute: 0x1879b85f8) asserts on a
    // function whose needsFunctionConstantValues is set; the text is Metal's.
    if (m_.find_named("air.function_constants") && !m_.specialized)
        throw std::invalid_argument("function cannot be used to build a pipeline state. Use newFunctionWithName:constantValues:... "
                                    "to get the specialized function");
    if (stage == 'p') {
        if (!options_.vertex_outputs) throw std::invalid_argument("fragment translation without vertex outputs");
        inputs_.push_back({"SV_Position", 0, 'f', 3, 4, 4, 0, true});
        int row = 1;
        for (const auto& v : *options_.vertex_outputs) {
            inputs_.push_back({"USR", unsigned(row - 1), v.type, 0, v.type == 'f' ? 2u : 1u, v.components, row, false});
            ++row;
        }
        for (auto id : m_.node(entry->items.at(2)).items) if (m_.text(m_.node(id), 1) == "air.point_coord" && !disabled(m_.node(id))) {
            inputs_.push_back({"POINTCOORD", 0, 'f', 0, 4, 2, row, true});
            out_.point_coordinates = true;
            break;
        }
    }
    std::string outside;
    auto physical = options_.threadgroup;
    if (stage == 'c' && (physical[1] > 1 || physical[2] > 1)) {
        for (const auto& fn : m_.functions)
            if (fn.name.starts_with("air.simd") || fn.name.starts_with("air.quad_") ||
                fn.name.starts_with("llvm.agx2.")) linear_group_ = true;
        for (auto id : m_.node(entry->items.at(2)).items) {
            const auto kind = m_.text(m_.node(id), 1);
            if (kind.ends_with("_in_simdgroup") || kind.ends_with("_in_quadgroup") ||
                kind == "air.simdgroup_index_in_threadgroup" || kind == "air.quadgroup_index_in_threadgroup")
                linear_group_ = true;
        }
        if (linear_group_) physical = {physical[0] * physical[1] * physical[2], 1, 1};
    }
    if (stage == 'c' && options_.partial_groups) {
        // Metal.m recordGrid dispatches ceil(grid / group) groups per axis.
        // An axis with one thread per group never has excess lanes.
        for (unsigned k = 0; k < 3; ++k) {
            if (options_.threadgroup[k] == 1) continue;
            grid_ids_[k] = position(93, k);
            const auto beyond = compare("uge", 'i', grid_ids_[k], constant_word(k, 3));
            outside = outside.empty() ? beyond : emit("or i1 " + outside + ", " + beyond);
        }
    }
    if (!outside.empty()) {
        line("br i1 " + outside + ", label %done, label %inside");
        start("inside");
    }
    const auto result_id = m_.types.at(f.type).element;
    const auto outputs = output_list(*entry, result_id);
    if (stage == 'p' && options_.ordered_attachments && options_.samples == 1) {
        // The attachments read and written. A coverage mask decides after the
        // function which pixels take the colour; an ordered write cannot.
        unsigned read = 0, written = 0;
        bool masked = false;
        for (auto id : m_.node(entry->items.at(2)).items) {
            const auto& n = m_.node(id);
            if (m_.text(n, 1) == "air.render_target" && !disabled(n)) if (const auto slot = color_slot(n, 2); slot < 8) read |= 1u << slot;
        }
        for (const auto& [n, type] : outputs) {
            if (disabled(*n)) continue;
            const auto kind = m_.text(*n, 0);
            if (kind == "air.render_target") { if (const auto slot = color_slot(*n, 1); slot < 8) written |= 1u << slot; }
            else if (kind == "air.sample_mask") masked = true;
            else if (kind == "air.depth" || kind == "air.stencil") out_.ordered_late = true;
        }
        if (!masked) out_.ordered_slots = read & written;
    }
    // Arguments, by parameter index.
    const auto parameters = m_.types.at(f.type).members;
    std::vector<Value> arguments(parameters.size());
    for (auto id : m_.node(entry->items.at(2)).items) {
        const auto& n = m_.node(id);
        const auto index = size_t(m_.integer(n, 0));
        const auto kind = m_.text(n, 1);
        // A disabled input does not exist: the function only reads it under
        // its predicate, so the value is never used. A disabled resource keeps
        // its declaration so that such unreachable code still translates; the
        // client binds nothing there. A disabled imageblock is no resource
        // either (21D61 MPSImage lanczosVerticalScale: [[imageblock_data]]
        // only when isLossyCompressed): like an input, it does not exist.
        if (disabled(n) && kind != "air.buffer" && kind != "air.texture" && kind != "air.sampler")
            arguments.at(index) = zero(parameters.at(index));
        else arguments.at(index) = argument(n, parameters.at(index));
        // The window depth is observable when the function uses the z of its
        // [[position]] argument: any use of a parameter of three or more lanes.
        if (stage == 'p' && kind == "air.position" && !disabled(n) && lanes(parameters.at(index)) >= 3) {
            const uint32_t value = f.first_argument + uint32_t(index);
            for (const auto& b : f.blocks) for (const auto& i : b.code)
                if (std::find(i.args.begin(), i.args.end(), value) != i.args.end()) out_.window_depth = true;
        }
    }
    if (patch.type && size_t(std::popcount(patch_locations_)) != options_.fetched.size())
        throw LinkError("unused or duplicate patch attribute descriptor");
    size_t point_size_slot = 0;
    if (stage == 'v') {
        out_.outputs = varyings(*entry, result_id);
        outputs_.push_back({"SV_Position", 0, 'f', 3, 4, 4, 0});
        for (size_t i = 0; i < out_.outputs.size(); ++i) {
            const auto& v = out_.outputs[i];
            outputs_.push_back({"USR", unsigned(i), v.type, 0, v.type == 'f' ? 2u : 1u, v.components, int(i + 1)});
        }
        for (const auto& [n, type] : outputs) if (m_.text(*n, 0) == "air.point_size" && !disabled(*n)) {
            if (patch.type) unsupported("point size on a patch");
            if (lanes(type) != 1) unsupported("point size type");
            point_size_slot = outputs_.size();
            outputs_.push_back({"POINTSIZE", 0, 'f', 0, 2, 1, int(point_size_slot)});
            break;
        }
    }
    const auto result = inline_call(f, std::move(arguments));
    size_t leaf = 0, varying = 0;
    bool position = false;
    for (const auto& [n, type] : outputs) {
        const auto kind = m_.text(*n, 0);
        const auto count = leaf_count(type);
        const auto v = slice(result.c, leaf, count);
        leaf += count;
        if (disabled(*n)) continue; // the output does not exist for these constants
        const auto put = [&](size_t element) {
            const char c = code(type);
            for (unsigned k = 0; k < outputs_[element].components; ++k)
                store_output(element, k, outputs_[element].type == 'f' ? convert(c, true, v.at(k), 'f', true)
                                                                       : to_i32(c, v.at(k), outputs_[element].type == 'i'));
        };
        const auto declare = [&](Element e) {
            outputs_.push_back(std::move(e));
            put(outputs_.size() - 1);
        };
        if (stage == 'v') {
            if (kind == "air.position") {
                // A Metal viewport may map depth with znear > zfar and may have a
                // negative height or width. Where D3D12 cannot, the draw orders the
                // depth range and makes the size positive, and sets bits in word 2
                // of b0, space3 for the same window coordinates:
                //   1: z' = w - z (zfar + (1 - z/w)(znear - zfar) = znear + z/w (zfar - znear))
                //   2: y' = -y   (top + h + |h|(1 - y)/2 = top + h(1 + y)/2 with h < 0)
                //   4: z' = z + b (w - z), b the float in word 3, before 1:
                //      OpenGL clip space (-w <= z <= w). With b = 1/2 the depth
                //      range is 2 znear - zfar to zfar; with b = znear/zfar it is
                //      0 to zfar (d3d12_draw.cpp).
                //   8: x' = -x   (left + w + |w|(1 + x)/2 = left + w(1 - x)/2 with w < 0)
                position = true;
                std::vector<std::string> p;
                for (unsigned k = 0; k < 4; ++k) p.push_back(convert(code(type), true, v.at(k), 'f', true));
                const auto flags = constant_word(2, 4);
                const auto flip_z = compare("ne", 'i', mask(flags, 1), "0"), flip_y = compare("ne", 'i', mask(flags, 2), "0");
                const auto flip_x = compare("ne", 'i', mask(flags, 8), "0");
                const auto gl_z = compare("ne", 'i', mask(flags, 4), "0");
                const auto blend = bitcast('i', {constant_word(3, 4)}, 'f', 1)[0];
                p[2] = select('f', gl_z, arithmetic("fadd", 'f', p[2], arithmetic("fmul", 'f', blend, arithmetic("fsub", 'f', p[3], p[2]))), p[2]);
                p[2] = select('f', flip_z, arithmetic("fsub", 'f', p[3], p[2]), p[2]);
                p[1] = select('f', flip_y, arithmetic("fsub", 'f', number('f', 0), p[1]), p[1]);
                p[0] = select('f', flip_x, arithmetic("fsub", 'f', number('f', 0), p[0]), p[0]);
                for (unsigned k = 0; k < 4; ++k) store_output(0, k, p[k]);
                out_.viewport_flips = true;
            }
            else if (kind == "air.vertex_output") put(1 + varying++);
            else if (kind == "air.point_size") put(point_size_slot);
            else if (kind == "air.clip_distance") {
                if (count > 8) unsupported("clip distance count");
                out_.clip_distances = unsigned(count);
                for (size_t at = 0; at < count; at += 4) {
                    const auto n4 = unsigned(std::min<size_t>(4, count - at));
                    outputs_.push_back({"SV_ClipDistance", unsigned(at / 4), 'f', 6, 2, n4, int(outputs_.size())});
                    for (unsigned k = 0; k < n4; ++k) store_output(outputs_.size() - 1, k, v[at + k]);
                }
            } else if (kind == "air.render_target_array_index" || kind == "air.viewport_array_index") {
                const bool target = kind == "air.render_target_array_index";
                flags |= 0x200;
                put(1 + varying++);
                auto index = to_i32(code(type), v.at(0), false);
                // MSL 5.2.3 and 5.10: invalid layer -> 0, viewport -> last.
                // The fragment input above retains the unclamped value.
                const auto bounds = constant_word(2, 4);
                const auto last = target ? shift_right(bounds, 8) : mask(shift_right(bounds, 4), 15);
                index = select('i', compare("ugt", 'i', index, last), target ? "0" : last, index);
                outputs_.push_back({target ? "SV_RenderTargetArrayIndex" : "SV_ViewportArrayIndex", 0, 'u',
                                    target ? 4u : 5u, 1, 1, int(outputs_.size())});
                store_output(outputs_.size() - 1, 0, index);
            } else unsupported("vertex output " + std::string(kind));
        } else if (stage == 'p') {
            if (kind == "air.render_target") {
                const auto slot = color_slot(*n, 1);
                if (slot > 7 || has(*n, "air.index")) unsupported("fragment output index");
                declare({"SV_Target", slot, numeric_kind(type, *n), 16, 0, unsigned(lanes(type)), int(slot)});
                if (const auto ordered = ordered_roots_.find(slot); ordered != ordered_roots_.end()) {
                    const auto& view = ordered->second;
                    const char component = roots_[view.root].component == 'f' ? 'f' : 'i';
                    std::string values;
                    for (size_t k = 0; k < 4; ++k)
                        values += ", " + typed(component, k < lanes(type) ? convert(code(type), true, v.at(k), component, true)
                                                                         : bits_literal(component, 0));
                    op((std::string("textureStore.") + overload(component)).c_str(), "void", 67, Writes, handle(view.root) +
                       ", i32 " + view.x + ", i32 " + view.y + ", i32 undef" + values + ", i8 15");
                }
            } else if (kind == "air.depth") {
                const auto qualifier = attribute(*n, "air.depth_qualifier");
                // depth_argument(less) and (greater) promise a direction so that
                // depth can be tested early. D3D's SV_DepthLessEqual and
                // SV_DepthGreaterEqual also require SV_Position at the centroid,
                // which would move Metal's pixel-center position in partly
                // covered multisample pixels. SV_Depth writes the same depth.
                if (!qualifier.empty() && qualifier != "air.any" && qualifier != "air.less" && qualifier != "air.greater")
                    unsupported("depth qualifier " + qualifier);
                declare({"SV_Depth", 0, 'f', 17u, 0, 1, -1});
            } else if (kind == "air.sample_mask") declare({"SV_Coverage", 0, 'u', 14, 0, 1, -1});
            else if (kind == "air.stencil") { flags |= 0x800; declare({"SV_StencilRef", 0, 'u', 20, 0, 1, -1}); }
            else unsupported("fragment output " + std::string(kind));
        } else unsupported("kernel output");
    }
    if (patch.type && !position) unsupported("domain shader without a position");
    if (stage == 'v' && !position) for (unsigned k = 0; k < 4; ++k) store_output(0, k, number('f', 0));
    if (!outside.empty()) { line("br label %done"); start("done"); }
    line("ret void");
    if (stage == 'p') inputs_[0].used = !position_.empty();
    if (out_.ordered_slots) {
        // A fragment that fails the depth or stencil test must not write its
        // ordered view. Test first, unless the function has a say in it.
        flags |= 0x40000;
        out_.ordered_late = !(flags & 8) && (out_.ordered_late || declarations_.contains("discard"));
        if (!out_.ordered_late) flags |= 8;
    }

    // Members of argument buffers take the registers that the function's own
    // arguments leave free. The renderer fills them from the handles stored
    // in the buffer.
    {
        bool taken[3][128]{}; // Root::Buffer, Root::Texture, Root::Sampler
        constexpr unsigned limits[] = {31, 128, 16};
        for (const auto& r : roots_)
            if (r.kind <= Root::Sampler && r.group < 0 && r.mip_of < 0 && r.name != "attachment" && !(r.kind == Root::Sampler && r.space))
                for (unsigned k = r.slot; k < r.slot + r.range && k < 128; ++k) taken[r.kind][k] = true;
        for (auto& r : roots_) if (r.kind <= Root::Sampler && r.group >= 0) {
            unsigned slot = 0, free = 0; // the first run of r.range free registers
            for (unsigned k = 0; k < limits[r.kind] && free < r.range; ++k) {
                free = taken[r.kind][k] ? 0 : free + 1;
                if (free == 1) slot = k;
            }
            if (free < r.range) unsupported("argument buffer members beyond the binding registers of a stage");
            for (unsigned k = 0; k < r.range; ++k) taken[r.kind][slot + k] = true;
            r.slot = slot;
        }
    }

    // Resources, in the order of their first use.
    const auto texture_type = [&](const Root& r) {
        static const char* names[] = {"", "Texture1D", "Texture2D", "Texture2DMS", "Texture3D", "TextureCube", "Texture1DArray",
                                      "Texture2DArray", "Texture2DMSArray", "TextureCubeArray", "Buffer"};
        const std::string element = r.component == 'f' ? "float" : r.component == 'i' ? "int" : "unsigned int";
        const std::string full = std::string("%\"class.") + (r.writable ? "RW" : "") + names[r.shape.kind] + "<vector<" + element + ", 4>" +
                                 (r.shape.samples ? ", 0>\"" : " >\"");
        types_[full] = full + " = type { <4 x " + (r.component == 'f' ? "float" : "i32") + "> }\n";
        return full;
    };
    const auto resource_rows = [&](const std::vector<int>& list, bool writable) {
        if (list.empty()) return std::string("null");
        std::string ids;
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& r = roots_[list[i]];
            const bool attachment = r.name == "attachment", buffer = r.kind == Root::Buffer;
            std::string type, tags = "null";
            if (buffer) {
                type = writable ? "%struct.RWByteAddressBuffer" : "%struct.ByteAddressBuffer";
                types_[type] = type + " = type { i32 }\n";
            } else {
                type = texture_type(r);
                if (r.ordered) {
                    const auto unordered = types_.at(type);
                    const auto name = "%\"class.RasterizerOrdered" + type.substr(std::strlen("%\"class.RW"));
                    types_[name] = name + unordered.substr(type.size());
                    type = name;
                }
                tags = node("!{i32 0, i32 " + str(r.component == 'f' ? 9 : r.component == 'i' ? 4 : 5) + "}");
            }
            // A range is declared through an array symbol, as DXC does for an array of resources.
            const auto symbol = r.range > 1 ? "[" + str(int64_t(r.range)) + " x " + type + "]" : type;
            ids += (i ? ", " : "") + node("!{i32 " + str(int64_t(i)) + ", " + symbol + "* undef, !\"\", i32 " + str(space_of(r)) +
                ", i32 " + str(r.slot) + ", i32 " + str(int64_t(r.range)) + ", i32 " + str(buffer ? 11 : int(r.shape.kind)) +
                (writable ? std::string(", i1 false, i1 false, i1 ") + (r.ordered ? "true, " : "false, ") : ", i32 0, ") + tags + "}");
            if (buffer && r.space == 5) continue; // bound by tessellation::encode
            Resource resource{attachment ? Resource::Attachment : buffer ? Resource::Buffer : Resource::Texture, r.slot, writable, false,
                              buffer ? 0u : r.shape.dimension(), srgb_capable(r)};
            resource.argument_buffer = r.group;
            resource.argument_offset = r.group_offset;
            if (r.write_only && srgb_capable(r)) resource.configuration = "write_only";
            for (unsigned k = 0; k < r.range; ++k) {
                auto element = resource;
                element.slot = r.mip_of >= 0 ? unsigned(r.mip_of) : r.slot + k;
                if (r.mip_of >= 0) element.level = int(k);
                else if (r.group >= 0 && r.range > 1) element.element = true, element.argument_offset += 8 * k;
                out_.resources.push_back(element);
            }
        }
        return node("!{" + ids + "}");
    };
    const auto srvs = resource_rows(srvs_, false), uavs = resource_rows(uavs_, true);
    std::string cbvs = "null", samplers = "null";
    if (constants_size_) {
        types_["%constants"] = "%constants = type { [" + str(constants_size_ / 4) + " x i32] }\n";
        auto ids = node("!{i32 0, %constants* undef, !\"\", i32 3, i32 0, i32 1, i32 " + str(constants_size_) + ", null}");
        if (patch.type && std::any_of(patch_rows_.begin(), patch_rows_.end(), [](const auto& row) { return !row.empty(); })) {
            types_["%patch"] = "%patch = type { [11 x i32] }\n";
            ids += ", " + node("!{i32 1, %patch* undef, !\"\", i32 5, i32 0, i32 1, i32 44, null}");
            legacy_handles_ += "  %draw = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 1, i32 0, i1 false)\n";
        }
        cbvs = node("!{" + ids + "}");
    }
    if (!samplers_.empty()) {
        std::string ids;
        for (size_t i = 0; i < samplers_.size(); ++i) {
            const auto& r = roots_[samplers_[i]];
            const std::string type = r.comparison ? "%struct.SamplerComparisonState" : "%struct.SamplerState";
            types_[type] = type + " = type { i32 }\n";
            const auto symbol = r.range > 1 ? "[" + str(int64_t(r.range)) + " x " + type + "]" : type;
            ids += (i ? ", " : "") + node("!{i32 " + str(int64_t(i)) + ", " + symbol + "* undef, !\"\", i32 " + str(space_of(r)) + ", i32 " + str(r.slot) +
                ", i32 " + str(int64_t(r.range)) + ", i32 " + str(r.comparison) + ", null}");
            Resource resource{r.sampler_state.empty() ? Resource::Sampler : Resource::ConstantSampler, r.slot, false, r.comparison, 0, false, r.integer_sampler ? r.float_sampler ? 2u : 1u : 0u};
            resource.configuration = r.sampler_state;
            resource.argument_buffer = r.group;
            resource.argument_offset = r.group_offset;
            for (unsigned k = 0; k < r.range; ++k) {
                auto element = resource;
                element.slot = r.slot + k;
                if (r.group >= 0 && r.range > 1) element.element = true, element.argument_offset += 8 * k;
                out_.resources.push_back(element);
            }
        }
        samplers = node("!{" + ids + "}");
    }
    if (uses_raw_) flags |= 0x10;
    if (programmable_offsets_) flags |= uint64_t(1) << 34;
    // WaveOps follows the wave and quad operations declared: a lane count known
    // in advance is a literal and needs none.
    for (const auto& [function, text] : declarations_)
        if (function.starts_with("wave") || function.starts_with("quad")) flags |= 0x80000;
    // The validator counts what is left: a value whose uses all folded is not there.
    // So does a local variable that nothing reads or writes.
    const auto narrow = [](const std::string& text) {
        return (text.find("half") != std::string::npos || text.find("i16") != std::string::npos) && text.find(" = alloca ") == std::string::npos;
    };
    if (uses_half_ && (narrow(prologue_) || std::any_of(code_.begin(), code_.end(), narrow))) flags |= 0x800020;
    // DXIL ShaderFlags::Int64Ops (distinct from the container's SFI0).
    if (wide_ && std::any_of(code_.begin(), code_.end(), [](const auto& s) { return s.find("i64") != std::string::npos; }))
        flags |= 0x100000;
    if (loads_uav_) flags |= 0x2000;
    // More than 8 UAV registers, ranges counted whole (per-level texture views).
    unsigned uav_registers = 0;
    for (const int root : uavs_) uav_registers += roots_[root].range;
    if (uav_registers > 8) flags |= 0x8000;
    if (uses_uav_ && stage == 'v') flags |= 0x10000;
    const bool any = !srvs_.empty() || !uavs_.empty() || constants_size_ || !samplers_.empty();
    const auto resources = any ? node("!{" + srvs + ", " + uavs + ", " + cbvs + ", " + samplers + "}") : std::string("null");
    const auto in = signature(inputs_), out = signature(outputs_);
    std::string factors = "null";
    if (patch.type) {
        // Match the HS patch-constant signature generated by metal_tessellation.py.
        const auto edge = patch.type + 2;
        const auto factor = [&](unsigned id, const char* name, unsigned rows, unsigned first) {
            std::string indices = "i32 0";
            for (unsigned k = 1; k < rows; ++k) indices += ", i32 " + str(k);
            return node("!{i32 " + str(id) + ", !\"" + name + "\", i8 9, i8 " + str(25 + id) +
                        ", " + node("!{" + indices + "}") + ", i8 0, i32 " + str(rows) + ", i8 1, i32 " +
                        str(first) + ", i8 " + str(rows == 1 ? 0 : 3) + ", null}");
        };
        factors = node("!{" + factor(0, "SV_TessFactor", edge, 0) + ", " +
                       factor(1, "SV_InsideTessFactor", patch.type, edge) + "}");
    }
    const auto signatures = stage == 'c' ? std::string("null") : node("!{" + in + ", " + out + ", " + factors + "}");
    std::string properties = flags ? "i32 0, i64 " + std::to_string(flags) : "";
    if (patch.type) properties += (flags ? ", " : "") + std::string("i32 2, ") +
        node("!{i32 " + str(patch.type + 1) + ", i32 1}"); // DS state: domain, one identity
    if (stage == 'c') properties += (flags ? ", " : "") + std::string("i32 4, ") +
        node("!{i32 " + str(physical[0]) + ", i32 " + str(physical[1]) + ", i32 " + str(physical[2]) + "}");
    if (out_.shader_minor >= 6) {
        // DXIL 1.6 entry property 11 constrains the wave of this exact PSO.
        // That shader model creates handles from bindings and annotates them
        // with DxilResourceProperties (including comparison samplers).
        if (options_.wave_size) properties += ", i32 11, " + node("!{i32 " + str(options_.wave_size) + "}");
        declarations_.erase("createHandle");
        std::string handles;
        const auto bind = [&](std::string& out, const std::string& name, unsigned slot, unsigned range, unsigned space, unsigned cls,
                              const std::string& index, bool non_uniform, unsigned properties0, unsigned properties1) {
            out += "  " + name + "_binding = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, "
                   "%dx.types.ResBind { i32 " + str(slot) + ", i32 " + str(int64_t(slot) + range - 1) + ", i32 " + str(space) +
                   ", i8 " + str(cls) + " }, i32 " + index + ", i1 " + (non_uniform ? "true" : "false") + ")\n";
            out += "  " + name + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " +
                   name + "_binding, %dx.types.ResourceProperties { i32 " + str(properties0) + ", i32 " + str(properties1) + " })\n";
        };
        const auto bind_root = [&](std::string& out, const std::string& name, const Root& r, const std::string& index, bool non_uniform) {
            if (r.kind == Root::Sampler) {
                bind(out, name, r.slot, r.range, space_of(r), 3, index, non_uniform, 14 | (r.comparison ? 0x8000 : 0), 0);
            } else {
                const bool buffer = r.kind == Root::Buffer;
                const unsigned kind = buffer ? 11u : r.shape.kind;
                const unsigned component = r.component == 'f' ? 9u : r.component == 'i' ? 4u : 5u;
                bind(out, name, r.slot, r.range, space_of(r), r.writable ? 1 : 0, index, non_uniform, kind | (r.writable ? 0x1000 : 0) | (r.ordered ? 0x2000 : 0),
                     buffer ? 0 : component | (4u << 8));
            }
        };
        for (const auto& r : roots_) if (!r.handle.empty()) bind_root(handles, r.handle, r, str(r.slot), false);
        for (auto& e : element_handles_) {
            std::string text = element_register(e);
            bind_root(text, e.name, roots_[e.root], e.index, !literal(e.index));
            e.marker = "  " + e.marker + "\n";
            for (auto& chunk : code_) if (chunk == e.marker) { chunk = text; break; }
        }
        if (constants_size_) bind(handles, "%constants", 0, 1, 3, 2, "0", false, 13, constants_size_);
        if (!handles.empty()) {
            types_["%dx.types.ResBind"] = "%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
            types_["%dx.types.ResourceProperties"] = "%dx.types.ResourceProperties = type { i32, i32 }\n";
            declarations_["createHandleFromBinding"] = "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) #0\n";
            declarations_["annotateHandle"] = "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) #0\n";
            prologue_.insert(0, handles);
        }
    } else {
        std::string handles = legacy_handles_; // the constants
        const std::vector<int>* lists[] = {&srvs_, &uavs_, nullptr, &samplers_}; // by resource class
        for (unsigned cls = 0; cls < 4; ++cls)
            for (size_t i = 0; lists[cls] && i < lists[cls]->size(); ++i) {
                const auto& r = roots_[(*lists[cls])[i]];
                handles += "  " + r.handle + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 " + str(cls) + ", i32 " +
                           str(int64_t(i)) + ", i32 " + str(r.slot) + ", i1 false)\n";
            }
        // Elements of resource arrays, where they are used.
        for (auto& e : element_handles_) {
            const auto& r = roots_[e.root];
            const int cls = r.kind == Root::Sampler ? 3 : r.writable ? 1 : 0;
            const auto first = element_register(e);
            const auto text = first + "  " + e.name + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 " + str(cls) + ", i32 " +
                              str(int64_t(r.range_id)) + ", i32 " + e.index + ", i1 " + (literal(e.index) ? "false" : "true") + ")\n";
            for (auto& chunk : code_) if (chunk == "  " + e.marker + "\n") { chunk = text; break; }
        }
        prologue_.insert(0, handles);
    }
    const auto entry_id = node("!{void ()* @main, !\"main\", " + signatures + ", " + resources + ", " +
                               (properties.empty() ? "null" : node("!{" + properties + "}")) + "}");
    out_.text = finish_module(any ? resources : "", entry_id, patch.type ? "ds" : stage == 'v' ? "vs" : stage == 'p' ? "ps" : "cs", out_.shader_minor);
    if (point_size_slot) out_.point_geometry = Translator(m_, {}).point_geometry(outputs_, point_size_slot);
    return std::move(out_);
}

std::string Translator::finish_module(const std::string& resources, const std::string& entry_id, const std::string& stage, unsigned shader_minor) {
    const auto minor = str(shader_minor);
    const auto version = node(std::string("!{i32 1, i32 ") + minor + "}"), validator = node("!{i32 1, i32 8}");
    const auto model = node(std::string("!{!\"") + stage + "\", i32 6, i32 " + minor + "}");

    std::string text;
    text = "target datalayout = \"e-m:e-p:32:32-i1:32-i8:8-i16:16-i32:32-i64:64-f16:16-f32:32-f64:64-n8:16:32:64\"\n"
           "target triple = \"dxil-ms-dx\"\n%dx.types.Handle = type { i8* }\n";
    for (const auto& [key, definition] : types_) text += definition;
    std::string body = prologue_;
    for (const auto& chunk : code_) body += chunk;
    // Constant globals whose loads all folded to literals, and groupshared
    // memory nothing uses, are left out: the validator rejects unused
    // internal declarations.
    for (const auto& [name, declaration] : constant_globals_) {
        bool used = false;
        for (size_t at = body.find(name); at != std::string::npos && !used; at = body.find(name, at + 1)) {
            const char next = at + name.size() < body.size() ? body[at + name.size()] : ' ';
            used = !std::isalnum(static_cast<unsigned char>(next)) && next != '_' && next != '.';
        }
        if (used) globals_ += declaration;
    }
    text += globals_ + "define void @main() {\nentry:\n" + body;
    text += "}\n";
    for (const auto& [key, declaration] : declarations_) text += declaration;
    text += "attributes #0 = { nounwind readnone }\nattributes #1 = { nounwind readonly }\nattributes #2 = { nounwind }\n"
            "attributes #3 = { noduplicate nounwind }\n";
    text += "!dx.version = !{" + version + "}\n!dx.valver = !{" + validator + "}\n!dx.shaderModel = !{" + model + "}\n";
    if (!resources.empty()) text += "!dx.resources = !{" + resources + "}\n";
    text += "!dx.entryPoints = !{" + entry_id + "}\n";
    for (size_t i = 0; i < metadata_.size(); ++i) text += "!" + std::to_string(i) + " = " + metadata_[i] + "\n";
    return text;
}

// A D3D12 geometry invocation receives one post-transform vertex. Retain its
// register layout and forward its varyings, replacing point size with UV.
std::string Translator::point_geometry(const std::vector<Element>& vertex_outputs, size_t size_slot) {
    inputs_ = outputs_ = vertex_outputs;
    for (auto& element : inputs_) element.used = true;
    outputs_[size_slot] = {"POINTCOORD", 0, 'f', 0, 4, 2, int(size_slot), true};
    std::vector<std::vector<std::string>> values(inputs_.size());
    for (size_t i = 0; i < inputs_.size(); ++i)
        for (unsigned k = 0; k < inputs_[i].components; ++k) values[i].push_back(load_input(i,k,true));
    const auto& pos = values[0];
    const auto& size = values[size_slot][0];
    const auto size_w = fast("fmul",'f',size,pos[3]);
    const auto dx = fast("fmul",'f',size_w,cast("bitcast",'i',constant_word(0,2),'f'));
    const auto dy = fast("fmul",'f',size_w,cast("bitcast",'i',constant_word(1,2),'f'));
    prologue_.insert(0,legacy_handles_);
    // Clip the original point center before expanding. Depth clipping and
    // user clip distances remain common to all four corners.
    auto visible = compare("ogt",'f',size,float_literal(0));
    const auto neg_w = fast("fsub",'f',float_literal(0),pos[3]);
    for (unsigned k = 0; k != 2; ++k) {
        visible = arithmetic("and",'b',visible,compare("oge",'f',pos[k],neg_w));
        visible = arithmetic("and",'b',visible,compare("ole",'f',pos[k],pos[3]));
    }
    line("br i1 " + visible + ", label %corners, label %done");
    start("corners");
    for (unsigned corner = 0; corner < 4; ++corner) {
        for (size_t i = 0; i < outputs_.size(); ++i) for (unsigned k = 0; k < outputs_[i].components; ++k) {
            std::string value;
            if (i == size_slot) value = float_literal((corner >> k) & 1);
            else if (i == 0 && k == 0) value = fast((corner & 1) ? "fadd" : "fsub", 'f', pos[0], dx);
            else if (i == 0 && k == 1) value = fast((corner & 2) ? "fsub" : "fadd", 'f', pos[1], dy);
            else value = values[i][k];
            store_output(i,k,value);
        }
        op("emitStream","void",97,Writes,"i8 0");
    }
    line("br label %done");
    start("done");
    line("ret void");
    types_["%constants"] = "%constants = type { [2 x i32] }\n";
    const auto cbv = node("!{i32 0, %constants* undef, !\"\", i32 3, i32 0, i32 1, i32 8, null}");
    const auto resources = node("!{null, null, " + node("!{" + cbv + "}") + ", null}");
    const auto signatures = node("!{" + signature(inputs_) + ", " + signature(outputs_) + ", null}");
    // DXIL geometry state: point input, four output vertices, one stream,
    // triangle strip output, one instance.
    const auto properties = node("!{i32 1, " + node("!{i32 1, i32 4, i32 1, i32 5, i32 1}") + "}");
    const auto entry = node("!{void ()* @main, !\"main\", " + signatures + ", " + resources + ", " + properties + "}");
    return finish_module(resources, entry, "gs", 2);
}
} // namespace

bool reads_lanes(const Module& module) {
    const auto any = [&](auto... prefixes) {
        return std::any_of(module.functions.begin(), module.functions.end(), [&](const auto& f) { return (f.name.starts_with(prefixes) || ...); });
    };
    if (any("air.simdgroup_matrix_8x8_", "llvm.agx2.")) return false;
    if (any("air.simd", "air.quad_")) return true;
    const auto [entry, stage] = entry_of(module);
    if (stage != 'c') return false;
    for (auto id : module.node(entry->items.at(2)).items)
        if (const auto kind = module.text(module.node(id), 1); kind.find("simdgroup") != std::string::npos || kind.find("quadgroup") != std::string::npos)
            return true;
    return false;
}

Translation translate(Module& module, const TranslateOptions& given) {
    auto options = given;
    if (options.narrow_wave_size && reads_lanes(module))
        options.compute_width = options.wave_size = options.narrow_wave_size;
    bool wide = false;
    uint32_t short_cells = 0;
    for (;;) {
        try { return Translator(module, options, wide, short_cells).run(); }
        catch (const NeedInt64&) { wide = true; }
        catch (const NeedShortCells& need) { short_cells |= 1u << need.slot; }
    }
}
// 21D61 MTLCompiler (metal_frontend_probe.m): a fourth operand of
// !air.vertex, even for an entry with no parameters at all.
Patch vertex_patch(const Module& m) {
    const auto [entry, stage] = entry_of(m);
    if (stage != 'v') throw LinkError("expected an AIR vertex function");
    Patch result;
    for (size_t i = 3; i < entry->items.size(); ++i) {
        if (m.metadata.at(entry->items[i]).kind != Metadata::Node) continue;
        const auto& n = m.node(entry->items[i]);
        if (m.text(n, 0) != "air.patch") continue;
        const auto domain = m.text(n, 1);
        if (result.type || (domain != "triangle" && domain != "quad")) unsupported("patch domain");
        result.type = domain == "triangle" ? 1 : 2;
        if (n.items.size() == 2) continue;
        if (n.items.size() != 4 || m.text(n, 2) != "air.patch_control_point" || m.integer(n, 3) > 32)
            unsupported("patch control point count");
        result.points = unsigned(m.integer(n, 3));
    }
    for (const auto& [name, ids] : m.named)
        if (name.starts_with("air.patch") || name.starts_with("air.tessellation")) unsupported("named " + name);
    for (const auto& n : m.metadata) if (n.kind == Metadata::String) {
        const auto& key = n.text;
        if (key.starts_with("air.tessellation") || key == "air.control_point_id" ||
            (!result.type && (key.starts_with("air.patch") || key == "air.position_in_patch")))
            unsupported("unexpected patch metadata " + key);
    }
    return result;
}
char stage_of(const Module& module) { return entry_of(module).second; }
namespace {
size_t find_key(const Module& m, const Metadata& n, std::string_view key) {
    for (size_t i = 0; i < n.items.size(); ++i) if (m.text(n, i) == key) return i;
    return n.items.size();
}
std::vector<StructMember> struct_members(const Module& m, const Metadata& n, unsigned first_id = 0);

// A buffer, texture or sampler, of the entry point or in an argument buffer.
std::optional<DeclaredArgument> declared_resource(const Module& m, const Metadata& n) {
    const auto find = [&](std::string_view key) { return find_key(m, n, key); };
    const auto kind = m.text(n, 1);
    DeclaredArgument a;
    if (kind == "air.buffer" || kind == "air.indirect_buffer") {
        const auto space = find("air.address_space");
        a.kind = space + 1 < n.items.size() && m.integer(n, space + 1) == 3 ? "threadgroup" : "buffer";
        a.indirect = kind == "air.indirect_buffer";
    } else if (kind == "air.texture") {
        a.kind = "texture";
    } else if (kind == "air.sampler") {
        a.kind = "sampler";
    } else if (kind.find("function_table") != std::string_view::npos ||
               kind.find("acceleration_structure") != std::string_view::npos ||
               kind.find("imageblock") != std::string_view::npos) {
        unsupported("reflection of " + std::string(kind));
    } else {
        return {}; // stage inputs and built-in values are no resources
    }
    const auto at = find("air.location_index");
    if (at + 2 >= n.items.size()) throw std::runtime_error("AIR resource without a location");
    a.index = unsigned(m.integer(n, at + 1));
    a.count = unsigned(std::max<uint64_t>(1, m.integer(n, at + 2)));
    if (const auto name = find("air.arg_name"); name + 1 < n.items.size()) a.name = m.text(n, name + 1);
    if (const auto type = find("air.arg_type_name"); type + 1 < n.items.size()) a.type_name = m.text(n, type + 1);
    a.access = find("air.read_write") < n.items.size() ? "read_write" : find("air.write") < n.items.size() ? "write_only" : "read_only";
    a.active = find("air.arg_unused") == n.items.size();
    if (a.kind == "buffer" || a.kind == "threadgroup") {
        if (const auto size = find("air.arg_type_size"); size + 1 < n.items.size()) a.size = m.integer(n, size + 1);
        if (const auto align = find("air.arg_type_align_size"); align + 1 < n.items.size()) a.alignment = m.integer(n, align + 1);
    }
    if (a.kind == "buffer") {
        const auto space = find("air.address_space");
        a.constant = space + 1 < n.items.size() && m.integer(n, space + 1) == 2;
        if (const auto info = find("air.struct_type_info"); info + 1 < n.items.size()) {
            a.structure = true;
            a.members = struct_members(m, m.node(n.items[info + 1]));
        }
    }
    return a;
}

// "air.indirect_argument" follows the five fields of a member of an argument
// buffer: with a node that describes the member, or, of a member that is a
// structure (metal::array is one), with the [[id]] its own members count from.
std::vector<StructMember> struct_members(const Module& m, const Metadata& n, unsigned first_id) {
    std::vector<StructMember> out;
    const Metadata* nested = nullptr;
    for (size_t i = 0; i < n.items.size();) {
        const auto key = m.text(n, i);
        if (key == "air.struct_type_info" && i + 1 < n.items.size()) {
            nested = &m.node(n.items[i + 1]);
            i += 2;
            continue;
        }
        if (!key.empty()) throw std::runtime_error("AIR struct type info field " + std::string(key));
        if (i + 5 > n.items.size()) throw std::runtime_error("AIR struct type info");
        StructMember s;
        s.offset = m.integer(n, i);
        s.size = m.integer(n, i + 1);
        s.count = m.integer(n, i + 2);
        s.type_name = m.text(n, i + 3);
        s.name = m.text(n, i + 4);
        s.structure = nested != nullptr;
        i += 5;
        if (i + 1 < n.items.size() && m.text(n, i) == "air.indirect_argument") {
            s.indirect = true;
            const uint32_t described = n.items[i + 1];
            i += 2;
            if (described < m.metadata.size() && m.metadata[described].kind == Metadata::Node) {
                const auto& node = m.node(described);
                const auto where = find_key(m, node, "air.location_index");
                if (where + 2 >= node.items.size()) throw std::runtime_error("AIR argument buffer member without an id");
                s.id = first_id + unsigned(m.integer(node, where + 1));
                s.count = std::max(s.count, m.integer(node, where + 2) > 1 ? m.integer(node, where + 2) : 0);
                if (m.text(node, 1) != "air.indirect_constant") {
                    auto resource = declared_resource(m, node);
                    if (!resource) unsupported("argument buffer member " + std::string(m.text(node, 1)));
                    s.argument.push_back(std::move(*resource));
                }
            } else {
                s.id = first_id + unsigned(m.integer(n, i - 1));
            }
        }
        if (nested) s.members = struct_members(m, *nested, s.id);
        nested = nullptr;
        out.push_back(std::move(s));
    }
    return out;
}

// The members a MTLArgumentEncoder can set; returns the id after the last.
unsigned argument_members(const std::vector<StructMember>& members, uint64_t offset, unsigned shift, std::vector<ArgumentMember>& out) {
    unsigned next = 0;
    for (const auto& s : members) {
        if (!s.indirect) continue;
        const unsigned count = unsigned(std::max<uint64_t>(1, s.count));
        // Constant data may be a structure too, whose members have no ids.
        if (std::none_of(s.members.begin(), s.members.end(), [](const StructMember& inner) { return inner.indirect; })) {
            ArgumentMember member;
            const std::string kind = s.argument.empty() ? "constant" : s.argument.front().kind;
            member.kind = kind == "constant" ? ArgumentMember::Constant : kind == "texture" ? ArgumentMember::Texture :
                          kind == "sampler" ? ArgumentMember::Sampler : ArgumentMember::Buffer;
            member.id = s.id + shift;
            member.count = count;
            member.offset = offset + s.offset;
            member.size = s.size;
            out.push_back(member);
            next = std::max(next, member.id + count);
            continue;
        }
        // An array of structures: the ids of each element follow the last's.
        unsigned ids = 0;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned end = argument_members(s.members, offset + s.offset + i * s.size, shift + i * ids, out);
            if (!i) ids = end > s.id + shift ? end - s.id - shift : 0;
            next = std::max(next, end);
        }
    }
    return next;
}
} // namespace

std::optional<ArgumentLayout> argument_buffer_layout(const Module& m, unsigned buffer_index) {
    const auto entry = entry_of(m).first;
    for (auto id : m.node(entry->items.at(2)).items) {
        const auto& n = m.node(id);
        if (n.items.size() < 2 || m.text(n, 1) != "air.indirect_buffer") continue;
        const auto at = find_key(m, n, "air.location_index"), info = find_key(m, n, "air.struct_type_info");
        if (at + 1 >= n.items.size() || m.integer(n, at + 1) != buffer_index) continue;
        if (info + 1 >= n.items.size()) throw std::runtime_error("AIR argument buffer without a structure");
        ArgumentLayout layout;
        const auto size = find_key(m, n, "air.arg_type_size"), align = find_key(m, n, "air.arg_type_align_size");
        if (size + 1 >= n.items.size() || align + 1 >= n.items.size()) throw std::runtime_error("AIR argument buffer without a size");
        layout.length = m.integer(n, size + 1);
        layout.alignment = m.integer(n, align + 1);
        argument_members(struct_members(m, m.node(n.items[info + 1])), 0, 0, layout.members);
        return layout;
    }
    return {};
}

std::vector<DeclaredArgument> declared_arguments(const Module& m) {
    const auto entry = entry_of(m).first;
    std::vector<DeclaredArgument> out;
    for (auto id : m.node(entry->items.at(2)).items) {
        const auto& n = m.node(id);
        if (n.items.size() < 2) continue;
        if (auto a = declared_resource(m, n)) out.push_back(std::move(*a));
    }
    return out;
}
std::vector<Varying> vertex_outputs(Module& module) {
    const auto [entry, stage] = entry_of(module);
    if (stage != 'v') throw std::invalid_argument("vertex function expected");
    const auto& f = entry_function(module, *entry);
    return Translator(module, {}).varyings(*entry, module.types.at(f.type).element);
}
std::vector<Varying> fragment_inputs(Module& module) {
    const auto [entry, stage] = entry_of(module);
    if (stage != 'p') throw std::invalid_argument("fragment function expected");
    return Translator(module, {}).inputs(*entry, entry_function(module, *entry));
}
} // namespace ipa::air
