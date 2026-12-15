#pragma once
#include "air_module.h"
#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace ipa::air {
// One user varying. Rows follow the vertex shader's declaration order, after
// the position, so that both stages agree on the hardware registers.
struct Varying {
    std::string name;  // the Metal attribute, such as user(TEXCOORD0)
    char type = 'f';   // f, i or u
    unsigned components = 4;
    bool operator==(const Varying&) const = default;
};
struct Resource {
    // Attachment: the fragment reads the current colour attachment (framebuffer fetch).
    // ConstantSampler: a constexpr sampler, s register in space 2, whose state
    // `configuration` gives as d3d12_draw.cpp constant_sampler() terms.
    enum Kind { Buffer, Texture, Sampler, Attachment, ConstantSampler } kind;
    unsigned slot;
    bool writable = false, comparison = false;
    unsigned dimension = 0; // texture: D3D_SRV_DIMENSION of the declaration
    bool srgb_uav = false;
    bool integer_sampler = false;
    std::string configuration;
    // A member of an argument buffer: `slot` is a register that the function's
    // own arguments leave free, and its handle is the 8 bytes at
    // `argument_offset` of the buffer bound at buffer index `argument_buffer`
    // (a buffer's gpuAddress plus offset, a texture's or sampler's
    // gpuResourceID). -1 for a resource bound directly.
    int argument_buffer = -1;
    unsigned argument_offset = 0;
    // Writable texture `slot` at mipmap level `level`, declared as register
    // `level` in space 16 + slot (writes at a level, kernels only); -1 otherwise.
    int level = -1;
    bool operator==(const Resource&) const = default;
};
struct TranslateOptions {
    std::array<unsigned, 3> threadgroup{1, 1, 1};
    bool partial_groups = false;           // dispatchThreads with a partial last threadgroup
    unsigned wave_size = 0;                // SM 6.6 on adapters with selectable wave size
    const std::vector<Varying>* vertex_outputs = nullptr; // required for a fragment function
    bool advanced_texture_ops = false;
    // fragment: rasterSampleCount of the pipeline; framebuffer fetch of a
    // multisample attachment reads the sample being shaded.
    unsigned samples = 1;
    // compute: setThreadgroupMemoryLength:atIndex: in bytes, for
    // [[threadgroup(n)]] pointer arguments; 0 where none was set.
    std::array<uint32_t, 31> threadgroup_memory{};
};
struct Translation {
    std::string text;    // DXIL as LLVM 3.7 assembly, entry point "main"
    std::string point_geometry; // point-list expansion for a vertex function with [[point_size]]
    bool point_coordinates = false;
    char stage = 0;      // v, p or c
    std::vector<Resource> resources;
    std::vector<Varying> outputs;          // vertex
    bool base_ids = false;                 // vertex: reads base vertex and base instance from b0, space3
    bool window_depth = false;             // fragment: uses a [[position]] with a z component
    bool flat_inputs = false;              // fragment: reads a flat or integer input
    unsigned clip_distances = 0;           // vertex: [[clip_distance]] elements written
    bool viewport_flips = false;           // vertex: word 2 of b0, space3: bit 0 z' = w - z, bit 1 y' = -y,
                                           // bit 2 z' = (z + w) / 2 (OpenGL clip space, before bit 0)
    unsigned max_total_threads = 0;        // compute, 0 when the function does not state it
    unsigned shader_minor = 2;
};
// The pipeline cannot be made by Metal either, such as a missing varying.
struct LinkError : std::runtime_error { using std::runtime_error::runtime_error; };

// Registers: textures t/u space0, buffers t/u space1, samplers s space0,
// constexpr samplers s space2 (members of argument buffers share these with
// the function's own arguments, see Resource),
// colour attachments t space4, constants b0 space3 (compute: grid size in
// threads; vertex: base vertex and base instance).
// Metal binds a buffer at any multiple of 4 bytes, a D3D12 raw view at a
// multiple of 16. A buffer bound directly is viewed from its offset rounded
// down to 16, and words 8 and 9 of b0 space3 (every stage) hold the rest:
// bits 2k..2k+1 of word 8 + slot / 16, with k = slot % 16, count the words
// that every access to buffer `slot` adds to its byte offset.
constexpr unsigned kBufferBiasWord = 8;
// Throws std::runtime_error naming the construct that is not supported.
Translation translate(Module& module, const TranslateOptions& options);
char stage_of(const Module& module); // v, p or c
// The structure behind the argument buffer at a buffer index of the entry
// point, for MTLArgumentEncoder; empty when that index is no argument buffer.
// A resource member is 8 bytes for each element.
struct ArgumentMember {
    enum Kind { Buffer, Texture, Sampler, Constant } kind = Buffer;
    unsigned id = 0, count = 1;   // [[id]] of the first element, elements
    uint64_t offset = 0, size = 0; // bytes; size of the whole member
};
struct ArgumentLayout {
    uint64_t length = 0, alignment = 1;
    std::vector<ArgumentMember> members;
};
std::optional<ArgumentLayout> argument_buffer_layout(const Module& module, unsigned buffer_index);
// The entry point's resource arguments as its metadata declares them, for
// MTLPipelineOptionArgumentInfo reflection. kind: buffer (also an argument
// buffer), threadgroup, texture or sampler; access: read_only, read_write or
// write_only; active: no "air.arg_unused".
// A member of a structure that a buffer argument points to, from
// !"air.struct_type_info": offset, size of one element, array length (0 for
// no array), type name and name; a structure member's own list comes first.
struct StructMember {
    std::string name, type_name;
    uint64_t offset = 0, size = 0, count = 0;
    bool structure = false;
    std::vector<StructMember> members;
};
struct DeclaredArgument {
    std::string name, kind, access, type_name;
    unsigned index = 0, count = 1;
    bool active = true;
    // buffer: air.arg_type_size, air.arg_type_align_size, constant address
    // space, and the members when it points to a structure.
    uint64_t size = 0, alignment = 0;
    bool constant = false, structure = false;
    std::vector<StructMember> members;
};
std::vector<DeclaredArgument> declared_arguments(const Module& module);
std::vector<Varying> vertex_outputs(Module& module);
std::vector<Varying> fragment_inputs(Module& module);
} // namespace ipa::air
