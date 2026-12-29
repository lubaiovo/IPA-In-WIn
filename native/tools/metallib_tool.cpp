// Translates every function of a .metallib to DXIL and reports what is not
// supported. Development check for the translator, see native/README.md.
//   metallib-tool FILE [--dump DIRECTORY INDEX] [--step N] [--time] [--constants VALUES | --any-constants ROUNDS]
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "air_constants.h"
#include "air_to_dxil.h"
#include "dxil_assembler.h"
#include "metallib.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <thread>

using namespace ipa;
// Values for every constant that a function declares: 0, then 1, then a different arbitrary set for each round. A shader that
// picks its path with them has parts that no other choice translates.
static std::vector<air::ConstantValue> arbitrary_constants(const air::Module& module, size_t round) {
    std::vector<air::ConstantValue> out;
    uint32_t state = uint32_t(round) * 2654435761u + 1;
    const auto next = [&] { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; };
    for (const auto& c : air::declared_constants(module)) {
        // MTLDataType: a scalar and its three vectors in a row.
        struct Family { uint32_t first; unsigned size; char kind; };
        const Family* family = nullptr;
        static constexpr Family families[] = {{3, 4, 'f'}, {16, 2, 'h'}, {29, 4, 'i'}, {33, 4, 'i'}, {37, 2, 'i'}, {41, 2, 'i'},
                                              {45, 1, 'i'}, {49, 1, 'i'}, {53, 1, 'b'}, {81, 8, 'i'}, {85, 8, 'i'}};
        for (const auto& f : families) if (c.data_type >= f.first && c.data_type < f.first + 4) family = &f;
        if (!family) continue;
        air::ConstantValue v;
        v.index = c.index;
        v.data_type = c.data_type;
        const unsigned lanes = c.data_type - family->first + 1;
        for (unsigned k = 0; k < lanes; ++k) {
            uint64_t bits = round < 2 ? round : lanes > 1 ? next() : next() % 9; // a lone integer is a count or an index
            if (family->kind == 'b') bits &= 1;
            if (family->kind == 'f') { const float f = float(bits % 9); std::memcpy(&bits, &f, 4); }
            if (family->kind == 'h') bits = std::array<uint64_t, 4>{0, 0x3c00, 0x4000, 0x3800}[bits % 4];
            for (unsigned b = 0; b < family->size; ++b) v.bytes.push_back(uint8_t(bits >> (8 * b)));
        }
        out.push_back(std::move(v));
    }
    return out;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: metallib-tool FILE [--dump DIRECTORY INDEX] [--step N]\n"); return 2; }
    std::string dump;
    size_t only = SIZE_MAX, step = 1, rounds = 0; // --any-constants ROUNDS: see arbitrary_constants
    // --constants FILE: function constant values (IPAMetalTranslation.constants
    // format) that specialize every function that declares constants.
    std::optional<std::vector<air::ConstantValue>> constants;
    // --metadata INDEX: print the entry point metadata of one function.
    // --attributes: print the stage input attributes of every function.
    size_t metadata = SIZE_MAX;
    bool attributes = false;
    std::array<uint32_t, 31> threadgroup_memory{};
    bool advanced = false;
    bool ordered = false;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--dump") && i + 2 < argc) { dump = argv[i + 1]; only = std::stoull(argv[i + 2]); i += 2; }
        else if (!std::strcmp(argv[i], "--step") && i + 1 < argc) step = std::stoull(argv[++i]);
        else if (!std::strcmp(argv[i], "--metadata") && i + 1 < argc) metadata = std::stoull(argv[++i]);
        else if (!std::strcmp(argv[i], "--attributes")) attributes = true;
        else if (!std::strcmp(argv[i], "--ordered")) ordered = true; // fragment functions over ordered views, where they have one
        else if (!std::strcmp(argv[i], "--advanced-texture-ops")) advanced = true; // a D3D12 adapter with SM 6.7 AdvancedTextureOps
        else if (!std::strcmp(argv[i], "--threadgroup-memory") && i + 1 < argc) {
            // INDEX=BYTES, as setThreadgroupMemoryLength:atIndex: would give.
            const std::string item = argv[++i];
            const auto eq = item.find('=');
            threadgroup_memory.at(std::stoul(item.substr(0, eq))) = uint32_t(std::stoul(item.substr(eq + 1)));
        }
        else if (!std::strcmp(argv[i], "--any-constants") && i + 1 < argc) rounds = std::stoull(argv[++i]);
        // An empty MTLFunctionConstantValues: every function constant is undefined.
        else if (!std::strcmp(argv[i], "--no-constants")) constants.emplace();
        else if (!std::strcmp(argv[i], "--constants") && i + 1 < argc) {
            std::ifstream in(std::filesystem::u8path(argv[++i]), std::ios::binary);
            const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
            constants = air::read_constant_values(bytes);
        }
    }
    try {
        std::ifstream in(std::filesystem::u8path(argv[1]), std::ios::binary);
        const std::vector<uint8_t> file{std::istreambuf_iterator<char>(in), {}};
        // A file of bitcode alone is one function (IPA_DUMP_AIR, metal_air.cpp).
        const bool bitcode = file.size() > 4 && (!std::memcmp(file.data(), "\xde\xc0\x17\x0b", 4) || !std::memcmp(file.data(), "BC\xc0\xde", 4));
        std::vector<MetalLibraryFunction> functions;
        if (bitcode) {
            functions.emplace_back();
            functions[0].size = file.size();
            const auto module = air::parse_module(file);
            functions[0].type = module.find_named("air.vertex") ? 1 : module.find_named("air.fragment") ? 2 : 3;
        } else functions = read_metal_library(file);
        if (attributes) {
            for (size_t i = 0; i < functions.size(); ++i)
                for (const auto& a : air::stage_attributes(air::parse_module(std::span(file).subspan(size_t(functions[i].offset), size_t(functions[i].size)))))
                    std::printf("%zu\t%s\t%u\t%u\t%u\n", i, a.name.c_str(), a.index, unsigned(a.active), a.data_type);
            return 0;
        }
        if (metadata != SIZE_MAX) {
            auto module = air::parse_module(std::span(file).subspan(size_t(functions.at(metadata).offset),
                                                                    size_t(functions[metadata].size)));
            for (const auto& c : air::declared_constants(module))
                std::printf("constant %u type %u required %u %s\n", c.index, c.data_type, unsigned(c.required), c.name.c_str());
            if (constants) air::specialize(module, *constants);
            for (size_t j = 0; j < module.globals.size(); ++j) {
                const auto& g = module.globals[j];
                const auto& t = module.types.at(g.type);
                std::printf("global %zu %s kind %d bits %u", j, g.name.c_str(), int(t.kind), t.bits);
                if (const auto p = module.global_bytes.find(uint32_t(j)); p != module.global_bytes.end()) {
                    std::printf(" bytes");
                    for (size_t k = 0; k < std::min<size_t>(p->second.size(), 32); ++k)
                        std::printf(" %02x", unsigned(p->second[k]));
                    if (p->second.size() > 32) std::printf(" ...");
                }
                std::printf("\n");
            }
            const std::function<void(uint32_t, int)> print = [&](uint32_t id, int depth) {
                const auto& n = module.metadata.at(id);
                std::string pad(size_t(depth) * 2, ' ');
                if (n.kind == air::Metadata::String) { std::printf("%s\"%s\"\n", pad.c_str(), n.text.c_str()); return; }
                if (n.kind == air::Metadata::Value) {
                    const auto& t = module.types.at(n.type);
                    std::printf("%svalue %u type kind %d bits %u", pad.c_str(), n.value, int(t.kind), t.bits);
                    if (n.value < module.values.size() && module.values[n.value].kind == air::Constant::Integer)
                        std::printf(" = %llu", (unsigned long long)module.values[n.value].bits);
                    std::printf("\n");
                    return;
                }
                if (n.kind == air::Metadata::Empty) { std::printf("%s-\n", pad.c_str()); return; }
                std::printf("%snode %u%s\n", pad.c_str(), id, module.disabled.contains(id) ? " disabled" : "");
                if (depth < 16) for (auto item : n.items) {
                    if (item == air::kNone) std::printf("%s  null\n", pad.c_str());
                    else print(item, depth + 1);
                }
            };
            for (const auto& [name, items] : module.named) {
                if (name != "air.kernel" && name != "air.vertex" && name != "air.fragment" && name != "air.visible") continue;
                std::printf("!%s\n", name.c_str());
                for (auto id : items) print(id, 1);
            }
            for (const auto& f : module.functions) {
                if (f.declaration) {
                    const std::function<std::string(uint32_t)> shown = [&](uint32_t id) -> std::string {
                        if (id == air::kNone) return "?";
                        const auto& t = module.types.at(id);
                        switch (t.kind) {
                        case air::Type::Half: return "half";
                        case air::Type::Float: return "float";
                        case air::Type::Int: return "i" + std::to_string(t.bits);
                        case air::Type::Vector: return "<" + std::to_string(t.count) + " x " + shown(t.element) + ">";
                        case air::Type::Pointer: return shown(t.element) + " space " + std::to_string(t.bits) + "*";
                        case air::Type::Struct: return t.name.empty() ? "{...}" : t.name;
                        default: return "kind " + std::to_string(int(t.kind));
                        }
                    };
                    std::string text;
                    for (auto p : module.types.at(f.type).members) text += (text.empty() ? "" : ", ") + shown(p);
                    std::printf("declare %s %s(%s)\n", shown(module.types.at(f.type).element).c_str(), f.name.c_str(), text.c_str());
                    continue;
                }
                const auto& type = module.types.at(f.type);
                std::printf("define %s, %zu parameters:", f.name.c_str(), type.members.size());
                for (auto p : type.members) {
                    const auto& t = module.types.at(p);
                    std::printf(" [kind %d bits %u element %d]", int(t.kind), t.bits, t.element == air::kNone ? -1 : int(t.element));
                }
                std::printf("\n");
                // Its blocks: calls by name, branch and switch conditions and targets.
                static constexpr const char* ops[] = {"binary", "cast", "gep", "select", "extract", "insert", "shuffle", "compare",
                    "ret", "br", "switch", "phi", "alloca", "load", "store", "extractvalue", "insertvalue", "call", "neg", "freeze",
                    "atomicrmw", "cmpxchg", "fence", "unreachable"};
                for (size_t b = 0; b < f.blocks.size(); ++b) {
                    std::printf("  block %zu:", b);
                    for (const auto& i : f.blocks[b].code) {
                        std::printf(" %s", ops[size_t(i.op)]);
                        if (i.result != air::kNone) std::printf("#%u", i.result);
                        if (i.op == air::Op::Call && i.code < module.values.size() && module.values[i.code].bits < module.functions.size())
                            std::printf("(%s)", module.functions[size_t(module.values[i.code].bits)].name.c_str());
                        if (i.op == air::Op::Branch || i.op == air::Op::Switch || i.op == air::Op::Phi || i.op == air::Op::Load ||
                            i.op == air::Op::Compare || i.op == air::Op::Select || i.op == air::Op::Cast || i.op == air::Op::Binary ||
                            i.op == air::Op::Gep || i.op == air::Op::Store || i.op == air::Op::Call) {
                            std::printf("[");
                            for (auto a : i.args) std::printf(" %u", a);
                            if (i.op == air::Op::Branch || i.op == air::Op::Switch) { std::printf(" ->"); for (auto e : i.extra) std::printf(" %u", e); }
                            std::printf(" ]");
                        }
                    }
                    std::printf("\n");
                }
            }
            // A visible function: its arguments as SPI -[MTLFunction arguments] reflects them.
            if (const auto* visible = module.find_named("air.visible"); visible && !visible->empty()) {
                const std::function<std::string(const air::StitchingType&)> describe = [&](const air::StitchingType& t) {
                    static constexpr const char* kinds[] = {"value", "struct", "texture", "sampler", "pointer", "array"};
                    std::string s = std::string(kinds[t.kind]) + " data " + std::to_string(t.data_type);
                    if (!t.name.empty()) s += " " + t.name;
                    if (t.kind == air::StitchingType::Texture) s += " texture type " + std::to_string(t.texture_type);
                    for (const auto& f : t.fields) s += " {" + f.name + "@" + std::to_string(f.offset) + ": " + describe(*f.type) + "}";
                    if (t.kind == air::StitchingType::Array) s += " [" + std::to_string(t.count) + "]";
                    if (t.pointee) s += " -> " + describe(*t.pointee);
                    return s;
                };
                for (const auto& a : air::stitching_arguments(module)) std::printf("stitching argument %s: %s\n", a.name.c_str(), describe(a.type).c_str());
            }
            return 0;
        }
        std::mutex mutex;
        std::map<std::string, std::pair<size_t, size_t>> failures; // message: count, first index
        std::atomic<size_t> ordered_functions = 0, next = 0, passed = 0, failed_functions = 0, bytes = 0;
        std::atomic<long long> translate_us = 0, assemble_us = 0, slowest = 0;
        const auto work = [&] {
            for (size_t i; (i = next.fetch_add(step)) < functions.size();) {
                if (only != SIZE_MAX && i != only) continue;
                std::set<std::string> said; // by this function in an earlier round
                bool failed = false;
                for (size_t round = 0; round < std::max<size_t>(1, rounds); ++round) try {
                    const auto t0 = std::chrono::steady_clock::now();
                    auto module = air::parse_module(std::span(file).subspan(size_t(functions[i].offset), size_t(functions[i].size)));
                    if (rounds) {
                        const auto values = arbitrary_constants(module, round);
                        if (values.empty()) round = rounds; // none to choose
                        air::specialize(module, values);
                    } else if (constants) {
                        try { air::specialize(module, *constants); }
                        catch (const std::exception& e) { throw std::runtime_error(std::string("specialization: ") + e.what()); }
                    }
                    air::TranslateOptions options;
                    options.threadgroup = {8, 8, 1};
                    options.partial_groups = true;
                    options.threadgroup_memory = threadgroup_memory;
                    options.advanced_texture_ops = advanced;
                    // Without its vertex function, take the inputs of the fragment function itself.
                    std::vector<air::Varying> varyings;
                    if (functions[i].type == 2) varyings = air::fragment_inputs(module);
                    options.vertex_outputs = &varyings;
                    options.ordered_attachments = ordered;
                    const auto result = air::translate(module, options);
                    ordered_functions += result.ordered_slots != 0;
                    const auto t1 = std::chrono::steady_clock::now();
                    if (!dump.empty()) std::ofstream(std::filesystem::u8path(dump) / (std::to_string(i) + ".ll"), std::ios::binary) << result.text;
                    const auto dxil = assemble_dxil(result.text);
                    const auto t2 = std::chrono::steady_clock::now();
                    if (!dump.empty()) std::ofstream(std::filesystem::u8path(dump) / (std::to_string(i) + ".dxil"), std::ios::binary)
                        .write(reinterpret_cast<const char*>(dxil.data()), std::streamsize(dxil.size()));
                    const auto us = [](auto d) { return std::chrono::duration_cast<std::chrono::microseconds>(d).count(); };
                    translate_us += us(t1 - t0); assemble_us += us(t2 - t1); bytes += dxil.size();
                    if (!failed && round + 1 >= rounds) ++passed;
                    auto previous = slowest.load();
                    while (previous < us(t2 - t0) && !slowest.compare_exchange_weak(previous, us(t2 - t0))) {}
                } catch (const std::exception& e) {
                    if (rounds && dynamic_cast<const air::LinkError*>(&e)) {
                        // A location that these values put out of range, which Metal refuses as well.
                        if (!failed && round + 1 >= rounds) ++passed;
                        continue;
                    }
                    if (!failed) ++failed_functions;
                    failed = true;
                    std::string text = e.what();
                    if (only == SIZE_MAX && text.size() > 400) text.resize(400);
                    // Value names differ between functions with the same problem.
                    if (only == SIZE_MAX) for (size_t k = text.find("%v"); k != std::string::npos; k = text.find("%v", k + 2))
                        while (k + 2 < text.size() && std::isdigit(static_cast<unsigned char>(text[k + 2]))) text.erase(k + 2, 1);
                    if (!said.insert(text).second) continue;
                    std::lock_guard lock(mutex);
                    auto& row = failures.try_emplace(text, 0, i).first->second;
                    ++row.first;
                }
            }
        };
        const auto start = std::chrono::steady_clock::now();
        std::vector<std::thread> threads;
        for (unsigned i = 0; i < std::max(1u, std::thread::hardware_concurrency()); ++i) threads.emplace_back(work);
        for (auto& t : threads) t.join();
        std::vector<std::pair<std::pair<size_t, size_t>, std::string>> rows;
        const size_t failed = failed_functions;
        for (auto& [text, row] : failures) rows.push_back({row, text});
        std::sort(rows.rbegin(), rows.rend());
        for (const auto& [row, text] : rows) std::printf("%zu x, first %zu %s: %s\n", row.first, row.second, functions[row.second].name.c_str(), text.c_str());
        std::printf("%zu of %zu translated, %zu failed, %.1f s, %.1f MB DXIL, per function %.2f ms translate + %.2f ms assemble, slowest %.1f ms\n",
            passed.load(), passed.load() + failed, failed, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), bytes / 1e6,
            translate_us / 1000.0 / std::max<size_t>(1, passed), assemble_us / 1000.0 / std::max<size_t>(1, passed), slowest / 1000.0);
        if (ordered) std::printf("%zu with ordered views\n", ordered_functions.load());
        return failed ? 1 : 0;
    } catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 2; }
}
