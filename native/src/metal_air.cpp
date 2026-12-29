#include "metal_library.h"
#include "graphics_cache.h"
#include "air_to_dxil.h"
#include "air_constants.h"
#include "air_stitch.h"
#define BOOST_ALL_NO_LIB
#include <boost/json.hpp>
#include "d3d12_metal.h"
#include "dxil_assembler.h"
#include "guest_memory.h"
#include "metallib.h"
#include "kernel_files.h"
#include <bcrypt.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <map>
#include <set>
#include <unordered_map>

namespace ipa {
namespace fs = std::filesystem;
struct MetalLibrary {
    uint64_t address = 0, size = 0; // the file in guest memory
    MetalLibraryReader reader;
    int source_fd = -1;
    std::vector<MetalLibraryFunction> functions;
    std::unordered_map<std::string, uint32_t> names;
    std::vector<air::Module> stitched;
    // Only accessed under the Metal lock, at first vertex lookup.
    mutable std::unordered_map<uint32_t, air::Patch> patches;
    std::vector<uint8_t> stitch_identity;
};

namespace {
// Little-endian fields, used for cache files and cache keys.
struct Writer {
    std::vector<uint8_t> bytes;
    void add(const void* data, size_t size) {
        if (!size) return;
        const auto* p = static_cast<const uint8_t*>(data);
        bytes.insert(bytes.end(), p, p + size);
    }
    void word(uint32_t v) { add(&v, 4); }
    void text(std::string_view v) { word(uint32_t(v.size())); add(v.data(), v.size()); }
    void varyings(const std::vector<air::Varying>& list) {
        word(uint32_t(list.size()));
        for (const auto& v : list) { word(uint8_t(v.type)); word(v.components); text(v.name); }
    }
};
struct Reader {
    std::span<const uint8_t> bytes;
    std::span<const uint8_t> take(size_t size) {
        if (size > bytes.size()) throw std::runtime_error("truncated");
        const auto part = bytes.first(size);
        bytes = bytes.subspan(size);
        return part;
    }
    uint32_t word() { uint32_t v; std::memcpy(&v, take(4).data(), 4); return v; }
    std::string text() { const auto part = take(word()); return {part.begin(), part.end()}; }
};

std::array<uint8_t, 32> sha256(std::initializer_list<std::span<const uint8_t>> parts) {
    std::array<uint8_t, 32> digest{};
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    for (auto part : parts) {
        uint64_t size = part.size(); // length prefixes keep adjacent fields separate
        ok = ok && BCryptHashData(hash, reinterpret_cast<PUCHAR>(&size), sizeof size, 0) >= 0 &&
             (!size || BCryptHashData(hash, const_cast<PUCHAR>(part.data()), ULONG(size), 0) >= 0);
    }
    ok = ok && BCryptFinishHash(hash, digest.data(), ULONG(digest.size()), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (!ok) throw std::runtime_error("SHA-256 of a Metal function");
    return digest;
}
std::string hex(std::span<const uint8_t> bytes) {
    std::string text;
    for (auto b : bytes) { text += "0123456789abcdef"[b >> 4]; text += "0123456789abcdef"[b & 15]; }
    return text;
}

// The translator sources (a digest set by the build) and the DXC that validates and signs the result.
const std::vector<uint8_t>& translator_identity() {
    static const std::vector<uint8_t> identity = [] {
        Writer w;
        w.text(IPA_AIR_TRANSLATOR);
        const auto path = dxil_compiler();
        w.text(path.u8string().empty() ? "" : reinterpret_cast<const char*>(path.u8string().c_str()));
        const uint64_t stamp[] = {fs::file_size(path), uint64_t(fs::last_write_time(path).time_since_epoch().count())};
        w.add(stamp, sizeof stamp);
        return w.bytes;
    }();
    return identity;
}

struct Compiled {
    std::vector<MetalShaderBinding> bindings;
    std::vector<air::Varying> outputs;
    bool base_ids = false;
    unsigned max_total_threads = 0;
    unsigned shader_minor = 2;
    std::vector<uint8_t> point_geometry;
    bool point_coordinates = false;
    bool window_depth = false, viewport_flips = false, flat_inputs = false;
    unsigned clip_distances = 0;
    std::vector<uint8_t> dxil;
    std::vector<uint8_t> ordered_dxil; // the fragment function with TranslateOptions::ordered_attachments
    unsigned ordered_slots = 0;
    bool ordered_late = false;
    std::string unexecutable; // air::Translation::unexecutable
};
constexpr char kMagic[] = "IPAAIR13";
std::optional<Compiled> decode(std::span<const uint8_t> file) {
    try {
        Reader r{file};
        if (std::memcmp(r.take(8).data(), kMagic, 8)) return {};
        Compiled c;
        c.base_ids = r.word() != 0;
        c.max_total_threads = r.word();
        c.shader_minor = r.word();
        if (c.shader_minor != 2 && c.shader_minor != 6 && c.shader_minor != 7) return {};
        c.point_coordinates = r.word() != 0;
        c.window_depth = r.word() != 0;
        c.viewport_flips = r.word() != 0;
        c.flat_inputs = r.word() != 0;
        c.clip_distances = r.word();
        const auto geometry = r.take(r.word());
        c.point_geometry.assign(geometry.begin(), geometry.end());
        for (auto n = r.word(); n; --n) {
            MetalShaderBinding b{MetalShaderBinding::Kind(r.word()), 0};
            b.slot = r.word();
            b.writable = r.word() != 0;
            b.comparison = r.word() != 0;
            b.dimension = r.word();
            b.srgb_uav = r.word() != 0;
            b.integer_sampler = r.word();
            b.argument_buffer = int(r.word()) - 1;
            b.argument_offset = r.word();
            b.element = r.word() != 0;
            b.level = int(r.word()) - 1;
            b.configuration = r.text();
            b.offset_bias = b.kind == MetalShaderBinding::Buffer && b.argument_buffer < 0;
            c.bindings.push_back(std::move(b));
        }
        for (auto n = r.word(); n; --n) {
            air::Varying v;
            v.type = char(r.word());
            v.components = r.word();
            v.name = r.text();
            c.outputs.push_back(std::move(v));
        }
        const auto dxil = r.take(r.word());
        c.dxil.assign(dxil.begin(), dxil.end());
        c.ordered_slots = r.word();
        c.ordered_late = r.word() != 0;
        const auto ordered = r.take(r.word());
        c.ordered_dxil.assign(ordered.begin(), ordered.end());
        c.unexecutable = r.text();
        return c;
    } catch (const std::exception&) { return {}; } // a damaged entry is rebuilt
}
// A bounded working set of the previous launch's ordinary AIR cache
// entries. One read opens the index and all of its payloads. A cold miss
// still uses the per-digest file, including for shaders from other apps.
struct AirIndex {
    static constexpr size_t limit = 8 << 20;
    std::vector<uint8_t> file;
    std::unordered_map<std::string, std::span<const uint8_t>> entries;
    std::mutex mutex;
    Writer next;
    std::set<std::string> seen;
    bool changed = false;

    static fs::path path() { return graphics_cache::local() / L"air/index.bin"; }

    explicit AirIndex(const fs::path& source) {
        try {
            std::ifstream in(source, std::ios::binary | std::ios::ate);
            if (!in) return;
            const std::streamoff size = in.tellg();
            if (size < 32 || size > limit + 32) return;
            file.resize(size_t(size));
            if (!in.seekg(0).read(reinterpret_cast<char*>(file.data()), size)) return;
            Reader r{file};
            auto expected = r.take(32);
            if (!std::ranges::equal(expected, sha256({r.bytes}))) return;
            while (!r.bytes.empty() && entries.size() < 512) {
                auto key = r.take(64);
                entries.emplace(std::string(key.begin(), key.end()), r.take(r.word()));
            }
        } catch (...) { entries.clear(); }
    }

    void remember(const std::string& key, std::span<const uint8_t> bytes, bool hit) noexcept {
        try {
            std::lock_guard lock(mutex);
            if (seen.size() >= 512 || bytes.size() + 68 + next.bytes.size() > limit ||
                !seen.insert(key).second) return;
            // Reserve a complete record before changing the output bytes.
            const auto length = next.bytes.size() + 68 + bytes.size();
            if (length > next.bytes.capacity()) next.bytes.reserve(std::min(limit, 2 * length));
            next.add(key.data(), key.size());
            next.word(uint32_t(bytes.size()));
            next.add(bytes.data(), bytes.size());
            changed |= !hit;
        } catch (...) {} // optional cache
    }

    static const AirIndex& common() {
        static const AirIndex index(graphics_cache::common() / L"air/index.bin");
        return index;
    }

    std::optional<Compiled> find(const std::string& key) {
        // Public hits don't consume the application's recording budget.
        if (!graphics_cache::preparing) {
            const auto& shared = common().entries;
            if (auto it = shared.find(key); it != shared.end()) {
                if (auto c = decode(it->second)) return c;
            }
        }
        if (auto it = entries.find(key); it != entries.end()) {
            if (auto c = decode(it->second)) {
                remember(key, it->second, true);
                return c;
            }
        }
        std::ifstream in(shader_cache_directory() / L"air" / key.substr(0, 2) / (key + ".bin"), std::ios::binary);
        if (!in) return {};
        const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(in), {}};
        auto c = decode(bytes);
        if (c) remember(key, bytes, false);
        return c;
    }
};

AirIndex& air_index() {
    static AirIndex index(AirIndex::path());
    return index;
}

Writer encode(const Compiled& c) {
    Writer w;
    w.add(kMagic, 8);
    w.word(c.base_ids);
    w.word(c.max_total_threads);
    w.word(c.shader_minor);
    w.word(c.point_coordinates);
    w.word(c.window_depth);
    w.word(c.viewport_flips);
    w.word(c.flat_inputs);
    w.word(c.clip_distances);
    w.word(uint32_t(c.point_geometry.size()));
    w.add(c.point_geometry.data(), c.point_geometry.size());
    w.word(uint32_t(c.bindings.size()));
    for (const auto& b : c.bindings) { w.word(b.kind); w.word(b.slot); w.word(b.writable); w.word(b.comparison); w.word(b.dimension); w.word(b.srgb_uav); w.word(b.integer_sampler); w.word(uint32_t(b.argument_buffer + 1)); w.word(b.argument_offset); w.word(b.element); w.word(uint32_t(b.level + 1)); w.text(b.configuration); }
    w.varyings(c.outputs);
    w.word(uint32_t(c.dxil.size()));
    w.add(c.dxil.data(), c.dxil.size());
    w.word(c.ordered_slots);
    w.word(c.ordered_late);
    w.word(uint32_t(c.ordered_dxil.size()));
    w.add(c.ordered_dxil.data(), c.ordered_dxil.size());
    w.text(c.unexecutable);
    return w;
}

bool store(const fs::path& path, const Writer& w) { // best effort
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    auto partial = path;
    partial += L"." + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    std::ofstream out(partial, std::ios::binary);
    out.write(reinterpret_cast<const char*>(w.bytes.data()), std::streamsize(w.bytes.size()));
    const bool written = bool(out.flush());
    out.close();
    if (written && out && MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    fs::remove(partial, ec);
    return false;
}

Compiled compile(air::Module module, const air::TranslateOptions& options,
                 const std::optional<std::vector<air::ConstantValue>>& constants = std::nullopt) {
    if (constants) air::specialize(module, *constants);
    auto plain = options;
    plain.ordered_attachments = false;
    auto translation = air::translate(module, plain);
    Compiled c;
    if (options.ordered_attachments && std::any_of(translation.resources.begin(), translation.resources.end(),
                                                   [](const air::Resource& r) { return r.kind == air::Resource::Attachment; })) {
        // The pipeline decides which of the two it draws with (new_pipeline).
        const auto ordered = air::translate(module, options);
        if (ordered.ordered_slots) {
            c.ordered_dxil = assemble_dxil(ordered.text);
            c.ordered_slots = ordered.ordered_slots;
            c.ordered_late = ordered.ordered_late;
        }
    }
    for (const auto& resource : translation.resources) {
        constexpr MetalShaderBinding::Kind kinds[] = {MetalShaderBinding::Buffer, MetalShaderBinding::Texture,
                                                      MetalShaderBinding::Sampler, MetalShaderBinding::Attachment,
                                                      MetalShaderBinding::ConstantSampler};
        MetalShaderBinding b{kinds[resource.kind], resource.slot};
        b.writable = resource.writable;
        b.comparison = resource.comparison;
        b.dimension = resource.dimension;
        b.srgb_uav = resource.srgb_uav;
        b.integer_sampler = resource.integer_sampler;
        b.argument_buffer = resource.argument_buffer;
        b.argument_offset = resource.argument_offset;
        b.element = resource.element;
        b.level = resource.level;
        b.configuration = resource.configuration;
        b.offset_bias = b.kind == MetalShaderBinding::Buffer && b.argument_buffer < 0;
        c.bindings.push_back(std::move(b));
    }
    c.outputs = std::move(translation.outputs);
    c.base_ids = translation.base_ids;
    c.max_total_threads = translation.max_total_threads;
    c.shader_minor = translation.shader_minor;
    c.point_coordinates = translation.point_coordinates;
    c.window_depth = translation.window_depth;
    c.viewport_flips = translation.viewport_flips;
    c.flat_inputs = translation.flat_inputs;
    c.clip_distances = translation.clip_distances;
    if (!translation.point_geometry.empty()) c.point_geometry = assemble_dxil(translation.point_geometry);
    c.dxil = assemble_dxil(translation.text);
    c.unexecutable = std::move(translation.unexecutable);
    return c;
}
} // namespace

void prepare_air_index() {
    if (!graphics_cache::preparing) (void)AirIndex::common();
    (void)air_index();
}

void save_air_index() {
    try {
        auto& index = air_index();
        std::lock_guard lock(index.mutex);
        if (!index.changed) {
            if (!index.entries.empty()) graphics_cache::air_ok = true;
            return;
        }
        auto hash = sha256({index.next.bytes});
        Writer w;
        w.add(hash.data(), hash.size());
        w.add(index.next.bytes.data(), index.next.bytes.size());
        if (!store(index.path(), w)) return;
        graphics_cache::air_ok = true;
        index.changed = false;
    } catch (...) {}
}

static uint64_t register_library(MetalGraphics& gpu, std::shared_ptr<MetalLibrary> library,
                                 const MetalLibraryReader& source) {
    try { library->functions = read_metal_library(library->size, source); }
    catch (const std::runtime_error& e) {
        std::fprintf(stderr, "[Metal] %s\n", e.what());
        return 0; // MTLLibraryErrorInvalidFile
    }
    for (uint32_t i = 0; i < library->functions.size(); ++i) library->names.try_emplace(library->functions[i].name, i);
    return gpu.new_library(std::move(library));
}

uint64_t open_metal_library(MetalGraphics& gpu, GuestMemory& mem, uint64_t address, uint64_t size) {
    if (!size || !mem.check(address, size, kProtRead)) throw std::invalid_argument("Metal library bytes");
    auto library = std::make_shared<MetalLibrary>();
    library->address = address;
    library->size = size;
    return register_library(gpu, library, [&](uint64_t offset, std::span<uint8_t> out) {
        return mem.read(address + offset, out.data(), out.size());
    });
}

uint64_t open_metal_library_file(MetalGraphics& gpu, KernelFiles& files, int fd) {
    auto library = std::make_shared<MetalLibrary>();
    library->source_fd = fd;
    library->reader = files.file_reader(fd, library->size);
    if (!library->reader) return 0;
    return register_library(gpu, library, library->reader);
}

uint64_t stitch_metal_library(MetalGraphics& gpu, GuestMemory& mem, uint64_t address, uint64_t size) {
    namespace json = boost::json;
    if (!size || size > 16 * 1024 * 1024 || !mem.check(address, size, kProtRead))
        throw std::invalid_argument("Metal stitching graph bytes");
    const std::string encoded(reinterpret_cast<const char*>(mem.ptr(address)), size_t(size));
    const auto descriptor = json::parse(encoded).as_array();
    auto library = std::make_shared<MetalLibrary>();
    Writer identity;
    identity.text(encoded);
    for (const auto& graphValue : descriptor) {
        const auto& graph = graphValue.as_object();
        const std::string name(graph.at("name").as_string());
        if (name.empty() || library->names.contains(name)) throw std::invalid_argument("Metal stitching duplicate or empty name");
        std::vector<air::Module> modules;
        std::vector<air::StitchNode> nodes;
        std::map<std::pair<uint64_t, uint64_t>, uint32_t> imported;
        for (const auto& value : graph.at("nodes").as_array()) {
            const auto& n = value.as_object();
            const auto number = [](const json::value& v) { return json::value_to<uint64_t>(v); };
            const auto sourceId = number(n.at("library")), index = number(n.at("function"));
            const auto key = std::make_pair(sourceId, index);
            if (!imported.contains(key)) {
                const auto source = gpu.library(sourceId);
                const auto& f = source->functions.at(size_t(index));
                MetalLibraryReader reader = source->reader;
                if (!reader) reader = [&](uint64_t offset, std::span<uint8_t> out) {
                    return mem.read(source->address + offset, out.data(), out.size());
                };
                std::vector<uint8_t> bytes(size_t(metal_function_size(f, reader)));
                if (!reader(f.offset, bytes)) throw std::invalid_argument("Metal stitching unreadable function");
                identity.word(uint32_t(bytes.size())); identity.add(bytes.data(), bytes.size());
                imported[key] = uint32_t(modules.size());
                modules.push_back(air::parse_module(bytes));
            }
            air::StitchNode node;
            node.module = imported.at(key);
            node.function = std::string(n.at("name").as_string());
            node.early_return = n.at("early").as_bool();
            for (const auto& dep : n.at("dependencies").as_array()) node.dependencies.push_back(uint32_t(number(dep)));
            for (const auto& argument : n.at("arguments").as_array()) {
                const auto& a = argument.as_object();
                air::StitchInput input;
                const auto kind = number(a.at("kind"));
                if (kind > air::StitchInput::Sampler) throw std::invalid_argument("Metal stitching input kind");
                input.kind = air::StitchInput::Kind(kind);
                input.index = uint32_t(number(a.at("index")));
                input.offset = number(a.at("offset")); input.dereference = a.at("dereference").as_bool();
                node.arguments.push_back(input);
            }
            nodes.push_back(std::move(node));
        }
        library->stitched.push_back(air::stitch_kernel(name, modules, nodes));
        library->names[name] = uint32_t(library->functions.size());
        MetalLibraryFunction function; function.name = name; function.type = 3;
        library->functions.push_back(std::move(function));
    }
    if (library->functions.empty()) throw std::invalid_argument("Metal stitching empty library");
    library->stitch_identity = std::move(identity.bytes);
    return gpu.new_library(std::move(library));
}

uint64_t metal_function_name(MetalGraphics& gpu, GuestMemory& mem, uint64_t library, uint64_t index, uint64_t buffer) {
    const auto object = gpu.library(library);
    if (index >= object->functions.size()) return 0;
    const auto& name = object->functions[size_t(index)].name;
    if (buffer && !mem.write(buffer, name.data(), name.size())) throw std::invalid_argument("Metal function name buffer");
    return name.size();
}

// The bitcode of one function; for a stitched library, the bytes that identify
// its graph. `from_file` owns the bytes of a library opened from a file.
static std::span<const uint8_t> function_bitcode(const MetalLibrary& library, const MetalLibraryFunction& function, GuestMemory& mem,
                                                 std::vector<uint8_t>& from_file) {
    if (!library.stitched.empty()) return library.stitch_identity;
    if (library.reader) {
        from_file.resize(size_t(metal_function_size(function, library.reader)));
        if (!library.reader(function.offset, from_file)) throw std::runtime_error("Metal library function read failed");
        return from_file;
    }
    const auto size = metal_function_size(function, [&](uint64_t offset, std::span<uint8_t> out) {
        return mem.read(library.address + offset, out.data(), out.size());
    });
    if (!mem.check(library.address + function.offset, size, kProtRead)) throw std::invalid_argument("Metal library is no longer mapped");
    return {mem.ptr(library.address + function.offset), size_t(size)};
}

uint64_t find_metal_function(MetalGraphics& gpu, GuestMemory& mem, uint64_t library, uint64_t name, uint64_t patch) {
    const auto text = mem.cstring(name);
    if (!text) throw std::invalid_argument("Metal function name");
    const auto object = gpu.library(library);
    const auto it = object->names.find(*text);
    if (it == object->names.end()) return 0;
    const auto& function = object->functions[it->second];
    if (function.type == 1 && patch) {
        auto known = object->patches.find(it->second);
        if (known == object->patches.end()) {
            std::vector<uint8_t> file;
            const auto bytes = function_bitcode(*object, function, mem, file);
            const auto info = air::vertex_patch(air::parse_module(bytes, true));
            known = object->patches.emplace(it->second, info).first;
        }
        const std::array<uint32_t, 2> words{known->second.type, known->second.points};
        if (!mem.store(patch, words)) throw std::invalid_argument("Metal vertex patch result");
    }
    return uint64_t(function.type) << 32 | (it->second + 1);
}

// MTLFunction newArgumentEncoderWithBufferIndex: the structure of one argument
// buffer, as the function's metadata lays it out. 0 when the buffer index is
// not an argument buffer of the function.
uint64_t metal_argument_layout(MetalGraphics& gpu, GuestMemory& mem, uint64_t address) {
    auto query = mem.load<IPAMetalArgumentQuery>(address);
    if (!query) throw std::invalid_argument("Metal argument layout query");
    const auto library = gpu.library(query->library);
    const auto& function = library->functions.at(size_t(query->index));
    std::vector<uint8_t> from_file;
    std::optional<air::ArgumentLayout> layout;
    if (!library->stitched.empty()) layout = air::argument_buffer_layout(library->stitched.at(size_t(query->index)), query->buffer_index);
    else layout = air::argument_buffer_layout(air::parse_module(function_bitcode(*library, function, mem, from_file)), query->buffer_index);
    if (!layout) return 0;
    if (layout->length > UINT32_MAX || layout->alignment > UINT32_MAX) throw std::invalid_argument("Metal argument buffer size");
    query->length = uint32_t(layout->length);
    query->alignment = uint32_t(layout->alignment);
    query->count = uint32_t(layout->members.size());
    for (size_t i = 0; i < layout->members.size() && i < query->capacity; ++i) {
        const auto& m = layout->members[i];
        if (m.offset > UINT32_MAX || m.size > UINT32_MAX) throw std::invalid_argument("Metal argument buffer member");
        const IPAMetalArgumentMember member{m.id, uint32_t(m.kind), uint32_t(m.offset), m.count, uint32_t(m.size)};
        if (!mem.store(query->members + i * sizeof member, member)) throw std::invalid_argument("Metal argument layout members");
    }
    if (!mem.store(address, *query)) throw std::invalid_argument("Metal argument layout result");
    return 1;
}

static boost::json::object argument_json(const air::DeclaredArgument& a);

// air.struct_type_info as JSON: name, type, offset, size of one element,
// count (0: no array), members (a structure); in an argument buffer the id,
// and argument (a pointer, texture or sampler).
static boost::json::array struct_json(const std::vector<air::StructMember>& members) {
    boost::json::array out;
    for (const auto& s : members) {
        boost::json::object m{{"name", s.name}, {"type", s.type_name}, {"offset", s.offset}, {"size", s.size}, {"count", s.count}};
        if (s.structure) m["members"] = struct_json(s.members);
        if (s.indirect) m["id"] = s.id;
        if (!s.argument.empty()) m["argument"] = argument_json(s.argument.front());
        out.push_back(std::move(m));
    }
    return out;
}
static boost::json::object argument_json(const air::DeclaredArgument& a) {
    boost::json::object item{{"name", a.name}, {"type", a.kind}, {"index", a.index}, {"access", a.access},
                             {"active", a.active}, {"count", a.count}};
    if (a.kind == "texture") {
        // texture2d<float, sample>, depth2d<float, sample>, array<texture2d<half, read>, 4>
        std::string_view name = a.type_name;
        if (name.starts_with("array<") && name.rfind(',') != std::string_view::npos) name = name.substr(6, name.rfind(',') - 6);
        const auto open = name.find('<');
        const bool depth = name.starts_with("depth");
        const auto prefix = depth ? 5 : name.starts_with("texture") ? 7 : std::string_view::npos;
        if (prefix != std::string_view::npos && open != std::string_view::npos && open > prefix) {
            item["texture"] = std::string(name.substr(prefix, open - prefix));
            const auto end = name.find_first_of(",>", open);
            if (end != std::string_view::npos) item["data"] = std::string(name.substr(open + 1, end - open - 1));
        }
        item["depth"] = depth;
    }
    if (a.kind == "buffer" || a.kind == "threadgroup") {
        item["size"] = a.size;
        item["alignment"] = a.alignment;
    }
    if (a.kind == "buffer") {
        item["constant"] = a.constant;
        item["type_name"] = a.type_name;
        if (a.indirect) item["indirect"] = true;
        if (a.structure) item["members"] = struct_json(a.members);
    }
    return item;
}

// MTLPipelineOptionArgumentInfo: the function's declared resources, in the
// form compile_metal_library gives a function compiled from source.
uint64_t metal_function_arguments(MetalGraphics& gpu, GuestMemory& mem, uint64_t address) {
    auto request = mem.load<IPAMetalArgumentsRequest>(address);
    if (!request) throw std::invalid_argument("Metal function arguments request");
    const auto library = gpu.library(request->library);
    const auto& function = library->functions.at(size_t(request->index));
    std::vector<uint8_t> from_file;
    const auto declared = library->stitched.empty()
        ? air::declared_arguments(air::parse_module(function_bitcode(*library, function, mem, from_file)))
        : air::declared_arguments(library->stitched.at(size_t(request->index)));
    boost::json::array out;
    for (const auto& a : declared) out.push_back(argument_json(a));
    const auto text = boost::json::serialize(out);
    if (text.size() <= request->result_capacity && !mem.write(request->result, text.data(), text.size()))
        throw std::invalid_argument("Metal function arguments result");
    return text.size();
}

// A visible function's !air.stitching_info arguments as JSON: name and type,
// a type being {kind: value|struct|texture|sampler|pointer|array, data: MTLDataType, size, alignment,
// name (struct: type name; texture: access), texture: MTLTextureType, depth,
// fields: [{name, offset, type}], pointee (array: element), count}.
static boost::json::object stitching_type_json(const air::StitchingType& t) {
    static constexpr const char* kinds[] = {"value", "struct", "texture", "sampler", "pointer", "array"};
    boost::json::object out{{"kind", kinds[t.kind]}, {"data", t.data_type}, {"size", t.size}, {"alignment", t.alignment}};
    if (!t.name.empty()) out["name"] = t.name;
    if (t.kind == air::StitchingType::Texture) { out["texture"] = t.texture_type; out["depth"] = t.depth; }
    if (t.kind == air::StitchingType::Struct) {
        boost::json::array fields;
        for (const auto& f : t.fields)
            fields.push_back(boost::json::object{{"name", f.name}, {"offset", f.offset}, {"type", stitching_type_json(*f.type)}});
        out["fields"] = std::move(fields);
    }
    if (t.pointee) out["pointee"] = stitching_type_json(*t.pointee);
    if (t.kind == air::StitchingType::Array) out["count"] = t.count;
    return out;
}
uint64_t metal_function_stitching_arguments(MetalGraphics& gpu, GuestMemory& mem, uint64_t address) {
    auto request = mem.load<IPAMetalArgumentsRequest>(address);
    if (!request) throw std::invalid_argument("Metal function stitching arguments request");
    const auto library = gpu.library(request->library);
    if (!library->stitched.empty()) throw std::invalid_argument("Metal stitching arguments of a stitched function");
    const auto& function = library->functions.at(size_t(request->index));
    std::vector<uint8_t> from_file;
    boost::json::array out;
    for (const auto& a : air::stitching_arguments(air::parse_module(function_bitcode(*library, function, mem, from_file))))
        out.push_back(boost::json::object{{"name", a.name}, {"type", stitching_type_json(a.type)}});
    const auto text = boost::json::serialize(out);
    if (text.size() <= request->result_capacity && !mem.write(request->result, text.data(), text.size()))
        throw std::invalid_argument("Metal function stitching arguments result");
    return text.size();
}

// The function's !air.function_constants as JSON: name, index, MTLDataType, required.
uint64_t metal_function_constants(MetalGraphics& gpu, GuestMemory& mem, uint64_t address) {
    auto request = mem.load<IPAMetalArgumentsRequest>(address);
    if (!request) throw std::invalid_argument("Metal function constants request");
    const auto library = gpu.library(request->library);
    const auto& function = library->functions.at(size_t(request->index));
    std::vector<uint8_t> from_file;
    const auto declared = library->stitched.empty()
        ? air::declared_constants(air::parse_module(function_bitcode(*library, function, mem, from_file)))
        : air::declared_constants(library->stitched.at(size_t(request->index)));
    boost::json::array out;
    for (const auto& c : declared)
        out.push_back(boost::json::object{{"name", c.name}, {"index", c.index}, {"type", c.data_type}, {"required", c.required}});
    const auto text = boost::json::serialize(out);
    if (text.size() <= request->result_capacity && !mem.write(request->result, text.data(), text.size()))
        throw std::invalid_argument("Metal function constants result");
    return text.size();
}

// The function's [[stage_in]] attributes as JSON: name, index, MTLDataType, active.
uint64_t metal_stage_attributes(MetalGraphics& gpu, GuestMemory& mem, uint64_t address) {
    auto request = mem.load<IPAMetalArgumentsRequest>(address);
    if (!request) throw std::invalid_argument("Metal stage attributes request");
    const auto library = gpu.library(request->library);
    if (!library->stitched.empty()) throw std::invalid_argument("Metal stage attributes of a stitched function");
    std::vector<uint8_t> from_file, constants(request->constants_size);
    if (!mem.read(request->constants, constants.data(), constants.size())) throw std::invalid_argument("Metal stage attributes constants");
    auto module = air::parse_module(function_bitcode(*library, library->functions.at(size_t(request->index)), mem, from_file));
    if (!constants.empty()) air::specialize(module, air::read_constant_values(constants));
    boost::json::array out;
    for (const auto& a : air::stage_attributes(module))
        out.push_back(boost::json::object{{"name", a.name}, {"index", a.index}, {"type", a.data_type}, {"active", a.active},
                                           {"patch", a.patch}, {"control", a.control}});
    const auto text = boost::json::serialize(out);
    if (text.size() <= request->result_capacity && !mem.write(request->result, text.data(), text.size()))
        throw std::invalid_argument("Metal stage attributes result");
    return text.size();
}

// The MTLDataType of the function's result (air::declared_return_type).
uint64_t metal_function_return_type(MetalGraphics& gpu, GuestMemory& mem, uint64_t handle, uint64_t index) {
    const auto library = gpu.library(handle);
    if (index >= (library->stitched.empty() ? library->functions.size() : library->stitched.size()))
        throw std::invalid_argument("Metal function index");
    if (!library->stitched.empty()) return air::declared_return_type(library->stitched.at(size_t(index)));
    std::vector<uint8_t> from_file;
    return air::declared_return_type(air::parse_module(function_bitcode(*library, library->functions.at(size_t(index)), mem, from_file)));
}

uint64_t metal_compute_width(MetalGraphics& gpu, GuestMemory& mem, uint64_t handle, uint64_t index) {
    const auto width = gpu.compute_width(), narrow = gpu.narrow_wave_size();
    if (!narrow) return width;
    if (!handle) return narrow; // compiled from source, see compile_metal_library
    const auto library = gpu.library(handle);
    if (!library->stitched.empty()) return air::reads_lanes(library->stitched.at(size_t(index))) ? narrow : width;
    if (index >= library->functions.size()) throw std::invalid_argument("Metal function index");
    std::vector<uint8_t> from_file;
    const auto module = air::parse_module(function_bitcode(*library, library->functions.at(size_t(index)), mem, from_file));
    return air::reads_lanes(module) ? narrow : width;
}

uint64_t translate_metal_function(MetalGraphics& gpu, GuestMemory& mem, uint64_t address, std::unique_lock<std::mutex>& metal_lock) {
    auto request = mem.load<IPAMetalTranslation>(address);
    if (!request) throw std::invalid_argument("Metal translation request");
    const auto library = gpu.library(request->library);
    const auto& function = library->functions.at(size_t(request->index));
    if (function.type < 1 || function.type > 3)
        throw std::invalid_argument("Metal function is not a standalone vertex, fragment or compute stage");
    air::TranslateOptions options;
    options.advanced_texture_ops = gpu.advanced_texture_ops();
    if (request->fetched_count > (function.type == 1 ? 31u : 0u)) throw std::invalid_argument("Metal fetched vertex attributes");
    for (uint64_t i = 0; i < request->fetched_count; ++i) {
        const auto a = mem.load<IPAMetalFetchedAttribute>(request->fetched + i * sizeof(IPAMetalFetchedAttribute));
        if (!a || a->location >= 31 || a->slot >= 31) throw std::invalid_argument("Metal fetched vertex attribute");
        options.fetched.push_back({a->location, a->format, a->slot, a->offset, a->stride, a->step, a->rate});
    }
    std::optional<IPAMetalTessellation> tess;
    if (function.type == 1 && request->vertex) {
        tess = mem.load<IPAMetalTessellation>(request->vertex);
        if (!tess || !tess->type || tess->type > 2 || tess->index_type > 2 || tess->scale_enabled > 1 || tess->format)
            throw std::invalid_argument("Metal AIR tessellation domain, indices, scale or factor format");
        options.patch = {tess->type, tess->points};
        options.control_index = tess->index_type;
    }
    const auto vertex = function.type == 2 && request->vertex ? gpu.vertex_interface(request->vertex) : MetalVertexInterface{};
    static const std::vector<air::Varying> none;
    if (function.type == 2) {
        if (request->vertex && !vertex.outputs) throw std::invalid_argument("Metal pipeline with one function from source and one precompiled");
        options.vertex_outputs = vertex.outputs ? vertex.outputs.get() : &none;
        options.samples = std::max(1u, request->samples);
        options.ordered_attachments = options.samples == 1 && gpu.ordered_attachments();
    }
    if (function.type == 3) {
        options.threadgroup = {request->threadgroup[0], request->threadgroup[1], request->threadgroup[2]};
        options.partial_groups = request->partial != 0;
        options.compute_width = gpu.available_compute_width();
        options.wave_size = gpu.required_wave_size();
        options.narrow_wave_size = gpu.narrow_wave_size();
        for (size_t i = 0; i < options.threadgroup_memory.size(); ++i)
            options.threadgroup_memory[i] = request->threadgroup_memory[i];
        options.pixel_samplers = request->pixel_samplers & 0xffff;
        if (request->pixel_samplers >> 16) throw std::invalid_argument("Metal sampler index");
    } else if (std::any_of(std::begin(request->threadgroup_memory), std::end(request->threadgroup_memory), [](uint32_t n) { return n; })) {
        throw std::invalid_argument("threadgroup memory lengths for a function that is not a kernel");
    } else if (request->pixel_samplers) {
        throw std::invalid_argument("unnormalized-coordinate samplers for a function that is not a kernel");
    }
    std::vector<uint8_t> from_file;
    const std::span<const uint8_t> bitcode = function_bitcode(*library, function, mem, from_file);
    // The function's MTLFunctionConstantValues, serialized by the shim.
    std::vector<uint8_t> constant_bytes(size_t(std::min<uint64_t>(request->constants_length, 1 << 20)));
    if (request->constants_length > constant_bytes.size() ||
        (!constant_bytes.empty() && !mem.read(request->constants, constant_bytes.data(), constant_bytes.size())))
        throw std::invalid_argument("Metal function constant values");
    std::optional<std::vector<air::ConstantValue>> constants;
    if (!constant_bytes.empty()) constants = air::read_constant_values(constant_bytes);

    // Nothing below touches MetalGraphics state until the function is added.
    metal_lock.unlock();
    std::optional<Compiled> compiled;
    std::string digest, link_error;
    uint32_t hull = 0, domain = 0;
    try {
        Writer key;
        key.word(uint32_t(request->index));
        for (auto n : options.threadgroup) key.word(n);
        key.word(options.partial_groups);
        key.word(options.wave_size);
        key.word(options.compute_width);
        key.word(options.narrow_wave_size);
        key.word(options.advanced_texture_ops);
        if (options.samples > 1) key.word(options.samples);
        if (options.ordered_attachments) key.word(0x10000); // no sample count
        for (auto n : options.threadgroup_memory) key.word(n);
        if (options.pixel_samplers) key.word(options.pixel_samplers);
        if (tess) {
            key.word(0x50415443);
            key.word(tess->type);
            key.word(tess->points);
            key.word(tess->index_type);
        }
        for (const auto& a : options.fetched) for (auto n : {a.location, a.format, a.slot, a.offset, a.stride, a.step, a.rate}) key.word(n);
        if (options.vertex_outputs) key.varyings(*options.vertex_outputs);
        digest = hex(sha256({bitcode, key.bytes, constant_bytes, translator_identity()}));
        compiled = air_index().find(digest);
        static const bool trace = std::getenv("IPA_TRACE_AIR") != nullptr;
        if (trace) {
            std::fprintf(stderr, "[air] function=%.160s index=%u group=%u,%u,%u cache=%s key=%.16s constants=%zu fd=%d\n",
                         function.name.c_str(), uint32_t(request->index), options.threadgroup[0], options.threadgroup[1],
                         options.threadgroup[2], compiled ? "hit" : "miss", digest.c_str(), constants ? constants->size() : 0, library->source_fd);
        }
        if (!compiled) {
            compiled = compile(library->stitched.empty() ? air::parse_module(bitcode) : library->stitched.at(size_t(request->index)),
                               options, constants);
            auto encoded = encode(*compiled);
            air_index().remember(digest, encoded.bytes, false);
            store(shader_cache_directory() / L"air" / digest.substr(0, 2) / (digest + ".bin"), encoded);
        }
        if (tess) {
            auto [vs, hs] = compile_patch_stages(*tess);
            if (vs.size() + hs.size() > UINT32_MAX || compiled->dxil.empty() || !compiled->bindings.empty())
                throw std::runtime_error("invalid AIR patch stages or unsupported domain resources");
            // The domain cache is independent of partition, winding and
            // factor layout. The PSO identity covers all three programs.
            digest = hex(sha256({vs, hs, compiled->dxil}));
            hull = uint32_t(vs.size());
            domain = hull + uint32_t(hs.size());
            vs.reserve(domain + compiled->dxil.size());
            vs.insert(vs.end(), hs.begin(), hs.end());
            vs.insert(vs.end(), compiled->dxil.begin(), compiled->dxil.end());
            compiled->dxil = std::move(vs);
        }
        if (trace) std::fprintf(stderr, "[air-result] key=%.16s dxil=%zu bindings=%zu executable=%d\n",
                                digest.c_str(), compiled->dxil.size(), compiled->bindings.size(),
                                int(compiled->unexecutable.empty()));
    } catch (const air::LinkError& e) {
        link_error = e.what();
        static const bool trace = std::getenv("IPA_TRACE_AIR") != nullptr;
        if (trace) std::fprintf(stderr, "[air-error] function=%.160s %s\n", function.name.c_str(), link_error.c_str());
    } catch (const std::exception& e) {
        // IPA_DUMP_AIR=folder: keeps the bitcode of a function that does not
        // translate (of a stitched library, the bytes that identify it).
        if (const char* folder = std::getenv("IPA_DUMP_AIR")) {
            std::ofstream out(fs::path(folder) / (digest.substr(0, 16) + ".air"), std::ios::binary);
            out.write(reinterpret_cast<const char*>(bitcode.data()), std::streamsize(bitcode.size()));
        }
        metal_lock.lock();
        throw std::runtime_error("precompiled function " + function.name + ": " + e.what());
    }
    metal_lock.lock();
    if (!compiled) {
        if (request->error_capacity) {
            link_error.resize(std::min<size_t>(link_error.size(), request->error_capacity - 1));
            if (!mem.write(request->error, link_error.c_str(), link_error.size() + 1)) throw std::invalid_argument("Metal link error buffer");
        }
        return 0;
    }
    request->max_total_threads = compiled->max_total_threads;
    request->point_size = !compiled->point_geometry.empty();
    MetalVertexInterface linkage;
    linkage.point_geometry = std::move(compiled->point_geometry);
    linkage.point_coordinates = compiled->point_coordinates;
    if (function.type == 2) {
        linkage.window_depth = compiled->window_depth;
        linkage.flat_inputs = compiled->flat_inputs;
        linkage.ordered_dxil = std::move(compiled->ordered_dxil);
        linkage.ordered_slots = compiled->ordered_slots;
        linkage.ordered_late = compiled->ordered_late;
    }
    if (function.type == 1) {
        Writer w;
        w.varyings(compiled->outputs);
        const auto identity = sha256({w.bytes});
        std::memcpy(&request->linkage, identity.data(), sizeof request->linkage);
        linkage.hull_offset = hull;
        linkage.domain_offset = domain;
        linkage.base_ids = compiled->base_ids;
        // Patch inputs still go through new_pipeline's slot/step validation.
        if (!tess) for (const auto& a : options.fetched) linkage.fetched |= 1u << a.location;
        linkage.viewport_flips = compiled->viewport_flips;
        linkage.clip_distances = compiled->clip_distances;
        linkage.outputs = std::make_shared<const std::vector<air::Varying>>(std::move(compiled->outputs));
    }
    if (!mem.store(address, *request)) throw std::invalid_argument("Metal translation result");
    constexpr const char* stages[] = {"", "vs_6_", "ps_6_", "cs_6_"};
    return gpu.new_function(function.name, stages[function.type] + std::to_string(compiled->shader_minor), {}, std::move(digest), std::move(compiled->dxil),
                            std::move(compiled->bindings), std::move(linkage), std::move(compiled->unexecutable));
}
} // namespace ipa
