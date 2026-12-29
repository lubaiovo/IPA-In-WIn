// Build-time compiler for the built-in D3D12 compositor's fixed HLSL.
#include "d3d12_overlay_hlsl.h"
#include <windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

int wmain(int argc, wchar_t** argv) {
    using namespace ipa::overlay_hlsl;
    if (argc != 2) {
        std::cerr << "usage: ipa_overlay_shader_builder OUTPUT_HEADER\n";
        return 2;
    }
    try {
        std::ostringstream out;
        out << "#pragma once\n#include <d3d12.h>\n#include <cstdint>\n"
               "namespace ipa::overlay_hlsl::built {\n";
        constexpr unsigned count = static_cast<unsigned>(Program::Count);
        for (unsigned i = 0; i < count; ++i) {
            Microsoft::WRL::ComPtr<ID3DBlob> code, error;
            const auto& entry = entries[i];
            if (FAILED(D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, entry.name, entry.profile,
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error))) {
                std::cerr << "Built-in shader " << entry.name << " failed\n";
                if (error) std::cerr.write(static_cast<const char*>(error->GetBufferPointer()), error->GetBufferSize());
                return 1;
            }
            const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
            out << "inline constexpr std::uint8_t program_" << i << "[] = {\n";
            for (size_t k = 0; k < code->GetBufferSize(); ++k) {
                out << static_cast<unsigned>(bytes[k]) << ',';
                if ((k & 31) == 31) out << '\n';
            }
            out << "\n};\n";
        }
        out << "inline constexpr D3D12_SHADER_BYTECODE bytecode[] = {\n";
        for (unsigned i = 0; i < count; ++i)
            out << "    {program_" << i << ", sizeof(program_" << i << ")},\n";
        out << "};\n}\n";

        const std::filesystem::path output(argv[1]);
        auto temporary = output;
        temporary += L".tmp";
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << out.str();
        file.close();
        if (!file) throw std::runtime_error("write built-in overlay bytecode");
        if (!MoveFileExW(temporary.c_str(), output.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("commit built-in overlay bytecode");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
