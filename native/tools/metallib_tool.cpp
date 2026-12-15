// Translates every function of a .metallib to DXIL and reports what is not
// supported. Development check for the translator, see native/README.md.
//   metallib-tool FILE [--dump DIRECTORY INDEX] [--step N] [--time] [--constants VALUES]
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "air_constants.h"
#include "air_to_dxil.h"
#include "dxil_assembler.h"
#include "metallib.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>

using namespace ipa;
int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: metallib-tool FILE [--dump DIRECTORY INDEX] [--step N]\n"); return 2; }
    std::string dump;
    size_t only = SIZE_MAX, step = 1;
    // --constants FILE: function constant values (IPAMetalTranslation.constants
    // format) that specialize every function that declares constants.
    std::optional<std::vector<air::ConstantValue>> constants;
    // --metadata INDEX: print the entry point metadata of one function.
    size_t metadata = SIZE_MAX;
    std::array<uint32_t, 31> threadgroup_memory{};
    bool advanced = false;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--dump") && i + 2 < argc) { dump = argv[i + 1]; only = std::stoull(argv[i + 2]); i += 2; }
        else if (!std::strcmp(argv[i], "--step") && i + 1 < argc) step = std::stoull(argv[++i]);
        else if (!std::strcmp(argv[i], "--metadata") && i + 1 < argc) metadata = std::stoull(argv[++i]);
        else if (!std::strcmp(argv[i], "--advanced-texture-ops")) advanced = true; // a D3D12 adapter with SM 6.7 AdvancedTextureOps
        else if (!std::strcmp(argv[i], "--threadgroup-memory") && i + 1 < argc) {
            // INDEX=BYTES, as setThreadgroupMemoryLength:atIndex: would give.
            const std::string item = argv[++i];
            const auto eq = item.find('=');
            threadgroup_memory.at(std::stoul(item.substr(0, eq))) = uint32_t(std::stoul(item.substr(eq + 1)));
        }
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
        const auto functions = read_metal_library(file);
        if (metadata != SIZE_MAX) {
            const auto module = air::parse_module(std::span(file).subspan(size_t(functions.at(metadata).offset),
                                                                          size_t(functions[metadata].size)));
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
                std::printf("%snode %u\n", pad.c_str(), id);
                if (depth < 9) for (auto item : n.items) {
                    if (item == air::kNone) std::printf("%s  null\n", pad.c_str());
                    else print(item, depth + 1);
                }
            };
            for (const auto& [name, items] : module.named) {
                if (name != "air.kernel" && name != "air.vertex" && name != "air.fragment") continue;
                std::printf("!%s\n", name.c_str());
                for (auto id : items) print(id, 1);
            }
            for (const auto& f : module.functions) {
                if (f.declaration) { std::printf("declare %s\n", f.name.c_str()); continue; }
                const auto& type = module.types.at(f.type);
                std::printf("define %s, %zu parameters:", f.name.c_str(), type.members.size());
                for (auto p : type.members) {
                    const auto& t = module.types.at(p);
                    std::printf(" [kind %d bits %u element %d]", int(t.kind), t.bits, t.element == air::kNone ? -1 : int(t.element));
                }
                std::printf("\n");
            }
            return 0;
        }
        std::mutex mutex;
        std::map<std::string, std::pair<size_t, size_t>> failures; // message: count, first index
        std::atomic<size_t> next = 0, passed = 0, bytes = 0;
        std::atomic<long long> translate_us = 0, assemble_us = 0, slowest = 0;
        const auto work = [&] {
            for (size_t i; (i = next.fetch_add(step)) < functions.size();) {
                if (only != SIZE_MAX && i != only) continue;
                try {
                    const auto t0 = std::chrono::steady_clock::now();
                    auto module = air::parse_module(std::span(file).subspan(size_t(functions[i].offset), size_t(functions[i].size)));
                    if (constants) {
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
                    const auto result = air::translate(module, options);
                    const auto t1 = std::chrono::steady_clock::now();
                    if (!dump.empty()) std::ofstream(std::filesystem::u8path(dump) / (std::to_string(i) + ".ll"), std::ios::binary) << result.text;
                    const auto dxil = assemble_dxil(result.text);
                    const auto t2 = std::chrono::steady_clock::now();
                    if (!dump.empty()) std::ofstream(std::filesystem::u8path(dump) / (std::to_string(i) + ".dxil"), std::ios::binary)
                        .write(reinterpret_cast<const char*>(dxil.data()), std::streamsize(dxil.size()));
                    const auto us = [](auto d) { return std::chrono::duration_cast<std::chrono::microseconds>(d).count(); };
                    translate_us += us(t1 - t0); assemble_us += us(t2 - t1); bytes += dxil.size(); ++passed;
                    auto previous = slowest.load();
                    while (previous < us(t2 - t0) && !slowest.compare_exchange_weak(previous, us(t2 - t0))) {}
                } catch (const std::exception& e) {
                    std::string text = e.what();
                    if (only == SIZE_MAX && text.size() > 400) text.resize(400);
                    // Value names differ between functions with the same problem.
                    if (only == SIZE_MAX) for (size_t k = text.find("%v"); k != std::string::npos; k = text.find("%v", k + 2))
                        while (k + 2 < text.size() && std::isdigit(static_cast<unsigned char>(text[k + 2]))) text.erase(k + 2, 1);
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
        size_t failed = 0;
        for (auto& [text, row] : failures) { rows.push_back({row, text}); failed += row.first; }
        std::sort(rows.rbegin(), rows.rend());
        for (const auto& [row, text] : rows) std::printf("%zu x, first %zu %s: %s\n", row.first, row.second, functions[row.second].name.c_str(), text.c_str());
        std::printf("%zu of %zu translated, %zu failed, %.1f s, %.1f MB DXIL, per function %.2f ms translate + %.2f ms assemble, slowest %.1f ms\n",
            passed.load(), passed.load() + failed, failed, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), bytes / 1e6,
            translate_us / 1000.0 / std::max<size_t>(1, passed), assemble_us / 1000.0 / std::max<size_t>(1, passed), slowest / 1000.0);
        return failed ? 1 : 0;
    } catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); return 2; }
}
