#pragma once
#include "air_module.h"
#include <cstdint>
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
} // namespace ipa::air
