// AIR (Apple's LLVM based shader IR) to DXIL (Microsoft's). Both describe the
// same SSA control flow graph. Vectors become scalars, air.* intrinsics become
// dx.op.* operations and pointers become a resource plus a byte offset.
// DXIL rules: microsoft/DirectXShaderCompiler docs/DXIL.rst.
#include "air_to_dxil.h"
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
// l i64 (only the low 32 bits, see binary()), h half, f float.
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
    switch (code) {
    case 'b': return bits & 1 ? "true" : "false";
    case 'c': return str(int64_t(bits & 255));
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
};

struct TextureShape {
    unsigned kind = 0, coordinates = 0, offsets = 0;
    bool array = false, samples = false;
    // DXIL resource kind to D3D_SRV_DIMENSION
    unsigned dimension() const { constexpr unsigned map[] = {0, 2, 4, 6, 8, 9, 3, 5, 7, 10, 1}; return map[kind]; }
};

struct Root {
    enum Kind { Buffer, Texture, Sampler, Array } kind;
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
    bool integer_sampler = false;
    bool null_texture = false;  // Texture: air.get_null_texture_*, no resource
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
// Values outside these have not been seen, so they stop translation instead
// of being guessed. The result is a d3d12_draw.cpp constant_sampler() term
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

class Translator {
public:
    Translator(Module& module, const TranslateOptions& options) : m_(module), options_(options) {}
    Translation run();
private:
    Module& m_;
    const TranslateOptions& options_;
    Translation out_;

    // Function text. Phi operands are known only after the whole function.
    std::vector<std::string> code_;
    std::string prologue_, legacy_handles_;
    std::string label_ = "entry";
    unsigned next_ = 0;
    std::map<std::string, std::string> declarations_;
    std::string globals_;
    std::vector<std::pair<std::string, std::string>> constant_globals_; // name, declaration: emitted when used
    std::map<std::string, std::string> types_;
    bool uses_half_ = false, uses_raw_ = false, uses_uav_ = false, loads_uav_ = false;
    bool programmable_offsets_ = false; // shader flag AdvancedTextureOps (bit 34)
    std::vector<Root> roots_;
    std::unordered_map<uint32_t, int> global_roots_;
    std::unordered_map<unsigned, int> threadgroup_arguments_; // [[threadgroup(n)]] -> root
    // Argument buffers: root of the air.indirect_buffer argument -> resource
    // members by byte offset (metadata node, and the member's root once used).
    struct IndirectMember { const Metadata* node = nullptr; uint64_t count = 1; std::map<uint64_t, int> roots; };
    std::unordered_map<int, std::map<uint64_t, IndirectMember>> indirect_;
    int argument_group_ = -1;      // set while a member's root is made
    unsigned argument_offset_ = 0, argument_element_ = 0;
    // Directly bound resource arrays: root -> the argument's metadata node.
    std::unordered_map<int, const Metadata*> resource_arrays_;
    std::map<int, int> mip_roots_; // writable texture root -> its per-level views
    // Handles of array elements, made at the end (their form depends on the
    // shader model): marker in the body -> root and element index.
    struct ElementHandle { std::string marker, name; int root; std::string index; };
    std::vector<ElementHandle> element_handles_;
    std::vector<int> srvs_, uavs_, samplers_;
    std::string constants_handle_;
    unsigned constants_size_ = 0;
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
        uint32_t block = 0;             // the block being translated
        bool may_take(uint32_t from) const { return taken.contains({from, block}) || !done.at(from); }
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
        default: return "i32";
        }
    }
    static const char* overload(char code) {
        switch (code) { case 'b': return "i1"; case 's': return "i16"; case 'h': return "f16"; case 'f': return "f32"; default: return "i32"; }
    }

    // --- emission ---
    void line(std::string text) { code_.push_back("  " + std::move(text) + "\n"); }
    std::string name() { return "%v" + std::to_string(next_++); }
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
    static std::optional<int64_t> int_literal(char code, const std::string& v) {
        if (!literal(v) || is_float(code) || code == 'l') return std::nullopt;
        if (v == "true") return 1;
        if (v == "false") return 0;
        try { size_t used = 0; const auto n = std::stoll(v, &used); if (used == v.size()) return n; } catch (const std::exception&) {}
        return std::nullopt;
    }
    static unsigned int_width(char code) { return code == 'b' ? 1 : code == 's' ? 16 : 32; }
    static std::string int_result(char code, uint64_t v) {
        if (code == 'b') return v & 1 ? "true" : "false";
        if (code == 's') return str(int16_t(v));
        return str(int32_t(uint32_t(v)));
    }
    std::string arithmetic(const char* operation, char code, const std::string& x, const std::string& y) {
        const auto a = int_literal(code, x), b = int_literal(code, y);
        if (a && b) {
            const unsigned w = int_width(code);
            const uint64_t m = w == 32 ? 0xffffffffull : (1ull << w) - 1, ua = uint64_t(*a) & m, ub = uint64_t(*b) & m;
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
        switch (code) {
        case 'b':
            if (literal(v)) return v == "true" ? (is_signed ? "-1" : "1") : "0";
            return cast(is_signed ? "sext" : "zext", 'b', v, 'i');
        case 'c':
            if (!is_signed) return v;
            if (literal(v)) return str(int8_t(std::stoll(v)));
            return arithmetic("ashr", 'i', arithmetic("shl", 'i', v, "24"), "24");
        case 's':
            if (literal(v)) return str(is_signed ? int32_t(int16_t(std::stoll(v))) : int32_t(uint16_t(std::stoll(v))));
            return cast(is_signed ? "sext" : "zext", 's', v, 'i');
        default: return v;
        }
    }
    std::string from_i32(const std::string& v, char code) {
        switch (code) {
        case 'b':
            if (literal(v)) return std::stoll(v) & 1 ? "true" : "false";
            return cast("trunc", 'i', v, 'b');
        case 'c': return mask(v, 255);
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
    std::string convert(char from, bool from_signed, const std::string& v, char to, bool to_signed) {
        if (is_float(from) && is_float(to)) {
            if (from == to) return v;
            return from == 'h' ? cast("fpext", from, v, to) : float_to_half(v);
        }
        if (is_float(from)) {
            if (to == 'l') unsupported("floating point to 64-bit integer conversion");
            if (to == 'b') return emit(std::string("fcmp une ") + ll(from) + " " + v + ", " + number(from, 0));
            if (to == 'c') return mask(cast(to_signed ? "fptosi" : "fptoui", from, v, 'i'), 255);
            return cast(to_signed ? "fptosi" : "fptoui", from, v, to);
        }
        if (is_float(to)) {
            if (from == 'l') unsupported("64-bit integer to floating point conversion");
            if (from == 'c') return cast(from_signed ? "sitofp" : "uitofp", 'i', to_i32('c', v, from_signed), to);
            return cast(from_signed ? "sitofp" : "uitofp", from, v, to);
        }
        if (from == to) return v;
        return from_i32(to_i32(from, v, from_signed), to);
    }
    // Reinterpret bits. Different lane widths go through little-endian bytes in i32 words.
    std::vector<std::string> bitcast(char from, const std::vector<std::string>& v, char to, size_t count) {
        if (from == to && v.size() == count) return v;
        const unsigned a = scalar_size(from), b = scalar_size(to);
        if (from == 'b' || to == 'b' || from == 'l' || to == 'l' || a * v.size() != b * count) unsupported("bit cast");
        std::vector<std::string> out;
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
        const auto it = result_types_.find({&f, id});
        if (it == result_types_.end()) unsupported("value order");
        return it->second;
    }
    std::map<std::pair<const Function*, uint32_t>, uint32_t> result_types_;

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
            globals_ += root.name + " = external addrspace(3) global " + array_type(root) + ", align " + str(scalar_size(root.cell)) + "\n";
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
            if (literal(index)) { pointer.offset += std::stoll(index) * int64_t(stride); continue; }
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
        const Root& r = roots_[p.root];
        if (r.group >= 0) return offset; // members are bound at their stored offset
        const auto word = constant_word(kBufferBiasWord + r.slot / 16, kBufferBiasWord + 2);
        return add(offset, multiply(mask(shift_right(word, (r.slot % 16) * 2), 3), 4));
    }
    Root& memory(const Value& p) {
        if (p.root < 0) unsupported("null or unknown pointer access");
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
        if (r.kind == Root::Sampler) return r.space;
        if (r.mip_of >= 0) return 16 + unsigned(r.mip_of);
        return r.name == "attachment" ? 4 : r.kind == Root::Buffer ? 1 : 0;
    }
    // A resource member of an argument buffer: a pointer loaded from the
    // structure an air.indirect_buffer argument points to. It becomes a
    // binding of its own; the renderer reads the member's handle from the
    // buffer contents when it binds (gpuAddress, gpuResourceID). That needs a
    // constant offset: arrays indexed at run time are not bound this way.
    Value load_member(const Value& p, uint32_t type) {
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
        if (!p.dynamic.empty()) unsupported("argument buffer resource at a dynamic offset");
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
            argument_element_ = unsigned(within / 8);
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
    // A sampler argument, or a constexpr sampler: a constant global listed in
    // !air.sampler_states. Equal states share one register.
    int sampler_root(const Value& v, const std::string& full, bool& pixel) {
        pixel = false;
        if (v.root >= 0 && roots_[v.root].kind == Root::Sampler) { pixel = roots_[v.root].pixel; return v.root; }
        if (v.root < 0 || !v.dynamic.empty() || v.offset) unsupported(full + " without a sampler argument");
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
        if (!listed || image.size() != 8) unsupported(full + " without a sampler argument");
        uint64_t state = 0;
        std::memcpy(&state, image.data(), 8);
        const int root = constant_sampler(state);
        pixel = roots_[root].pixel;
        return root;
    }
    // The root of a constexpr sampler state; equal states share one.
    int constant_sampler(uint64_t state) {
        bool pixel = false, comparison = false;
        const auto terms = constant_sampler_terms(state, pixel, comparison);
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
            if (code == 'l') return load_array(r, 'i', offset);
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
        if (code == 'l') unsupported("64-bit memory access");
        if (want == have) { put(index, bitcast(code, {v}, r.cell, 1)[0]); return; }
        if (want > have) {
            const auto parts = bitcast(code, {v}, r.cell, want / have);
            for (unsigned i = 0; i < parts.size(); ++i) put(add(index, str(i)), parts[i]);
            return;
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
        if (v.root != root || !resource_arrays_.contains(root)) return handle(root);
        buffer_handle(root); // declares the range
        auto& r = roots_[root];
        std::string index;
        if (v.dynamic.empty()) index = str(int64_t(r.slot) + v.offset);
        else {
            // An index past the array is undefined in Metal; keep it inside the range.
            index = arithmetic("add", 'i', binary_op(40, 'i', v.dynamic, str(int64_t(r.range) - 1)), str(int64_t(r.slot)));
        }
        const auto name = "%e" + str(int64_t(element_handles_.size()));
        const auto marker = "@@element" + str(int64_t(element_handles_.size())) + "@@";
        element_handles_.push_back({marker, name, root, index});
        line(marker);
        return "%dx.types.Handle " + name;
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
            if (c == 'l') { out.push_back(raw_load('i', p.root, buffer_at(p, list[i++].offset), 1)[0]); unsupported("64-bit buffer load"); }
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
            if (c == 'b' || c == 'l') unsupported("buffer store type");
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
    std::string srgb_bound(const Root& texture) {
        const auto word = constant_word(4 + texture.slot / 32, 8);
        return compare("ne", 'i', mask(word, 1u << (texture.slot % 32)), "0");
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
    Value texture_call(const std::string& full, const std::string& name, const Instruction& i, const std::vector<Value>& a,
                       const std::vector<uint32_t>& types) {
        const auto& texture_root = memory(a.at(0));
        if (texture_root.kind != Root::Texture) unsupported(full + " without a texture argument");
        const int root = a[0].root;
        const TextureShape s = texture_root.shape;
        const char component = texture_root.component == 'f' ? 'f' : 'i';
        const bool writable = texture_root.writable;
        size_t next = 1;
        const auto scalar = [&](size_t index) { return a.at(index).c.at(0); };
        const auto with = [&](const char* function) { return std::string(function) + "." + overload(component); };
        const bool depth = name.find("_depth_") != std::string::npos;
        if (name.starts_with("read_") || name.starts_with("write_")) {
            if (depth) unsupported(full);
            const bool writes = name[0] == 'w';
            if (writes && !writable) unsupported("write into a read-only texture");
            std::vector<std::string> c;
            const char coordinate = code(types.at(next));
            for (const auto& x : a.at(next).c) c.push_back(to_i32(coordinate, x, false));
            ++next;
            if (c.size() != s.coordinates) unsupported(full + " coordinates");
            if (s.array) c.push_back(to_i32(code(types.at(next)), scalar(next), false)), ++next;
            std::string position;
            for (size_t k = 0; k < 3; ++k) position += ", i32 " + (k < c.size() ? c[k] : "undef");
            const auto srgb = srgb_capable(texture_root) ? srgb_bound(texture_root) : std::string{};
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
            return {{emit("extractvalue %dx.types.Dimensions " + r + ", " + str(field))}};
        }
        if (writable) unsupported("sampling of a writable texture");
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
        if (depth) {
            // Depth textures have an i32 1 here (seen with sample_compare_depth_2d).
            if (gather || grad || m_.types.at(types.at(next)).kind != Type::Int || scalar(next) != "1") unsupported(full);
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
            if ((s.kind != 1 && s.kind != 2) || compares) unsupported(full + " with pixel coordinates");
            types_["%dx.types.Dimensions"] = "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n";
            const auto size = op("getDimensions", "%dx.types.Dimensions", 72, Reads, handle(a[0], root) + ", i32 0");
            for (size_t k = 0; k < position.size(); ++k) {
                const auto extent = convert('i', false, emit("extractvalue %dx.types.Dimensions " + size + ", " + str(int64_t(k))), 'f', true);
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
            const auto channel = next < a.size() ? scalar(next) : std::string("0");
            return texture_result(type, op(with("textureGather").c_str(), type, 73, Reads, head + sample_offsets(s, offset, 2) +
                                           ", i32 " + channel), component, i.type);
        }
        if (component != 'f') {
            // Integer textures are sampled with point filtering and without a
            // border (as sampler_descriptors requires of a sampler argument).
            if (const auto& state = roots_[sampler].sampler_state; !state.empty() &&
                (state.find("filter::linear") != std::string::npos || state.find("clamp_to_zero") != std::string::npos))
                unsupported("integer texture sampling with constexpr sampler " + state);
            if (!options_.advanced_texture_ops) unsupported("integer texture sampling requires D3D12 AdvancedTextureOps and shader model 6.7");
            if (compares || depth) unsupported("integer texture comparison");
            roots_[sampler].integer_sampler = true;
            out_.shader_minor = 7;
        }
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
            // A constexpr sampler compares only with its own compare_func.
            if (!roots_[sampler].sampler_state.empty() && !roots_[sampler].comparison) unsupported(full + " with a constexpr sampler without compare_func");
            roots_[sampler].comparison = true;
            const bool base = amount == float_literal(0);
            if (!base) unsupported(full + " with a level or bias");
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

    // --- intrinsics ---
    std::string fma(char code, const std::string& a, const std::string& b, const std::string& c) {
        return op((std::string("tertiary.") + overload(code)).c_str(), ll(code), 46, Pure, typed(code, a) + ", " + typed(code, b) + ", " + typed(code, c));
    }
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
            const uint64_t m = w == 32 ? 0xffffffffull : (1ull << w) - 1, ua = uint64_t(*a) & m, ub = uint64_t(*b) & m;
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
    std::string integer_math(const std::string& f, bool is_signed, char c, const std::vector<std::string>& a) {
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
        } else if (f == "clz" && c == 'i') {
            const auto index = op("unaryBits.i32", "i32", 33, Pure, "i32 " + x[0]);
            r = select('i', compare("eq", 'i', x[0], "0"), "32", index);
        } else if (f == "ctz" && c == 'i') {
            const auto index = op("unaryBits.i32", "i32", 32, Pure, "i32 " + x[0]);
            r = select('i', compare("eq", 'i', x[0], "0"), "32", index);
        } else return {};
        return from_i32(r, c);
    }
    // Forms that the optimizer of a newer compiler puts in place of plain instructions.
    Value llvm_intrinsic(const std::string& full, const Instruction& i, const std::vector<Value>& a) {
        static const std::map<std::string, std::pair<const char*, bool>> integers = {{"smax", {"max", true}}, {"smin", {"min", true}},
            {"umax", {"max", false}}, {"umin", {"min", false}}, {"abs", {"abs", true}}, {"ctpop", {"popcount", false}},
            {"ctlz", {"clz", false}}, {"cttz", {"ctz", false}}, {"bitreverse", {"reverse_bits", false}}};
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
            if (const auto it = integers.find(name); it != integers.end() && c != 'l') r = integer_math(it->second.first, it->second.second, c, lane);
            else if (floats.contains(name)) r = math(floats.at(name), c, lane);
            else if (name[0] == 'f' && c == 'i') { // two words shifted as one, one of them kept
                const bool left = name == "fshl";
                const auto amount = arithmetic("and", c, lane[2], "31"), rest = arithmetic("and", c, arithmetic("sub", c, "32", amount), "31");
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
    Value wave_intrinsic(const std::string& full, const std::vector<std::string>& parts, const Instruction& i,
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
            op("barrier", "void", 80, Duplicate, "i32 " + str(mode));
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

    Value intrinsic(const std::string& full, const Instruction& i, const std::vector<Value>& a, const std::vector<uint32_t>& types) {
        if (full.starts_with("llvm.")) {
            if (full.starts_with("llvm.lifetime") || full.starts_with("llvm.dbg") || full.starts_with("llvm.assume")) return {};
            return llvm_intrinsic(full, i, a);
        }
        if (!full.starts_with("air.")) unsupported("function " + full);
        if (full == "air.is_function_constant_defined") {
            // Answered by specialization: whether the function constant has a value.
            uint32_t id = i.args.at(0);
            while (id < m_.values.size() && m_.values[id].kind == Constant::Cast) id = uint32_t(m_.values[id].items.at(0));
            const auto it = id < m_.values.size() && m_.values[id].kind == Constant::Global
                ? m_.constant_defined.find(uint32_t(m_.values[id].bits)) : m_.constant_defined.end();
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
        if (name == "convert") { // convert.<to kind>.<to>.<from kind>.<from>
            if (parts.size() < 5) unsupported(full);
            const char from = code(types.at(0)), to = code(i.type);
            Value v;
            for (const auto& x : a[0].c) v.c.push_back(convert(from, parts[3] == "s", x, to, parts[1] == "s"));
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
            if (n < 2 || n > 4 || !is_float(c)) unsupported(full);
            std::string arguments;
            for (const auto* v : {&a[0], &a[1]}) for (const auto& x : v->c) arguments += (arguments.empty() ? "" : ", ") + typed(c, x);
            return {{op(("dot" + str(int64_t(n)) + "." + overload(c)).c_str(), ll(c), int(52 + n), Pure, arguments)}};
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
        if (name.starts_with("simd_") || name.starts_with("quad_") || name == "simdgroup") return wave_intrinsic(full, parts, i, a, types);
        if (name == "wg" && parts.size() > 1 && parts[1] == "barrier") {
            // Metal mem_flags: device 1, threadgroup 2, texture 4. DXIL: sync 1, UAV 2, threadgroup memory 8.
            if (!literal(a[0].c[0])) unsupported("dynamic barrier flags");
            const auto flags = std::stoll(a[0].c[0]);
            const int mode = 1 | (flags & 5 ? 2 : 0) | (flags & 2 || !flags ? 8 : 0);
            op("barrier", "void", 80, Duplicate, "i32 " + str(mode));
            return {};
        }
        if (name == "atomic") { // atomic.<global|local>.<operation>[.<sign>].<type>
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
            const auto& r = memory(a.at(0));
            if (r.kind != Root::Texture) unsupported(full + " without a texture argument");
            // A texture argument is bound by the client; this translation
            // cannot see a nil binding.
            return {{r.null_texture ? "true" : "false"}};
        }
        if (name.find("_texture_") != std::string::npos || name.find("_depth_") != std::string::npos || name.starts_with("get_")) {
            if (memory(a.at(0)).kind == Root::Texture && memory(a.at(0)).null_texture) {
                if (name.starts_with("write_")) return {};
                if (name.starts_with("get_")) return {{"0"}};
                return zero(i.type);
            }
            return texture_call(full, name, i, a, types);
        }
        if (name == "extract_bits" || name == "insert_bits") {
            const bool insert = name[0] == 'i';
            const size_t values = insert ? 2 : 1;
            const char c = code(i.type);
            if (i.type == kNone || is_float(c) || c == 'l' || a.size() != values + 2) unsupported(full);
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
        // operands. That covers address arithmetic, the use Metal code has for it.
        if (c == 'l' && !(opcode <= 2 || opcode == 7 || opcode >= 10)) unsupported(std::string("64-bit ") + integers[opcode]);
        if (c == 'l' && opcode == 7 && (!literal(y) || std::stoll(y) > 31)) unsupported("64-bit shift");
        if (c == 'c') {
            const bool is_signed = opcode == 4 || opcode == 6 || opcode == 9;
            const auto r = arithmetic(integers[opcode], 'i', to_i32('c', x, is_signed), opcode == 9 ? y : to_i32('c', y, is_signed));
            return opcode <= 2 || opcode == 7 || is_signed ? mask(r, 255) : r;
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
        if (c == 'l') unsupported("64-bit comparison");
        const bool is_signed = predicate >= 38;
        if (c == 'c') return compare(integers[predicate - 32], 'i', to_i32('c', x, is_signed), to_i32('c', y, is_signed));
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
            if (!callee.declaration) return inline_call(callee, std::move(arguments));
            return intrinsic(callee.name, i, arguments, types);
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
            result_types_[{&f, i.result}] = i.type;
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
        const auto reach = [&](uint32_t from, uint32_t to) { live.at(to) = 1; ++frame.taken[{from, to}]; };
        const auto label = [&](uint32_t b) { return "b" + std::to_string(frame.id) + "_" + std::to_string(b); };
        const std::string finish = "r" + std::to_string(frame.id);
        std::vector<PendingPhi> phis;
        std::vector<std::pair<std::string, Value>> returns;
        size_t return_count = 0;
        for (auto b : blocks) return_count += f.blocks[b].code.back().op == Op::Return;
        for (size_t position = 0; position < blocks.size(); ++position) {
            const auto b = blocks[position];
            if (!live[b]) continue;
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
                if (i.op == Op::Unreachable) { line("unreachable"); continue; }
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
                    if (c == 'l') unsupported("64-bit switch");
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
                    if (v.root != own.root) unsupported("pointer to different memory objects");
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
        const auto place = [&](const char* type, size_t component) {
            const auto result = name();
            phis.push_back({code_.size(), &i, component, type, frame.block});
            code_.push_back("  " + result + " = phi " + type + " ");
            return result;
        };
        if (is_pointer(i.type)) {
            for (auto k : incoming) {
                const auto id = i.args[k];
                const auto index = id - frame.function->first_argument;
                if (as_constant(&frame, id) || (index < frame.known.size() && frame.known[index])) v.root = value(&frame, id).root;
                if (v.root >= 0) break;
            }
            if (v.root < 0) unsupported("pointer phi");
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
        constants_size_ = std::max(constants_size_, words * 4);
        if (constants_handle_.empty()) {
            constants_handle_ = "%constants";
            if (!options_.wave_size) {
                legacy_handles_ += "  %constants = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)\n";
                declarations_["createHandle"] = "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1\n";
            }
            prologue_ += "  %constant_row = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %constants, i32 0)\n";
            declarations_["cbufferLoadLegacy.i32"] = "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) #1\n";
            types_["%dx.types.CBufRet.i32"] = "%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }\n";
        }
        if (index < 4) return emit("extractvalue %dx.types.CBufRet.i32 %constant_row, " + str(index));
        auto row = emit("call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %constants, i32 " + str(index / 4) + ")");
        return emit("extractvalue %dx.types.CBufRet.i32 " + row + ", " + str(index % 4));
    }
    Value integers(uint32_t type, const std::vector<std::string>& v) { // i32 values as the argument's type
        Value out;
        for (uint64_t k = 0; k < lanes(type); ++k) out.c.push_back(from_i32(k < v.size() ? v[size_t(k)] : "0", code(type)));
        return out;
    }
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
        if (m_.text(*n, 0) != "air.vertex_output" || disabled(*n)) continue;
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

Value Translator::argument(const Metadata& n, uint32_t type) {
    const auto kind = std::string(m_.text(n, 1));
    const auto root = [&](Root r) {
        r.group = argument_group_;
        r.group_offset = argument_group_ < 0 ? 0 : argument_offset_;
        for (size_t k = 0; k < roots_.size(); ++k) {
            const auto& old = roots_[k];
            if (old.kind != r.kind || old.slot != r.slot || old.name != r.name || old.group != r.group || old.range != r.range || old.mip_of != r.mip_of) continue;
            if (old.writable != r.writable || old.shape.kind != r.shape.kind || old.component != r.component)
                throw LinkError("incompatible declarations for the same resource binding");
            Value v; v.root = int(k); return v;
        }
        roots_.push_back(std::move(r)); Value v; v.root = int(roots_.size() - 1); return v;
    };
    const auto location = [&] {
        for (size_t i = 0; i + 2 < n.items.size(); ++i) if (m_.text(n, i) == "air.location_index") {
            if (argument_group_ >= 0) return unsigned(m_.integer(n, i + 1)) + argument_element_; // one element of a member
            if (m_.integer(n, i + 2) != 1) unsupported("array of resources");
            return unsigned(m_.integer(n, i + 1));
        }
        throw std::runtime_error("AIR resource without a location");
    };
    // array<T, N> [[texture(n)]] / [[sampler(n)]] bound directly: N registers.
    const auto direct_array = [&]() -> unsigned {
        if (argument_group_ >= 0) return 1;
        for (size_t i = 0; i + 2 < n.items.size(); ++i)
            if (m_.text(n, i) == "air.location_index") return unsigned(m_.integer(n, i + 2));
        return 1;
    };
    const auto first_location = [&] {
        for (size_t i = 0; i + 2 < n.items.size(); ++i) if (m_.text(n, i) == "air.location_index") return unsigned(m_.integer(n, i + 1));
        throw std::runtime_error("AIR resource without a location");
    };
    const bool writable = has(n, "air.read_write") || has(n, "air.write");
    // [[raster_order_group]] needs rasterizer ordered views, which are not
    // emitted; the device reports raster order groups as unsupported.
    if (has(n, "air.raster_order_group")) unsupported("raster order group");
    if (kind == "air.buffer") {
        if (m_.types.at(type).bits == 3) {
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
            if (element == kNone) element = m_.integer_type(8);
            if (!m_.size(element)) unsupported("threadgroup memory argument element type");
            if (auto it = threadgroup_arguments_.find(index); it != threadgroup_arguments_.end()) {
                Value v; v.root = it->second; return v;
            }
            const int id = new_array(element, 3, (bytes + m_.size(element) - 1) / m_.size(element));
            const auto& r = roots_[id];
            globals_ += r.name + " = external addrspace(3) global " + array_type(r) + ", align " + str(scalar_size(r.cell)) + "\n";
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
        for (size_t i = 0; i + 1 < n.items.size(); ++i) {
            if (m_.text(n, i) != "air.struct_type_info") continue;
            const auto& info = m_.node(n.items[i + 1]);
            for (size_t k = 0; k + 1 < info.items.size(); ++k) {
                if (m_.text(info, k) != "air.indirect_argument") continue;
                if (k < 5) unsupported("argument buffer layout");
                IndirectMember member{&m_.node(info.items[k + 1])};
                for (size_t j = 0; j + 2 < member.node->items.size(); ++j) // [[id]], elements
                    if (m_.text(*member.node, j) == "air.location_index") member.count = std::max<uint64_t>(1, m_.integer(*member.node, j + 2));
                members[m_.integer(info, k - 5)] = std::move(member);
            }
        }
        return v;
    }
    if (kind == "air.texture") {
        auto name = attribute(n, "air.arg_type_name");
        const unsigned count = direct_array();
        if (name.starts_with("array<") && name.rfind(',') != std::string::npos) name = name.substr(6, name.rfind(',') - 6);
        if (count > 1) {
            if (writable) unsupported("array of writable textures");
            Root r{Root::Texture, first_location(), false};
            r.shape = shape_of(name);
            const auto element = name.substr(name.find('<') + 1);
            r.component = element.starts_with("int") || element.starts_with("short") ? 'i' :
                          element.starts_with("uint") || element.starts_with("ushort") ? 'u' : 'f';
            r.range = count;
            const auto v = root(std::move(r));
            resource_arrays_[v.root] = &n;
            return v;
        }
        Root r{Root::Texture, location(), writable};
        r.shape = shape_of(name);
        const auto element = name.substr(name.find('<') + 1);
        r.component = element.starts_with("int") || element.starts_with("short") ? 'i' :
                      element.starts_with("uint") || element.starts_with("ushort") ? 'u' : 'f';
        return root(std::move(r));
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
        // Metal counts from the base vertex and base instance, D3D12 from zero.
        const bool vertex = kind.find("vertex") != std::string::npos;
        out_.base_ids = true;
        const auto base = constant_word(vertex ? 0 : 1, 2);
        if (kind.find("base") != std::string::npos) return integers(type, {base});
        inputs_.push_back({vertex ? "SV_VertexID" : "SV_InstanceID", 0, 'u', vertex ? 1u : 2u, 0, 1, int(inputs_.size())});
        return integers(type, {add(load_input(inputs_.size() - 1, 0), base)});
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
        const auto slot = unsigned(m_.integer(n, 2));
        const bool multisample = options_.samples > 1;
        Root r{Root::Texture, slot};
        r.shape = shape_of(multisample ? "texture2d_ms<float>" : "texture2d<float>");
        const char c = code(type);
        r.component = numeric_kind(type, n);
        r.name = "attachment";
        roots_.push_back(r);
        const int id = int(roots_.size() - 1);
        const auto& p = fragment_position();
        const auto x = cast("fptosi", 'f', p[0], 'i'), y = cast("fptosi", 'f', p[1], 'i');
        const char component = r.component == 'f' ? 'f' : 'i';
        const auto result = result_type(component);
        const auto level_or_sample = multisample ? sample_index() : std::string("0");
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
        const auto vector = [&](const char* function, int opcode) {
            std::vector<std::string> v;
            for (uint64_t k = 0; k < lanes(type); ++k) v.push_back(op(function, "i32", opcode, Pure, "i32 " + str(int64_t(k))));
            return integers(type, v);
        };
        const auto& g = options_.threadgroup;
        if (kind == "air.thread_position_in_grid") return vector("threadId.i32", 93);
        if (kind == "air.threadgroup_position_in_grid") return vector("groupId.i32", 94);
        if (kind == "air.thread_position_in_threadgroup") return vector("threadIdInGroup.i32", 95);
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
    if (stage == 'c' && options_.partial_groups) {
        // Threads outside the grid of a dispatchThreads call do not run.
        std::string outside;
        for (unsigned k = 0; k < 3; ++k) {
            const auto beyond = compare("uge", 'i', op("threadId.i32", "i32", 93, Pure, "i32 " + str(k)), constant_word(k, 3));
            outside = outside.empty() ? beyond : emit("or i1 " + outside + ", " + beyond);
        }
        line("br i1 " + outside + ", label %done, label %inside");
        start("inside");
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
        // client binds nothing there.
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
    const auto result_id = m_.types.at(f.type).element;
    const auto outputs = output_list(*entry, result_id);
    size_t point_size_slot = 0;
    if (stage == 'v') {
        out_.outputs = varyings(*entry, result_id);
        outputs_.push_back({"SV_Position", 0, 'f', 3, 4, 4, 0});
        for (size_t i = 0; i < out_.outputs.size(); ++i) {
            const auto& v = out_.outputs[i];
            outputs_.push_back({"USR", unsigned(i), v.type, 0, v.type == 'f' ? 2u : 1u, v.components, int(i + 1)});
        }
        for (const auto& [n, type] : outputs) if (m_.text(*n, 0) == "air.point_size" && !disabled(*n)) {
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
                // negative height. Where D3D12 cannot, the draw orders the depth
                // range and makes the height positive, and sets bits in word 2
                // of b0, space3 for the same window coordinates:
                //   1: z' = w - z (zfar + (1 - z/w)(znear - zfar) = znear + z/w (zfar - znear))
                //   2: y' = -y   (top + h + |h|(1 - y)/2 = top + h(1 + y)/2 with h < 0)
                //   4: z' = z + b (w - z), b the float in word 3, before 1:
                //      OpenGL clip space (-w <= z <= w). With b = 1/2 the depth
                //      range is 2 znear - zfar to zfar; with b = znear/zfar it is
                //      0 to zfar (d3d12_draw.cpp).
                position = true;
                std::vector<std::string> p;
                for (unsigned k = 0; k < 4; ++k) p.push_back(convert(code(type), true, v.at(k), 'f', true));
                const auto flags = constant_word(2, 4);
                const auto flip_z = compare("ne", 'i', mask(flags, 1), "0"), flip_y = compare("ne", 'i', mask(flags, 2), "0");
                const auto gl_z = compare("ne", 'i', mask(flags, 4), "0");
                const auto blend = bitcast('i', {constant_word(3, 4)}, 'f', 1)[0];
                p[2] = select('f', gl_z, fast("fadd", 'f', p[2], fast("fmul", 'f', blend, fast("fsub", 'f', p[3], p[2]))), p[2]);
                p[2] = select('f', flip_z, fast("fsub", 'f', p[3], p[2]), p[2]);
                p[1] = select('f', flip_y, fast("fsub", 'f', number('f', 0), p[1]), p[1]);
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
                declare({target ? "SV_RenderTargetArrayIndex" : "SV_ViewportArrayIndex", 0, 'u', target ? 4u : 5u, 1, 1, int(outputs_.size())});
            } else unsupported("vertex output " + std::string(kind));
        } else if (stage == 'p') {
            if (kind == "air.render_target") {
                const auto slot = unsigned(m_.integer(*n, 1));
                if (slot > 7 || has(*n, "air.index")) unsupported("fragment output index");
                declare({"SV_Target", slot, numeric_kind(type, *n), 16, 0, unsigned(lanes(type)), int(slot)});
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
    if (stage == 'v' && !position) for (unsigned k = 0; k < 4; ++k) store_output(0, k, number('f', 0));
    if (stage == 'c' && options_.partial_groups) { line("br label %done"); start("done"); }
    line("ret void");
    if (stage == 'p') inputs_[0].used = !position_.empty();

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
            unsigned slot = 0;
            while (slot < limits[r.kind] && taken[r.kind][slot]) ++slot;
            if (slot == limits[r.kind]) unsupported("argument buffer members beyond the binding registers of a stage");
            taken[r.kind][slot] = true;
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
                tags = node("!{i32 0, i32 " + str(r.component == 'f' ? 9 : r.component == 'i' ? 4 : 5) + "}");
            }
            // A range is declared through an array symbol, as DXC does for an array of resources.
            const auto symbol = r.range > 1 ? "[" + str(int64_t(r.range)) + " x " + type + "]" : type;
            ids += (i ? ", " : "") + node("!{i32 " + str(int64_t(i)) + ", " + symbol + "* undef, !\"\", i32 " + str(space_of(r)) +
                ", i32 " + str(r.slot) + ", i32 " + str(int64_t(r.range)) + ", i32 " + str(buffer ? 11 : int(r.shape.kind)) +
                (writable ? ", i1 false, i1 false, i1 false, " : ", i32 0, ") + tags + "}");
            Resource resource{attachment ? Resource::Attachment : buffer ? Resource::Buffer : Resource::Texture, r.slot, writable, false,
                              buffer ? 0u : r.shape.dimension(), srgb_capable(r)};
            resource.argument_buffer = r.group;
            resource.argument_offset = r.group_offset;
            for (unsigned k = 0; k < r.range; ++k) {
                auto element = resource;
                element.slot = r.mip_of >= 0 ? unsigned(r.mip_of) : r.slot + k;
                if (r.mip_of >= 0) element.level = int(k);
                out_.resources.push_back(element);
            }
        }
        return node("!{" + ids + "}");
    };
    const auto srvs = resource_rows(srvs_, false), uavs = resource_rows(uavs_, true);
    std::string cbvs = "null", samplers = "null";
    if (constants_size_) {
        types_["%constants"] = "%constants = type { [" + str(constants_size_ / 4) + " x i32] }\n";
        cbvs = node("!{" + node("!{i32 0, %constants* undef, !\"\", i32 3, i32 0, i32 1, i32 " + str(constants_size_) + ", null}") + "}");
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
            Resource resource{r.sampler_state.empty() ? Resource::Sampler : Resource::ConstantSampler, r.slot, false, r.comparison, 0, false, r.integer_sampler};
            resource.configuration = r.sampler_state;
            resource.argument_buffer = r.group;
            resource.argument_offset = r.group_offset;
            for (unsigned k = 0; k < r.range; ++k) { auto element = resource; element.slot = r.slot + k; out_.resources.push_back(element); }
        }
        samplers = node("!{" + ids + "}");
    }
    if (uses_raw_) flags |= 0x10;
    if (programmable_offsets_) flags |= uint64_t(1) << 34;
    // WaveOps follows the wave and quad operations declared: a lane count known
    // in advance is a literal and needs none.
    for (const auto& [function, text] : declarations_)
        if (function.starts_with("wave") || function.starts_with("quad")) flags |= 0x80000;
    if (uses_half_) flags |= 0x800020;
    if (loads_uav_) flags |= 0x2000;
    // More than 8 UAV registers, ranges counted whole (per-level texture views).
    unsigned uav_registers = 0;
    for (const int root : uavs_) uav_registers += roots_[root].range;
    if (uav_registers > 8) flags |= 0x8000;
    if (uses_uav_ && stage == 'v') flags |= 0x10000;
    const bool any = !srvs_.empty() || !uavs_.empty() || constants_size_ || !samplers_.empty();
    const auto resources = any ? node("!{" + srvs + ", " + uavs + ", " + cbvs + ", " + samplers + "}") : std::string("null");
    const auto in = signature(inputs_), out = signature(outputs_);
    const auto signatures = stage == 'c' ? std::string("null") : node("!{" + in + ", " + out + ", null}");
    std::string properties = flags ? "i32 0, i64 " + std::to_string(flags) : "";
    if (stage == 'c') properties += (flags ? ", " : "") + std::string("i32 4, ") +
        node("!{i32 " + str(options_.threadgroup[0]) + ", i32 " + str(options_.threadgroup[1]) + ", i32 " + str(options_.threadgroup[2]) + "}");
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
                bind(out, name, r.slot, r.range, space_of(r), r.writable ? 1 : 0, index, non_uniform, kind | (r.writable ? 0x1000 : 0),
                     buffer ? 0 : component | (4u << 8));
            }
        };
        for (const auto& r : roots_) if (!r.handle.empty()) bind_root(handles, r.handle, r, str(r.slot), false);
        for (auto& e : element_handles_) {
            std::string text;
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
        for (const auto& e : element_handles_) {
            const auto& r = roots_[e.root];
            const int cls = r.kind == Root::Sampler ? 3 : r.writable ? 1 : 0;
            const auto text = "  " + e.name + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 " + str(cls) + ", i32 " +
                              str(int64_t(r.range_id)) + ", i32 " + e.index + ", i1 " + (literal(e.index) ? "false" : "true") + ")\n";
            for (auto& chunk : code_) if (chunk == "  " + e.marker + "\n") { chunk = text; break; }
        }
        prologue_.insert(0, handles);
    }
    const auto entry_id = node("!{void ()* @main, !\"main\", " + signatures + ", " + resources + ", " +
                               (properties.empty() ? "null" : node("!{" + properties + "}")) + "}");
    out_.text = finish_module(any ? resources : "", entry_id, stage == 'v' ? "vs" : stage == 'p' ? "ps" : "cs", out_.shader_minor);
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
    // Constant globals whose loads all folded to literals are left out: the
    // validator rejects unused internal declarations.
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

Translation translate(Module& module, const TranslateOptions& options) { return Translator(module, options).run(); }
char stage_of(const Module& module) { return entry_of(module).second; }
std::optional<ArgumentLayout> argument_buffer_layout(const Module& m, unsigned buffer_index) {
    const auto entry = entry_of(m).first;
    const auto find = [&](const Metadata& n, std::string_view key) -> size_t {
        for (size_t i = 0; i < n.items.size(); ++i) if (m.text(n, i) == key) return i;
        return n.items.size();
    };
    for (auto id : m.node(entry->items.at(2)).items) {
        const auto& n = m.node(id);
        if (n.items.size() < 2 || m.text(n, 1) != "air.indirect_buffer") continue;
        const auto at = find(n, "air.location_index"), info_at = find(n, "air.struct_type_info");
        if (at + 1 >= n.items.size() || m.integer(n, at + 1) != buffer_index) continue;
        if (info_at + 1 >= n.items.size()) throw std::runtime_error("AIR argument buffer without a structure");
        ArgumentLayout layout;
        const auto size_at = find(n, "air.arg_type_size"), align_at = find(n, "air.arg_type_align_size");
        if (size_at + 1 >= n.items.size() || align_at + 1 >= n.items.size()) throw std::runtime_error("AIR argument buffer without a size");
        layout.length = m.integer(n, size_at + 1);
        layout.alignment = m.integer(n, align_at + 1);
        const auto& info = m.node(n.items[info_at + 1]);
        for (size_t k = 5; k + 1 < info.items.size(); ++k) {
            if (m.text(info, k) != "air.indirect_argument") continue;
            const auto& node = m.node(info.items[k + 1]);
            const auto kind = m.text(node, 1);
            ArgumentMember member;
            if (kind == "air.buffer") member.kind = ArgumentMember::Buffer;
            else if (kind == "air.texture") member.kind = ArgumentMember::Texture;
            else if (kind == "air.sampler") member.kind = ArgumentMember::Sampler;
            else if (kind == "air.indirect_constant") member.kind = ArgumentMember::Constant;
            else unsupported("argument buffer member " + std::string(kind));
            const auto where = find(node, "air.location_index");
            if (where + 2 >= node.items.size()) throw std::runtime_error("AIR argument buffer member without an id");
            member.id = unsigned(m.integer(node, where + 1));
            member.count = unsigned(std::max<uint64_t>(1, m.integer(node, where + 2)));
            member.offset = m.integer(info, k - 5);
            member.size = m.integer(info, k - 4);
            layout.members.push_back(member);
        }
        return layout;
    }
    return {};
}
namespace {
std::vector<StructMember> struct_members(const Module& m, const Metadata& n) {
    std::vector<StructMember> out, nested;
    bool structure = false;
    for (size_t i = 0; i < n.items.size();) {
        const auto key = m.text(n, i);
        if (key == "air.struct_type_info" && i + 1 < n.items.size()) {
            nested = struct_members(m, m.node(n.items[i + 1]));
            structure = true;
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
        s.structure = structure;
        s.members = std::move(nested);
        nested.clear();
        structure = false;
        out.push_back(std::move(s));
        i += 5;
    }
    return out;
}
}

std::vector<DeclaredArgument> declared_arguments(const Module& m) {
    const auto entry = entry_of(m).first;
    const auto find = [&](const Metadata& n, std::string_view key) -> size_t {
        for (size_t i = 0; i < n.items.size(); ++i) if (m.text(n, i) == key) return i;
        return n.items.size();
    };
    std::vector<DeclaredArgument> out;
    for (auto id : m.node(entry->items.at(2)).items) {
        const auto& n = m.node(id);
        if (n.items.size() < 2) continue;
        const auto kind = m.text(n, 1);
        DeclaredArgument a;
        if (kind == "air.buffer" || kind == "air.indirect_buffer") {
            const auto space = find(n, "air.address_space");
            a.kind = space + 1 < n.items.size() && m.integer(n, space + 1) == 3 ? "threadgroup" : "buffer";
        } else if (kind == "air.texture") {
            a.kind = "texture";
        } else if (kind == "air.sampler") {
            a.kind = "sampler";
        } else if (kind.find("function_table") != std::string_view::npos ||
                   kind.find("acceleration_structure") != std::string_view::npos ||
                   kind.find("imageblock") != std::string_view::npos) {
            unsupported("reflection of " + std::string(kind));
        } else {
            continue; // stage inputs and built-in values are no resources
        }
        const auto at = find(n, "air.location_index");
        if (at + 2 >= n.items.size()) throw std::runtime_error("AIR resource without a location");
        a.index = unsigned(m.integer(n, at + 1));
        a.count = unsigned(std::max<uint64_t>(1, m.integer(n, at + 2)));
        if (const auto name = find(n, "air.arg_name"); name + 1 < n.items.size()) a.name = m.text(n, name + 1);
        if (const auto type = find(n, "air.arg_type_name"); type + 1 < n.items.size()) a.type_name = m.text(n, type + 1);
        a.access = find(n, "air.read_write") < n.items.size() ? "read_write" :
                   find(n, "air.write") < n.items.size() ? "write_only" : "read_only";
        a.active = find(n, "air.arg_unused") == n.items.size();
        if (a.kind == "buffer") {
            if (const auto size = find(n, "air.arg_type_size"); size + 1 < n.items.size()) a.size = m.integer(n, size + 1);
            if (const auto align = find(n, "air.arg_type_align_size"); align + 1 < n.items.size()) a.alignment = m.integer(n, align + 1);
            const auto space = find(n, "air.address_space");
            a.constant = space + 1 < n.items.size() && m.integer(n, space + 1) == 2;
            if (const auto info = find(n, "air.struct_type_info"); info + 1 < n.items.size()) {
                a.structure = true;
                a.members = struct_members(m, m.node(n.items[info + 1]));
            }
        }
        out.push_back(std::move(a));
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
