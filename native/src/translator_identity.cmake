# cmake -DOUT=... -DDYNARMIC=... -DSOURCE=... -DTOOLS=... -P translator_identity.cmake
# Writes a hash of everything that decides which host code a guest instruction becomes: the translator's sources, the
# runner's configuration of it (cpu.cpp) and the compiler with its options. Stored translations hold no address of the
# runner, so any build with the same hash can use them (native/dynarmic_ext/a64_interface.cpp).
file(GLOB_RECURSE files
    "${DYNARMIC}/src/dynarmic/*.cpp" "${DYNARMIC}/src/dynarmic/*.h" "${DYNARMIC}/src/dynarmic/*.inc" "${DYNARMIC}/src/dynarmic/*.txt"
    "${DYNARMIC}/externals/mcl/include/*.hpp" "${DYNARMIC}/externals/mcl/src/*.cpp" "${DYNARMIC}/externals/xbyak/xbyak/*.h")
list(FILTER files EXCLUDE REGEX "/(arm64|A32|a32)/")
list(SORT files)
list(LENGTH files count)
if (count LESS 200)
    message(FATAL_ERROR "translator sources not found under ${DYNARMIC}")
endif()
set(all "${TOOLS}\n")
foreach(file IN LISTS files)
    file(SHA256 "${file}" hash)
    file(RELATIVE_PATH name "${DYNARMIC}" "${file}")
    # Demand history, ordered preparation, commit batching, what happens to a full file and how a file is loaded (its
    # index) only. Match the exact reviewed file revisions individually. Any later edit is hashed
    # normally. Neither generated code nor the stored layout changed.
    if (name STREQUAL "src/dynarmic/backend/x64/a64_interface.cpp" AND
        hash STREQUAL "51d9304949e83f7bc00c79416ac742122e0364094ea90c06efeeada20a87cd11")
        set(hash "e0ba4b6f66161fbc1235b3b4f2bd7fe09b5904595a916aef8601cf8fd3874ed2")
    elseif (name STREQUAL "src/dynarmic/interface/A64/ipa_shared_code.h" AND
            hash STREQUAL "430feb126e880f523ba216ae0ed25eef0e8b1d80a025bec3b59f861b608414b6")
        set(hash "f34d9f93be5fa43df6820468b6e123c0b211766f1b4e8acd181b642b51d21981")
    # How the records of stored blocks are read, and the search for the block of a fault: nothing that emits code.
    elseif (name STREQUAL "src/dynarmic/backend/x64/a64_emit_x64.h" AND
            hash STREQUAL "2522e0dffa942a6e61400d4f5f16fca46a6fffe7ac2099f127382fe654e825d4")
        set(hash "4728930028193d8739e5573ebf3d09b78faa6ef6bd586a5dc6eb75f5ae0b3880")
    elseif (name STREQUAL "src/dynarmic/backend/x64/emit_x64_memory.cpp.inc" AND
            hash STREQUAL "15afe7712914e905206f589cbca275d0a27a150d70504602c64e297c1fe7dd4d")
        set(hash "ccbc9cbc8cdf3a3e2b9389daf7f00e54b99bd7612da44b71711c0ee8fd3a1a30")
    # Eight half-precision lanes at once inside a host helper, and subnormal halves in line instead of through it. Code
    # stored before the latter is only slower: results and FPSR are the same, and so are the helpers of each block and
    # their order, which Generation::RepeatHostCalls finds again by translating it.
    elseif (name STREQUAL "src/dynarmic/backend/x64/emit_x64_floating_point.cpp" AND
            hash STREQUAL "480fc84a3bdc9dfba203edc9f7217bf56ed314ad5bbd7a44562238538eeb6515")
        set(hash "42ae80f12e22655eec2b6a4bc99435f2fd3033abd4ddc16aed75af61ac18eedb")
    elseif (name STREQUAL "src/dynarmic/common/fp/ipa_half_lanes.h" AND
            hash STREQUAL "016fa60704c188f45968afe0ac6e49e2b0a55b361da8e00fc20ee9c614889d93")
        continue()
    endif()
    string(APPEND all "${name} ${hash}\n")
endforeach()
foreach(name cpu.cpp cpu.h)
    file(SHA256 "${SOURCE}/${name}" hash)
    string(APPEND all "${name} ${hash}\n")
endforeach()
string(SHA256 hash "${all}")
string(SUBSTRING "${hash}" 0 16 short)
set(text "#pragma once\n#include <cstdint>\nconstexpr std::uint64_t kTranslatorIdentity = 0x${short}ull; // translator_identity.cmake\n")
set(old "")
if (EXISTS "${OUT}")
    file(READ "${OUT}" old)
endif()
if (NOT old STREQUAL text)
    file(WRITE "${OUT}" "${text}")
endif()
