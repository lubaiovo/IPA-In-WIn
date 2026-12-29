// CPU disassembly of exactly the project-owned s348 builder header.
// This cannot create graphics devices or execute any shader.
#include "ipa_overlay_bytecode.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <array>
#include <cstdio>
#include <cstring>

int main() {
    constexpr std::array<const char*,9> names{"vertex","pixel","masked","backdrop","reduce","blur","xr","linearBitmap","linearMasked"};
    using ipa::overlay_hlsl::built::bytecode;
    static_assert(sizeof(bytecode)/sizeof(bytecode[0])==names.size());
    for (std::size_t i=0;i<names.size();++i) {
        const auto& b=bytecode[i];
        if(b.BytecodeLength<4||std::memcmp(b.pShaderBytecode,"DXBC",4)!=0) return 1;
        Microsoft::WRL::ComPtr<ID3DBlob> text;
        const auto hr=D3DDisassemble(b.pShaderBytecode,b.BytecodeLength,D3D_DISASM_DISABLE_DEBUG_INFO,
                                     nullptr,text.GetAddressOf());
        if(FAILED(hr)||!text||!text->GetBufferSize()) {
            std::fprintf(stderr,"owned disassembly failed %s hr=0x%08lX\n",names[i],static_cast<unsigned long>(hr));
            return 2;
        }
        const auto ptr=static_cast<const char*>(text->GetBufferPointer());
        auto n=text->GetBufferSize();
        if(ptr[n-1]=='\0') --n;
        if(!n||std::memchr(ptr,'\0',n)) return 3;
        std::printf("owned-shader-start %s bytes=%zu\n",names[i],b.BytecodeLength);
        if(std::fwrite(ptr,1,n,stdout)!=n) return 4;
        if(ptr[n-1]!='\n') std::putchar('\n');
        std::printf("owned-shader-end %s\n",names[i]);
    }
    return std::fflush(stdout)!=0;
}
