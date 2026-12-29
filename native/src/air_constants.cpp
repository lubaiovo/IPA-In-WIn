#include "air_constants.h"
#include "air_to_dxil.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>

namespace ipa::air {
namespace {
[[noreturn]] void unsupported(const std::string& what) {
    throw std::runtime_error("AIR function constant initializer: " + what + " is not supported");
}

// MTLArgument.h MTLDataType: the scalar type, then its 2, 3 and 4 vectors.
struct Scalar { const char* name; uint32_t data_type; unsigned size; };
constexpr Scalar kScalars[] = {
    {"float", 3, 4}, {"half", 16, 2}, {"int", 29, 4}, {"uint", 33, 4}, {"short", 37, 2}, {"ushort", 41, 2},
    {"char", 45, 1}, {"uchar", 49, 1}, {"bool", 53, 1}, {"long", 81, 8}, {"ulong", 85, 8}, {"bfloat", 121, 2},
};
// "float4" -> {MTLDataTypeFloat4, packed size}; nullopt for other names.
std::optional<std::pair<uint32_t, unsigned>> data_type(std::string_view name) {
    unsigned count = 1;
    if (!name.empty() && name.back() >= '2' && name.back() <= '4') {
        count = unsigned(name.back() - '0');
        name.remove_suffix(1);
    }
    for (const auto& s : kScalars)
        if (name == s.name) return std::pair{s.data_type + count - 1, s.size * count};
    return std::nullopt;
}

struct Val {
    std::vector<uint64_t> lanes{0}; // one per vector element, one for a scalar
    uint32_t type = kNone;
    int64_t global = -1; // pointer: global index and byte offset
    uint64_t offset = 0;
    uint64_t bits() const { return lanes.at(0); }
};

class Evaluator {
public:
    explicit Evaluator(Module& m) : m_(m) {}

    std::vector<uint8_t>& memory(uint32_t global) {
        auto it = memory_.find(global);
        if (it != memory_.end()) return it->second;
        const auto& g = m_.globals.at(global);
        std::vector<uint8_t> bytes(size_t(m_.size(g.type)));
        if (g.initializer != kNone) image(g.initializer, 0, bytes);
        return memory_.emplace(global, std::move(bytes)).first->second;
    }
    std::map<uint32_t, std::vector<uint8_t>> memory_;
    std::map<uint32_t, bool> defined_; // function constant globals

    void run(const Function& f) {
        if (f.declaration || f.blocks.empty()) unsupported("static initializer without a body");
        std::map<uint32_t, Val> values;
        size_t block = 0, previous = SIZE_MAX, steps = 0;
        const auto get = [&](uint32_t id) -> Val {
            if (auto* c = constant(f, id)) return evaluate(f, *c, values);
            auto it = values.find(id);
            if (it == values.end()) unsupported("value order");
            return it->second;
        };
        for (;;) {
            const auto& code = f.blocks.at(block).code;
            size_t next = SIZE_MAX;
            for (const auto& i : code) {
                if (++steps > 1'000'000) unsupported("initializer that does not finish");
                Val r;
                r.type = i.type;
                r.lanes.assign(i.type == kNone ? 1 : lanes(i.type), 0);
                switch (i.op) {
                case Op::Load: r.lanes = read(get(i.args.at(0)), i.type); break;
                case Op::Store: {
                    const auto p = get(i.args.at(0)), v = get(i.args.at(1));
                    write(p, v.type != kNone ? v.type : i.code, v.lanes);
                    continue;
                }
                case Op::Binary: {
                    const auto a = get(i.args.at(0)), b = get(i.args.at(1));
                    for (size_t k = 0; k < r.lanes.size(); ++k) r.lanes[k] = binary(i.code, scalar(i.type), a.lanes.at(k), b.lanes.at(k));
                    break;
                }
                case Op::Compare: {
                    const auto a = get(i.args.at(0)), b = get(i.args.at(1));
                    for (size_t k = 0; k < r.lanes.size(); ++k) r.lanes[k] = compare(i.code, scalar(a.type), a.lanes.at(k), b.lanes.at(k));
                    break;
                }
                case Op::Cast: {
                    const auto a = get(i.args.at(0));
                    if (a.global >= 0) { r = a; r.type = i.type; break; } // pointer casts keep the address
                    if (a.lanes.size() != r.lanes.size()) unsupported("cast between vectors of different lengths");
                    for (size_t k = 0; k < r.lanes.size(); ++k) r.lanes[k] = cast(i.code, scalar(a.type), scalar(i.type), a.lanes[k]);
                    break;
                }
                // FUNC_CODE_INST_VSELECT operands: true value, false value, condition (i1 or a vector of i1).
                case Op::Select: {
                    const auto t = get(i.args.at(0)), e = get(i.args.at(1)), condition = get(i.args.at(2));
                    if (condition.lanes.size() == 1) { r = condition.bits() & 1 ? t : e; r.type = i.type; break; }
                    for (size_t k = 0; k < r.lanes.size(); ++k) r.lanes[k] = condition.lanes.at(k) & 1 ? t.lanes.at(k) : e.lanes.at(k);
                    break;
                }
                case Op::Extract: {
                    const auto v = get(i.args.at(0));
                    r.lanes = {v.lanes.at(size_t(get(i.args.at(1)).bits()))};
                    break;
                }
                case Op::Insert: {
                    r = get(i.args.at(0));
                    r.lanes.at(size_t(get(i.args.at(2)).bits())) = get(i.args.at(1)).bits();
                    break;
                }
                case Op::Shuffle: {
                    auto both = get(i.args.at(0)).lanes;
                    const auto second = get(i.args.at(1)).lanes;
                    const auto order = get(i.args.at(2));
                    both.insert(both.end(), second.begin(), second.end());
                    for (size_t k = 0; k < r.lanes.size(); ++k) {
                        const auto pick = size_t(order.lanes.at(k));
                        r.lanes[k] = pick < both.size() ? both[pick] : 0; // undef lanes
                    }
                    break;
                }
                case Op::Freeze: r = get(i.args.at(0)); break;
                case Op::Gep: {
                    if (i.code == kNone) unsupported("getelementptr without a source type");
                    std::vector<Val> indices;
                    for (size_t k = 1; k < i.args.size(); ++k) indices.push_back(get(i.args[k]));
                    r = address(get(i.args.at(0)), i.code, indices);
                    r.type = i.type;
                    break;
                }
                case Op::Call: r.lanes = {call(i, get)}; break;
                case Op::Phi: {
                    bool found = false;
                    for (size_t k = 0; k < i.args.size(); ++k) if (i.extra.at(k) == previous) { r = get(i.args[k]); found = true; break; }
                    if (!found) unsupported("phi without the incoming block");
                    r.type = i.type;
                    break;
                }
                case Op::Branch:
                    next = i.args.empty() || (get(i.args[0]).bits() & 1) ? i.extra.at(0) : i.extra.at(1);
                    continue;
                case Op::Switch: {
                    // LLVM FUNC_CODE_INST_SWITCH (21D61 AIR static initializers).
                    // args[0] selects a case. extra[0] is the default edge.
                    // Compare the actual iN bit patterns, including sign-extended
                    // constants. Keep the normal block transition for successor PHIs.
                    if (i.args.empty() || i.args.size() != i.extra.size() || &i != &code.back())
                        unsupported("malformed switch");
                    const auto& type = m_.types.at(i.code);
                    if (type.kind != Type::Int || !type.bits || type.bits > 64) unsupported("switch type");
                    const auto selector = get(i.args[0]);
                    if (selector.type != i.code || selector.lanes.size() != 1) unsupported("switch selector");
                    const auto bits = mask(i.code);
                    const auto key = selector.bits() & bits;
                    if (i.extra[0] >= f.blocks.size()) unsupported("switch default block");
                    next = i.extra[0];
                    std::set<uint64_t> seen;
                    for (size_t k = 1; k < i.args.size(); ++k) {
                        const auto* c = constant(f, i.args[k]);
                        if (!c || c->type != i.code || (c->kind != Constant::Integer && c->kind != Constant::Null))
                            unsupported("switch case without an integer constant");
                        if (i.extra[k] >= f.blocks.size()) unsupported("switch case block");
                        const auto label = c->kind == Constant::Null ? uint64_t(0) : c->bits & bits;
                        if (!seen.insert(label).second) unsupported("duplicate switch case");
                        if (label == key) next = i.extra[k];
                    }
                    continue;
                }
                case Op::Return: return;
                default: unsupported("instruction " + std::to_string(int(i.op)));
                }
                if (i.result != kNone) values[i.result] = r;
            }
            if (next == SIZE_MAX || next >= f.blocks.size()) unsupported("block without a terminator");
            previous = block;
            block = next;
        }
    }

private:
    Module& m_;

    const Constant* constant(const Function& f, uint32_t id) const {
        if (id < m_.values.size()) return &m_.values[id];
        if (id < f.first_constant) return nullptr;
        const auto index = id - f.first_constant;
        return index < f.constants.size() ? &f.constants[index] : nullptr;
    }
    Val evaluate(const Function& f, const Constant& c, const std::map<uint32_t, Val>& values) {
        Val v;
        v.type = c.type;
        const bool pointer = m_.types.at(c.type).kind == Type::Pointer;
        switch (c.kind) {
        case Constant::Null: case Constant::Undef:
            if (!pointer) v.lanes.assign(lanes(c.type), 0);
            return v;
        case Constant::Integer: case Constant::Real: v.lanes = {c.bits & mask(c.type)}; return v;
        case Constant::Data: // a vector of numbers
            v.lanes.clear();
            for (auto item : c.items) v.lanes.push_back(item & mask(scalar(c.type)));
            return v;
        case Constant::Aggregate: {
            if (m_.types.at(c.type).kind != Type::Vector) unsupported("aggregate value");
            v.lanes.clear();
            for (auto item : c.items) {
                const auto* element = constant(f, uint32_t(item));
                if (!element) unsupported("vector constant of an instruction");
                v.lanes.push_back(evaluate(f, *element, values).bits());
            }
            return v;
        }
        case Constant::Global: v.global = int64_t(c.bits); return v;
        case Constant::Cast: {
            const auto* inner = constant(f, uint32_t(c.items.at(0)));
            if (!inner) unsupported("constant cast of an instruction");
            auto base = evaluate(f, *inner, values);
            if (base.global < 0) unsupported("constant cast " + std::to_string(c.opcode));
            base.type = c.type;
            return base;
        }
        case Constant::Gep: {
            const auto* base = constant(f, uint32_t(c.items.at(0)));
            if (!base) unsupported("constant getelementptr of an instruction");
            std::vector<Val> indices;
            for (size_t k = 1; k < c.items.size(); ++k) {
                const auto* index = constant(f, uint32_t(c.items[k]));
                if (!index) unsupported("constant getelementptr index");
                indices.push_back(evaluate(f, *index, values));
            }
            auto r = address(evaluate(f, *base, values), c.pointee, indices);
            r.type = c.type;
            return r;
        }
        default: unsupported("constant kind " + std::to_string(int(c.kind)));
        }
    }
    Val address(Val base, uint32_t pointee, const std::vector<Val>& indices) {
        if (base.global < 0) unsupported("address that is not a global");
        uint32_t t = pointee;
        for (size_t k = 0; k < indices.size(); ++k) {
            const auto index = int64_t(sign(indices[k].bits(), indices[k].type));
            if (k == 0) { base.offset += uint64_t(index * int64_t(m_.size(t))); continue; }
            const auto& aggregate = m_.types.at(t);
            if (aggregate.kind == Type::Struct) {
                base.offset += m_.field(t, size_t(index));
                t = aggregate.members.at(size_t(index));
            } else if (aggregate.kind == Type::Array || aggregate.kind == Type::Vector) {
                t = aggregate.element;
                base.offset += uint64_t(index * int64_t(m_.size(t)));
            } else unsupported("getelementptr into a scalar");
        }
        return base;
    }
    size_t lanes(uint32_t type) const {
        const auto& t = m_.types.at(type);
        return t.kind == Type::Vector ? size_t(t.count) : 1;
    }
    uint32_t scalar(uint32_t type) const {
        const auto& t = m_.types.at(type);
        return t.kind == Type::Vector ? t.element : type;
    }
    unsigned width(uint32_t type) const {
        const auto& t = m_.types.at(type);
        switch (t.kind) {
        case Type::Int: return t.bits;
        case Type::Half: return 16;
        case Type::Float: return 32;
        case Type::Double: return 64;
        default: unsupported("value type " + std::to_string(int(t.kind)));
        }
    }
    uint64_t mask(uint32_t type) const {
        const auto w = width(type);
        return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1;
    }
    uint64_t sign(uint64_t bits, uint32_t type) const {
        const auto w = width(type);
        return w >= 64 ? bits : uint64_t(int64_t(bits << (64 - w)) >> (64 - w));
    }
    // Scalars and vectors; vector elements are m_.size(element) apart.
    std::vector<uint64_t> read(const Val& p, uint32_t type) {
        if (p.global < 0) unsupported("load from an address that is not a global");
        auto& bytes = memory(uint32_t(p.global));
        const auto element = scalar(type);
        const uint64_t size = width(element) / 8, stride = m_.size(element);
        std::vector<uint64_t> out(lanes(type));
        for (size_t k = 0; k < out.size(); ++k) {
            const auto at = p.offset + k * stride;
            if (!size || at + size > bytes.size()) unsupported("load outside its global");
            std::memcpy(&out[k], bytes.data() + at, size);
        }
        return out;
    }
    void write(const Val& p, uint32_t type, const std::vector<uint64_t>& v) {
        if (p.global < 0) unsupported("store to an address that is not a global");
        auto& bytes = memory(uint32_t(p.global));
        const auto element = scalar(type);
        const uint64_t size = width(element) / 8, stride = m_.size(element);
        if (v.size() != lanes(type)) unsupported("store of a value of another type");
        for (size_t k = 0; k < v.size(); ++k) {
            const auto at = p.offset + k * stride;
            if (!size || at + size > bytes.size()) unsupported("store outside its global");
            std::memcpy(bytes.data() + at, &v[k], size);
        }
    }
    void image(uint32_t id, uint64_t at, std::vector<uint8_t>& bytes) {
        const auto& c = m_.values.at(id);
        const auto put = [&](uint32_t type, uint64_t where, uint64_t bits) {
            const auto size = m_.size(type);
            if (where + size > bytes.size() || size > 8) unsupported("global initializer");
            std::memcpy(bytes.data() + where, &bits, size_t(size));
        };
        switch (c.kind) {
        case Constant::Null: case Constant::Undef: return;
        case Constant::Integer: case Constant::Real: put(c.type, at, c.bits); return;
        case Constant::Data: {
            const auto element = m_.types.at(c.type).element;
            for (size_t k = 0; k < c.items.size(); ++k) put(element, at + k * m_.size(element), c.items[k]);
            return;
        }
        case Constant::Aggregate: {
            const auto& t = m_.types.at(c.type);
            for (size_t k = 0; k < c.items.size(); ++k)
                image(uint32_t(c.items[k]), at + (t.kind == Type::Struct ? m_.field(c.type, k) : k * m_.size(t.element)), bytes);
            return;
        }
        default: unsupported("global initializer kind " + std::to_string(int(c.kind)));
        }
    }
    static double real(uint64_t bits, unsigned w) {
        if (w == 32) return double(std::bit_cast<float>(uint32_t(bits)));
        if (w == 64) return std::bit_cast<double>(bits);
        unsupported("half precision arithmetic");
    }
    static uint64_t real_bits(double v, unsigned w) {
        if (w == 32) return std::bit_cast<uint32_t>(float(v));
        if (w == 64) return std::bit_cast<uint64_t>(v);
        unsupported("half precision arithmetic");
    }
    bool floating(uint32_t type) const {
        const auto k = m_.types.at(type).kind;
        return k == Type::Half || k == Type::Float || k == Type::Double;
    }
    // LLVM bitcode BinaryOpcodes: add sub mul udiv sdiv urem srem shl lshr ashr and or xor.
    uint64_t binary(uint32_t op, uint32_t type, uint64_t a, uint64_t b) {
        const auto w = width(type);
        if (floating(type)) {
            const double x = real(a, w), y = real(b, w);
            switch (op) {
            case 0: return real_bits(x + y, w);
            case 1: return real_bits(x - y, w);
            case 2: return real_bits(x * y, w);
            case 4: return real_bits(x / y, w);
            case 6: return real_bits(std::fmod(x, y), w);
            default: unsupported("floating point operation " + std::to_string(op));
            }
        }
        const auto sa = int64_t(sign(a, type)), sb = int64_t(sign(b, type));
        uint64_t r;
        switch (op) {
        case 0: r = a + b; break;
        case 1: r = a - b; break;
        case 2: r = a * b; break;
        case 3: case 4: case 5: case 6:
            if (!(b & mask(type))) unsupported("division by zero");
            r = op == 3 ? (a & mask(type)) / (b & mask(type)) : op == 4 ? uint64_t(sa / sb)
              : op == 5 ? (a & mask(type)) % (b & mask(type)) : uint64_t(sa % sb);
            break;
        case 7: r = (b & mask(type)) >= w ? 0 : a << (b & mask(type)); break;
        case 8: r = (b & mask(type)) >= w ? 0 : (a & mask(type)) >> (b & mask(type)); break;
        case 9: r = uint64_t(sa >> std::min<uint64_t>(b & mask(type), w - 1)); break;
        case 10: r = a & b; break;
        case 11: r = a | b; break;
        case 12: r = a ^ b; break;
        default: unsupported("integer operation " + std::to_string(op));
        }
        return r & mask(type);
    }
    // FCmpInst predicates 0-15, ICmpInst predicates 32-41.
    uint64_t compare(uint32_t predicate, uint32_t type, uint64_t a, uint64_t b) {
        if (predicate < 16) {
            const auto w = width(type);
            const double x = real(a, w), y = real(b, w);
            const bool unordered = std::isnan(x) || std::isnan(y);
            const bool lt = x < y, gt = x > y, eq = x == y;
            switch (predicate) {
            case 0: return 0;
            case 1: return eq; case 2: return gt; case 3: return gt || eq; case 4: return lt; case 5: return lt || eq;
            case 6: return !unordered && !eq; case 7: return !unordered; case 8: return unordered;
            case 9: return unordered || eq; case 10: return unordered || gt; case 11: return unordered || gt || eq;
            case 12: return unordered || lt; case 13: return unordered || lt || eq; case 14: return unordered || !eq;
            default: return 1;
            }
        }
        const auto ua = a & mask(type), ub = b & mask(type);
        const auto sa = int64_t(sign(a, type)), sb = int64_t(sign(b, type));
        switch (predicate) {
        case 32: return ua == ub; case 33: return ua != ub;
        case 34: return ua > ub; case 35: return ua >= ub; case 36: return ua < ub; case 37: return ua <= ub;
        case 38: return sa > sb; case 39: return sa >= sb; case 40: return sa < sb; case 41: return sa <= sb;
        default: unsupported("comparison " + std::to_string(predicate));
        }
    }
    // CastOpcodes: trunc zext sext fptoui fptosi uitofp sitofp fptrunc fpext ptrtoint inttoptr bitcast.
    uint64_t cast(uint32_t op, uint32_t from, uint32_t to, uint64_t a) {
        const auto wf = width(from), wt = width(to);
        switch (op) {
        case 0: case 1: return a & mask(from) & mask(to);
        case 2: return sign(a, from) & mask(to);
        case 3: return uint64_t(real(a, wf)) & mask(to);
        case 4: return uint64_t(int64_t(real(a, wf))) & mask(to);
        case 5: return real_bits(double(a & mask(from)), wt);
        case 6: return real_bits(double(int64_t(sign(a, from))), wt);
        case 7: case 8: return real_bits(real(a, wf), wt);
        case 11: if (wf == wt) return a & mask(to); [[fallthrough]];
        default: unsupported("cast " + std::to_string(op));
        }
    }
    template <class Get> uint64_t call(const Instruction& i, Get& get) {
        const auto& callee = m_.values.at(i.code);
        if (callee.kind != Constant::Function) unsupported("indirect call");
        const auto& name = m_.functions.at(size_t(callee.bits)).name;
        if (name == "air.is_function_constant_defined") {
            const auto p = get(i.args.at(0));
            const auto it = p.global >= 0 ? defined_.find(uint32_t(p.global)) : defined_.end();
            if (it == defined_.end()) unsupported("is_function_constant_defined of a global that is no function constant");
            return it->second;
        }
        // Folds a predicate to 0 or 1 (the predicate globals are i8 booleans).
        if (name.starts_with("air.normalize_function_constant_predicate.")) {
            const auto v = get(i.args.at(0));
            return (v.bits() & mask(scalar(v.type))) != 0;
        }
        // AIR convert.<dst kind>.<dst>.<src kind>.<src>, as in air_to_dxil.
        // The signedness comes from the intrinsic, not LLVM's signless iN.
        // In particular u.i1 true is +1.0, whereas s.i1 true is -1.0.
        if (name.starts_with("air.convert.f.") && i.args.size() == 1) {
            const auto v = get(i.args[0]);
            const auto& src = m_.types.at(v.type);
            const auto dst = m_.types.at(i.type).kind;
            if (src.kind == Type::Int && src.bits && src.bits <= 64 && v.lanes.size() == 1 &&
                (dst == Type::Float || dst == Type::Double)) {
                const auto prefix = "air.convert.f.f" + std::to_string(width(i.type));
                const auto suffix = ".i" + std::to_string(src.bits);
                const auto convert = [dst](auto value) -> uint64_t {
                    // Round directly to the destination precision even for i64.
                    if (dst == Type::Float) return std::bit_cast<uint32_t>(static_cast<float>(value));
                    return std::bit_cast<uint64_t>(static_cast<double>(value));
                };
                if (name == prefix + ".u" + suffix) return convert(v.bits() & mask(v.type));
                if (name == prefix + ".s" + suffix) return convert(int64_t(sign(v.bits(), v.type)));
            }
        }
        unsupported("call to " + name);
    }
};

uint32_t global_of(const Module& m, uint32_t value) {
    const auto& c = m.values.at(value);
    if (c.kind == Constant::Global) return uint32_t(c.bits);
    if (c.kind == Constant::Cast && !c.items.empty()) return global_of(m, uint32_t(c.items[0]));
    throw std::runtime_error("AIR function constant metadata without a global");
}
} // namespace

std::vector<ConstantValue> read_constant_values(std::span<const uint8_t> bytes) {
    size_t at = 0;
    const auto word = [&] {
        uint32_t v;
        if (bytes.size() - at < 4) throw std::invalid_argument("Metal function constant values");
        std::memcpy(&v, bytes.data() + at, 4);
        at += 4;
        return v;
    };
    const auto take = [&](uint32_t n) {
        if (bytes.size() - at < n) throw std::invalid_argument("Metal function constant values");
        std::vector<uint8_t> out(bytes.begin() + ptrdiff_t(at), bytes.begin() + ptrdiff_t(at + n));
        at += n;
        return out;
    };
    std::vector<ConstantValue> values;
    if (bytes.empty()) return values;
    for (auto count = word(); count; --count) {
        ConstantValue v;
        v.index = word();
        v.data_type = word();
        const auto name = take(word());
        v.name.assign(name.begin(), name.end());
        v.bytes = take(word());
        values.push_back(std::move(v));
    }
    if (at != bytes.size()) throw std::invalid_argument("Metal function constant values");
    return values;
}

namespace {
bool required(const Module& m, const Metadata& n) {
    if (n.items.size() < 5) throw std::runtime_error("AIR function constant metadata without its required flag");
    return m.integer(n, 4) != 0;
}
}

std::vector<DeclaredConstant> declared_constants(const Module& m) {
    std::vector<DeclaredConstant> out;
    const auto* declared = m.find_named("air.function_constants");
    if (!declared) return out;
    for (auto id : *declared) {
        const auto& n = m.node(id);
        const std::string type(m.text(n, 1));
        const auto expected = data_type(type);
        if (!expected) throw std::runtime_error("AIR function constant of type " + type + " is not supported");
        out.push_back({std::string(m.text(n, 2)), uint32_t(m.integer(n, 3)), expected->first, required(m, n)});
    }
    return out;
}

std::vector<StageAttribute> stage_attributes(const Module& m) {
    std::vector<StageAttribute> out;
    for (const char* name : {"air.vertex", "air.kernel"}) {
        const auto* list = m.find_named(name);
        if (!list || list->empty()) continue;
        const auto& entry = m.node(list->at(0));
        if (entry.items.size() < 3) continue;
        // An argument that lost its last use to the optimizer is not active
        // either, and has no air.arg_unused.
        const auto& f = m.functions.at(size_t(m.values.at(m.value(entry, 0)).bits));
        const auto used = [&](uint64_t argument) {
            const auto id = f.first_argument + argument;
            for (const auto& block : f.blocks) for (const auto& i : block.code)
                if (std::ranges::find(i.args, id) != i.args.end()) return true;
            return false;
        };
        const auto append = [&](const Metadata& n, size_t start, bool active, bool patch, bool control) {
            StageAttribute a;
            a.active = active;
            a.patch = patch;
            a.control = control;
            for (size_t i = start; i < n.items.size(); ++i) {
                const auto key = m.text(n, i);
                if (key == "air.location_index") {
                    a.index = uint32_t(m.integer(n, i + 1));
                    if (m.integer(n, i + 2) != 1) throw std::runtime_error("AIR stage attribute array");
                    i += 2;
                } else if (key == "air.arg_type_name") {
                    const std::string type(m.text(n, ++i));
                    const auto known = data_type(type);
                    if (!known) throw std::runtime_error("AIR stage attribute of type " + type + " is not supported");
                    a.data_type = known->first;
                } else if (key == "air.arg_name") a.name = m.text(n, ++i);
                else if (key == "air.arg_unused") a.active = false;
            }
            out.push_back(std::move(a));
        };
        for (const auto id : m.node(entry.items[2]).items) {
            if (m.disabled.contains(id)) continue;
            const auto& n = m.node(id);
            const auto kind = m.text(n, 1);
            if (kind == "air.patch_control_point_input") {
                // The accessor reference precedes the individual field nodes.
                for (size_t i = 3; i < n.items.size(); ++i)
                    append(m.node(n.items[i]), 0, used(m.integer(n, 0)), false, true);
            } else if (kind == "air.vertex_input" || kind == "air.stage_in" || kind == "air.patch_input") {
                append(n, 2, used(m.integer(n, 0)), kind == "air.patch_input", false);
            }
        }
    }
    return out;
}

uint32_t declared_return_type(const Module& m) {
    const Metadata* entry = nullptr;
    // air.visible: a [[visible]] function (MTLFunctionTypeVisible), whose
    // node has the layout of the others: function, outputs, arguments.
    for (const char* name : {"air.vertex", "air.fragment", "air.kernel", "air.visible"})
        if (const auto* list = m.find_named(name); list && !list->empty()) entry = &m.node(list->at(0));
    if (!entry || entry->items.empty()) {
        std::string names;
        for (const auto& [name, items] : m.named) names += " " + name;
        throw std::runtime_error("AIR module without an entry point (named metadata:" + names + ")");
    }
    const auto& f = m.values.at(m.value(*entry, 0));
    if (f.kind != Constant::Function) throw std::runtime_error("AIR entry point metadata");
    const auto& result = m.types.at(m.types.at(m.functions.at(size_t(f.bits)).type).element);
    if (result.kind == Type::Void) return 0; // MTLDataTypeNone
    if (result.kind == Type::Struct) return 1; // MTLDataTypeStruct
    // One value: the type name of the single entry of the output list.
    if (entry->items.size() > 1) {
        const auto& outputs = m.node(entry->items[1]);
        if (outputs.items.size() == 1) {
            const auto& n = m.node(outputs.items[0]);
            for (size_t i = 0; i + 1 < n.items.size(); ++i)
                if (m.text(n, i) == "air.arg_type_name") {
                    const std::string name(m.text(n, i + 1));
                    if (const auto type = data_type(name)) return type->first;
                    throw std::runtime_error("AIR function return type " + name + " is not supported");
                }
        }
    }
    throw std::runtime_error("AIR function return type without output metadata");
}

namespace {
// One type node of !air.stitching_info: {!"air.<kind>_type", i32 size,
// i32 alignment, null, ...}. A vector adds its element node and count; a
// structure its name and a list of {!"air.record_field", i32 offset,
// i32 alignment, type, !"name", null}; a texture its element node and access;
// a reference or pointer its pointee.
StitchingType stitching_type(const Module& m, const Metadata& n, int depth) {
    if (depth > 16) throw std::runtime_error("AIR stitching type nested too deeply");
    const std::string kind(m.text(n, 0));
    // MTLDataType of a scalar; vectors follow it (MTLArgument.h order).
    static const std::map<std::string_view, uint32_t> scalars{
        {"air.float_type", 3}, {"air.half_type", 16}, {"air.int_type", 29}, {"air.uint_type", 33}, {"air.short_type", 37}, {"air.ushort_type", 41},
        {"air.char_type", 45}, {"air.uchar_type", 49}, {"air.bool_type", 53}, {"air.long_type", 81}, {"air.ulong_type", 85}};
    static const std::map<std::string_view, uint32_t> textures{
        {"1d", 0}, {"1d_array", 1}, {"2d", 2}, {"2d_array", 3}, {"2d_ms", 4}, {"cube", 5}, {"cube_array", 6},
        {"3d", 7}, {"2d_ms_array", 8}, {"buffer_1d", 9}};
    const auto child = [&](size_t operand) -> const Metadata& {
        if (operand >= n.items.size() || n.items[operand] == kNone) throw std::runtime_error("AIR stitching type " + kind + " without its operand");
        return m.node(n.items[operand]);
    };
    StitchingType t;
    if (n.items.size() > 2) {
        t.size = m.integer(n, 1);
        t.alignment = m.integer(n, 2);
    }
    if (const auto s = scalars.find(kind); s != scalars.end()) {
        t.data_type = s->second;
        return t;
    }
    if (kind == "air.vector_type" || kind == "air.packed_vector_type") {
        const auto element = stitching_type(m, child(4), depth + 1);
        const auto count = n.items.size() > 5 ? m.integer(n, 5) : 0;
        if (element.kind != StitchingType::Value || count < 2 || count > 4)
            throw std::runtime_error("AIR stitching vector of " + std::to_string(count) + " elements");
        t.data_type = element.data_type + uint32_t(count) - 1;
        return t;
    }
    // {!"air.matrix_type", size, alignment, attributes, element, columns, rows}
    if (kind == "air.matrix_type") {
        const auto element = stitching_type(m, child(4), depth + 1);
        const auto columns = n.items.size() > 6 ? m.integer(n, 5) : 0, rows = n.items.size() > 6 ? m.integer(n, 6) : 0;
        const uint32_t base = element.kind != StitchingType::Value ? 0 : element.data_type == 3 ? 7 : element.data_type == 16 ? 20 : 0;
        if (!base || columns < 2 || columns > 4 || rows < 2 || rows > 4) throw std::runtime_error("AIR stitching matrix type");
        t.data_type = base + uint32_t(columns - 2) * 3 + uint32_t(rows - 2);
        return t;
    }
    if (kind == "air.struct_type") {
        t.kind = StitchingType::Struct;
        t.name = std::string(m.text(n, 4));
        for (auto id : child(5).items) {
            const auto& f = m.node(id);
            if (m.text(f, 0) != "air.record_field" || f.items.size() < 5) throw std::runtime_error("AIR stitching structure field");
            StitchingType::Field field;
            field.offset = m.integer(f, 1);
            field.type = std::make_shared<StitchingType>(stitching_type(m, m.node(f.items.at(3)), depth + 1));
            field.name = std::string(m.text(f, 4));
            t.fields.push_back(std::move(field));
        }
        return t;
    }
    for (const char* prefix : {"air.texture_", "air.depth_"}) {
        const std::string_view p(prefix);
        if (!kind.starts_with(p) || !kind.ends_with("_type")) continue;
        const auto shape = textures.find(std::string_view(kind).substr(p.size(), kind.size() - p.size() - 5));
        if (shape == textures.end()) break;
        t.kind = StitchingType::Texture;
        t.texture_type = shape->second;
        t.depth = p == "air.depth_";
        const auto element = stitching_type(m, child(4), depth + 1);
        if (element.kind != StitchingType::Value) throw std::runtime_error("AIR stitching texture element");
        t.data_type = element.data_type;
        t.name = std::string(m.text(n, 5));
        return t;
    }
    // {!"air.array_type", size, alignment, attributes, element, count}
    if (kind == "air.array_type") {
        t.kind = StitchingType::Array;
        t.pointee = std::make_shared<StitchingType>(stitching_type(m, child(4), depth + 1));
        t.count = n.items.size() > 5 ? m.integer(n, 5) : 0;
        if (!t.count) throw std::runtime_error("AIR stitching array without its length");
        return t;
    }
    if (kind == "air.sampler_type") {
        t.kind = StitchingType::Sampler;
        return t;
    }
    if (kind == "air.lvalue_reference_type" || kind == "air.pointer_type") {
        t.kind = StitchingType::Pointer;
        t.pointee = std::make_shared<StitchingType>(stitching_type(m, child(4), depth + 1));
        return t;
    }
    throw std::runtime_error("AIR stitching type " + kind + " is not supported");
}
}

std::vector<StitchingArgument> stitching_arguments(const Module& m) {
    const auto* visible = m.find_named("air.visible");
    if (!visible || visible->empty()) throw std::runtime_error("AIR module without a visible function");
    const auto& entry = m.node(visible->at(0));
    const Metadata* info = nullptr;
    for (auto id : entry.items)
        if (id < m.metadata.size() && m.metadata[id].kind == Metadata::Node && m.text(m.node(id), 0) == "air.stitching_info") info = &m.node(id);
    if (!info) throw std::runtime_error("AIR visible function without air.stitching_info");
    std::vector<StitchingArgument> out;
    // Operand 1 is the result's !"air.stitching_type"; the arguments follow.
    for (size_t i = 2; i < info->items.size(); ++i) {
        const auto& a = m.node(info->items[i]);
        if (m.text(a, 0) != "air.stitching_argument" || a.items.size() < 3) throw std::runtime_error("AIR stitching argument");
        const auto& typed = m.node(a.items[1]);
        if (m.text(typed, 0) != "air.stitching_type" || typed.items.size() < 2) throw std::runtime_error("AIR stitching argument type");
        out.push_back({std::string(m.text(a, 2)), stitching_type(m, m.node(typed.items[1]), 0)});
    }
    return out;
}

void specialize(Module& m, const std::vector<ConstantValue>& values) {
    const auto* declared = m.find_named("air.function_constants");
    if (!declared) return;
    Evaluator eval(m);
    for (auto id : *declared) {
        const auto& n = m.node(id);
        const auto global = global_of(m, m.value(n, 0));
        const std::string type(m.text(n, 1)), name(m.text(n, 2));
        const auto index = uint32_t(m.integer(n, 3));
        const auto expected = data_type(type);
        if (!expected) throw std::runtime_error("AIR function constant " + name + " of type " + type + " is not supported");
        const ConstantValue* value = nullptr;
        for (const auto& v : values) if (v.index == index) { value = &v; break; }
        if (!value) for (const auto& v : values) if (v.index == kNone && v.name == name) { value = &v; break; }
        // The fifth field is set when the function uses the value without
        // asking is_function_constant_defined: Metal needs a value then.
        if (!value && required(m, n))
            throw LinkError("function constant " + name + " (index " + std::to_string(index) + ", " + type + ") requires a value");
        eval.defined_[global] = value != nullptr;
        auto& bytes = eval.memory(global);
        std::fill(bytes.begin(), bytes.end(), uint8_t(0)); // no value: undefined, read as 0
        if (!value) continue;
        if (value->data_type != expected->first)
            throw LinkError("function constant " + name + " (index " + std::to_string(index) + ") is " + type +
                            ", the value has MTLDataType " + std::to_string(value->data_type));
        if (value->bytes.size() != expected->second || value->bytes.size() > bytes.size())
            throw std::invalid_argument("Metal function constant " + name + " value size");
        std::memcpy(bytes.data(), value->bytes.data(), value->bytes.size());
    }
    // llvm.global_ctors: [N x { i32 priority, ptr function, ptr data }].
    for (const auto& g : m.globals) {
        if (g.name != "llvm.global_ctors" || g.initializer == kNone) continue;
        const auto& list = m.values.at(g.initializer);
        // An empty list is written as zeroinitializer.
        if (list.kind == Constant::Null && list.type < m.types.size() && m.types[list.type].kind == Type::Array && !m.types[list.type].count) continue;
        if (list.kind != Constant::Aggregate) throw std::runtime_error("AIR llvm.global_ctors constant kind " + std::to_string(int(list.kind)));
        for (auto item : list.items) {
            const auto& entry = m.values.at(size_t(item));
            if (entry.kind != Constant::Aggregate || entry.items.size() < 2) throw std::runtime_error("AIR llvm.global_ctors entry");
            uint32_t callee = uint32_t(entry.items[1]);
            while (m.values.at(callee).kind == Constant::Cast) callee = uint32_t(m.values[callee].items.at(0));
            if (m.values.at(callee).kind != Constant::Function) throw std::runtime_error("AIR llvm.global_ctors function");
            eval.run(m.functions.at(size_t(m.values[callee].bits)));
        }
    }
    for (auto& [global, bytes] : eval.memory_)
        if (m.globals.at(global).address_space == 2) m.global_bytes[global] = bytes;
    m.constant_defined = eval.defined_;
    // Arguments and outputs that exist only when their predicate is true.
    for (uint32_t id = 0; id < m.metadata.size(); ++id) {
        auto& n = m.metadata[id];
        if (n.kind != Metadata::Node) continue;
        for (size_t k = 0; k + 1 < n.items.size(); ++k) {
            if (m.text(n, k) != "air.function_constant") continue;
            const auto& predicate = m.node(n.items[k + 1]);
            const auto global = global_of(m, m.value(predicate, 0));
            const auto& bytes = eval.memory(global);
            bool enabled = false;
            for (auto b : bytes) enabled = enabled || b;
            if (!enabled) m.disabled.insert(id);
            n.items.erase(n.items.begin() + ptrdiff_t(k), n.items.begin() + ptrdiff_t(k + 2));
            break;
        }
    }
    m.specialized = true;
}
} // namespace ipa::air
