#pragma once
#include "air_module.h"
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

// Metal function constants in AIR (Metal 3, 21D61 libraries):
//  - !air.function_constants lists {ptr addrspace(2) @g, !"type", !"name",
//    i32 index, i1 required}. @g ("...MTL_FC_INIT_<index>_<type>", section
//    air.fc_initializer) receives the value set for the function.
//  - functions in llvm.global_ctors (section air.static_init) compute other
//    constant-address-space globals from them, using
//    air.is_function_constant_defined and
//    air.normalize_function_constant_predicate.
//  - an argument or output metadata node carrying !"air.function_constant",
//    !{ptr addrspace(2) @predicate, ...} exists only when @predicate is true.
namespace ipa::air {
struct ConstantValue {
    uint32_t index = kNone; // kNone: set by name
    std::string name;
    uint32_t data_type = 0; // MTLDataType
    std::vector<uint8_t> bytes; // packed components
};

// IPAMetalTranslation.constants: u32 count, then for each value u32 index
// (UINT32_MAX for a name), u32 MTLDataType, u32 name length, name, u32 data
// length, data.
std::vector<ConstantValue> read_constant_values(std::span<const uint8_t> bytes);

// Applies the values to the module (Module::specialized and the fields it
// documents). Throws LinkError for values Metal rejects (a required constant
// without a value, a value of another type) and std::runtime_error for IR
// the evaluator does not implement. A module without function constants is
// left unchanged.
void specialize(Module& module, const std::vector<ConstantValue>& values);

// !air.function_constants of a function, for MTLFunction.functionConstantsDictionary
// and the checks of newFunctionWithName:constantValues:error:.
struct DeclaredConstant {
    std::string name;
    uint32_t index = 0;
    uint32_t data_type = 0; // MTLDataType
    bool required = false;  // used without is_function_constant_defined
};
std::vector<DeclaredConstant> declared_constants(const Module& module);

// The [[stage_in]] attributes of a vertex or kernel function, in the order of
// its arguments: MTLFunction.vertexAttributes and stageInputAttributes. The
// compiler writes the same list into a library's public metadata (VATT, VATY).
struct StageAttribute {
    std::string name;
    uint32_t index = 0;
    uint32_t data_type = 0; // MTLDataType
    bool active = false;    // the function reads it
    bool patch = false, control = false;
};
std::vector<StageAttribute> stage_attributes(const Module& module);

// MTLDataType of the entry point's result (SPI -[MTLFunction returnType]
// dataType): None for void, Struct for a structure, else the type named by
// its single output (air.arg_type_name).
uint32_t declared_return_type(const Module& module);

// The arguments of a [[visible]] (stitchable) function as !air.stitching_info
// declares them: one !"air.stitching_argument" per argument, with its type
// tree and name. SPI -[MTLFunction arguments] reflects these as one MTLBinding
// each (21D61 Metal 0x187a4a7c0..0x187a4a9e8: a texture binding, a sampler
// binding, or a binding with an MTLType of the value, structure or pointer).
struct StitchingType {
    enum Kind { Value, Struct, Texture, Sampler, Pointer, Array } kind = Value;
    uint32_t data_type = 0;    // MTLDataType: Value; Texture: of its element
    std::string name;          // Struct: its type name; Texture: access (sample, read, write, read_write)
    uint32_t texture_type = 0; // MTLTextureType
    bool depth = false;
    uint64_t size = 0, alignment = 0; // operands 1 and 2 of the type node
    struct Field {
        std::string name;
        uint64_t offset = 0;
        std::shared_ptr<StitchingType> type;
    };
    std::vector<Field> fields;               // Struct
    std::shared_ptr<StitchingType> pointee;  // Pointer; Array: its element
    uint64_t count = 0;                      // Array
};
struct StitchingArgument {
    std::string name;
    StitchingType type;
};
std::vector<StitchingArgument> stitching_arguments(const Module& module);
} // namespace ipa::air
