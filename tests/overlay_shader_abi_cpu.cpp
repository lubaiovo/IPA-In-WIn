// CPU-only compositor ABI and builder/runtime-recipe parity. No device, PSO, or shader execution.
#include "d3d12_overlay_hlsl.h"
#include "ipa_overlay_bytecode.h"

#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace {
using namespace ipa::overlay_hlsl;
using Microsoft::WRL::ComPtr;
constexpr std::size_t kPrograms=9;
static_assert(static_cast<unsigned>(Program::Count)==kPrograms);
constexpr std::array<const char*,kPrograms> names{"vertex","pixel","masked","backdrop","reduce","blur","xr","linearBitmap","linearMasked"};
constexpr std::array<unsigned,kPrograms> live_words{0,36,36,49,8,24,36,36,36};
constexpr unsigned host_words=49, cbuffer_max=208;
constexpr unsigned bit(unsigned i) {return 1u<<i;}
constexpr std::array<unsigned,kPrograms> use_constants{
    0, bit(9), bit(9), bit(0)|bit(1)|bit(3)|bit(4)|bit(6)|bit(7)|bit(8)|bit(10)|bit(11),
    bit(0)|bit(1)|bit(4), bit(0)|bit(1)|bit(2)|bit(5), bit(0)|bit(1)|bit(9), bit(9), bit(9),
};

struct Golden { const char* name; unsigned offset,bytes; };
constexpr std::array<Golden,12> golden{{
    {"texel",0,8},{"size",8,8},{"axis",16,8},{"saturation",24,4},{"reduction",28,4},
    {"taps",32,64},{"curve",96,16},{"curve_amount",112,4},{"brightness",116,4},
    {"crop",128,16},{"color_matrix",144,48},{"color_matrix_mode",192,4},
}};

void need(bool ok,const char* entry,const char* subject) {
    if (!ok) throw std::runtime_error(std::string(entry)+": "+subject);
}
void checked(HRESULT hr,const char* entry,const char* step) {
    if (SUCCEEDED(hr)) return;
    char status[16]{};
    std::snprintf(status,sizeof status,"0x%08lX",static_cast<unsigned long>(hr));
    throw std::runtime_error(std::string(entry)+": "+step+" "+status);
}

std::string uppercase(const char* name) {
    if (!name) return {};
    std::string result(name);
    std::transform(result.begin(),result.end(),result.begin(),[](unsigned char c){return char(std::toupper(c));});
    return result;
}

struct Signature {
    std::string name;
    unsigned index, reg, system, component, mask, used, stream, precision;
    bool operator==(const Signature&) const=default;
};
struct Binding {
    std::string name;
    unsigned type,point,count,flags,returned,dimension,samples;
    bool operator==(const Binding&) const=default;
};
struct Variable {
    unsigned offset,bytes,flags,type,kind,rows,columns,elements,members;
    bool operator==(const Variable&) const=default;
};
struct Abi {
    unsigned version=0, constant_buffers=0, cbsize=0, cbcount=0;
    std::array<std::optional<Variable>,golden.size()> fields{};
    std::vector<Signature> input,output;
    std::vector<Binding> bindings;
    bool operator==(const Abi&) const=default;
};

Abi inspect(const void* ptr,std::size_t length,const char* label) {
    need(length>=4 && std::memcmp(ptr,"DXBC",4)==0,label,"expected nonempty FXC DXBC");
    ComPtr<ID3D11ShaderReflection> reflect;
    checked(D3DReflect(ptr,length,IID_ID3D11ShaderReflection,reinterpret_cast<void**>(reflect.GetAddressOf())),label,"D3DReflect");
    D3D11_SHADER_DESC desc{};
    checked(reflect->GetDesc(&desc),label,"GetDesc");
    Abi result;
    result.version=desc.Version;
    result.constant_buffers=desc.ConstantBuffers;
    const auto attach=[&](bool isinput,unsigned count,std::vector<Signature>& target) {
        for (unsigned i=0;i<count;++i) {
            D3D11_SIGNATURE_PARAMETER_DESC s{};
            const auto hr=isinput ? reflect->GetInputParameterDesc(i,&s) : reflect->GetOutputParameterDesc(i,&s);
            checked(hr,label,"signature reflection");
            target.push_back({uppercase(s.SemanticName),s.SemanticIndex,s.Register,unsigned(s.SystemValueType),unsigned(s.ComponentType),
                              s.Mask,s.ReadWriteMask,s.Stream,unsigned(s.MinPrecision)});
        }
    };
    attach(true,desc.InputParameters,result.input);
    attach(false,desc.OutputParameters,result.output);
    for (unsigned i=0;i<desc.BoundResources;++i) {
        D3D11_SHADER_INPUT_BIND_DESC r{};
        checked(reflect->GetResourceBindingDesc(i,&r),label,"resource reflection");
        need(r.Name!=nullptr,label,"resource name missing");
        result.bindings.push_back({r.Name,unsigned(r.Type),r.BindPoint,r.BindCount,r.uFlags,unsigned(r.ReturnType),unsigned(r.Dimension),r.NumSamples});
    }
    std::sort(result.bindings.begin(),result.bindings.end(),[](const Binding& a,const Binding& b) {
        return std::tie(a.type,a.point,a.name)<std::tie(b.type,b.point,b.name);
    });
    if (desc.ConstantBuffers) {
        need(desc.ConstantBuffers==1,label,"unexpected constant buffer count");
        auto* const cb=reflect->GetConstantBufferByName("Backdrop");
        D3D11_SHADER_BUFFER_DESC c{};
        checked(cb->GetDesc(&c),label,"Backdrop reflection");
        need(c.Type==D3D_CT_CBUFFER,label,"b0 is not cbuffer");
        result.cbsize=c.Size;
        result.cbcount=c.Variables;
        for (unsigned i=0;i<c.Variables;++i) {
            auto* const variable=cb->GetVariableByIndex(i);
            D3D11_SHADER_VARIABLE_DESC v{};
            checked(variable->GetDesc(&v),label,"constant variable reflection");
            const auto found=std::find_if(golden.begin(),golden.end(),[&](const Golden& g) {return std::strcmp(g.name,v.Name)==0;});
            need(found!=golden.end(),label,"unexpected constant");
            const auto index=static_cast<std::size_t>(found-golden.begin());
            need(!result.fields[index],label,"duplicate constant");
            D3D11_SHADER_TYPE_DESC ty{};
            checked(variable->GetType()->GetDesc(&ty),label,"constant type reflection");
            result.fields[index]=Variable{v.StartOffset,v.Size,v.uFlags,unsigned(ty.Type),unsigned(ty.Class),ty.Rows,ty.Columns,ty.Elements,ty.Members};
        }
    }
    return result;
}

const Signature* named(const std::vector<Signature>& list,const char* name) {
    const auto it=std::find_if(list.begin(),list.end(),[&](const Signature& s){return s.name==name && !s.index;});
    return it==list.end()?nullptr:&*it;
}

void verify(unsigned i,const Abi& a) {
    const auto* label=names[i];
    const bool vertex=i==0, masked=i==2 || i==8, backdrop=i==3;
    need((a.version&0xFFu)==0x50u && (a.version>>16)==(vertex?1u:0u),label,"wrong compiled program version");
    const auto shape=[&](const Signature* s,unsigned scalar,unsigned mask) {
        need(s && s->component==scalar && s->mask==mask && !s->index,label,"wrong semantic component layout");
    };
    if (vertex) {
        need(a.input.size()==1 && a.output.size()==2 && a.bindings.empty() && a.constant_buffers==0,label,"unexpected vertex ABI");
        shape(named(a.input,"SV_VERTEXID"),D3D_REGISTER_COMPONENT_UINT32,1);
        shape(named(a.output,"SV_POSITION"),D3D_REGISTER_COMPONENT_FLOAT32,15);
        shape(named(a.output,"TEXCOORD"),D3D_REGISTER_COMPONENT_FLOAT32,3);
        need(named(a.input,"SV_VERTEXID")->used==1,label,"vertex ID was not consumed");
        return;
    }
    need(a.input.size()>=1 && a.input.size()<=2 && a.output.size()==1,label,"pixel signature size");
    shape(named(a.output,"SV_TARGET"),D3D_REGISTER_COMPONENT_FLOAT32,15);
    const auto inputs=[&](const char* name,unsigned mask,unsigned read) {
        const auto* s=named(a.input,name);
        if (!s && !read) return;
        shape(s,D3D_REGISTER_COMPONENT_FLOAT32,mask);
        need(s->used==read,label,"pixel inputs consume wrong components");
    };
    inputs("SV_POSITION",15,i>=3 && i<=5?3:0);
    inputs("TEXCOORD",3,i<=3 || i>=6?3:0);
    for(auto& s:a.input) need(s.name=="SV_POSITION" || s.name=="TEXCOORD",label,"unrecognized pixel input");

    constexpr unsigned t=D3D_SIT_TEXTURE, s=D3D_SIT_SAMPLER, b=D3D_SIT_CBUFFER;
    const auto bind=[&](const char* name,unsigned type,unsigned slot) {
        const auto it=std::find_if(a.bindings.begin(),a.bindings.end(),[&](const Binding& x) {
            return x.name==name && x.type==type && x.point==slot && x.count==1;
        });
        need(it!=a.bindings.end(),label,"expected resource not at binding slot");
        if (type==t)
            need(it->dimension==D3D_SRV_DIMENSION_TEXTURE2D && it->returned==D3D_RETURN_TYPE_FLOAT,
                 label,"incorrect texture format reflection");
    };
    need(a.bindings.size()==(backdrop?5u:masked?4u:3u),label,"resource count mismatch");
    bind("overlay",t,0);
    if (masked||backdrop) bind("coverage",t,1);
    if (backdrop) bind("unfiltered",t,2);
    bind("filtering",s,0);
    bind("Backdrop",b,0);
    need(a.constant_buffers==1 && a.cbsize>=live_words[i]*4 && a.cbsize<=cbuffer_max,label,"wrong Backdrop block extent");

    unsigned live=0, mask=0;
    for (std::size_t k=0;k<golden.size();++k) {
        if (!a.fields[k]) continue;
        const auto field=*a.fields[k];
        need(field.offset==golden[k].offset && field.bytes==golden[k].bytes,label,"wrong b0 variable byte offset/size");
        const bool scalar=k==3||k==4||k==7||k==8||k==11;
        const unsigned cols=scalar?1:k<=2?2:4;
        need(field.type==(k==11?D3D_SVT_UINT:D3D_SVT_FLOAT) &&
             field.kind==(scalar?D3D_SVC_SCALAR:D3D_SVC_VECTOR) && field.rows==1 && field.columns==cols &&
             field.elements==(k==5?4u:k==10?3u:0u) && !field.members,label,"wrong b0 numeric type or array shape");
        if (field.flags & D3D_SVF_USED) {
            mask|=bit(static_cast<unsigned>(k));
            live=std::max(live,(field.offset+field.bytes)/4);
        }
    }
    need(mask==use_constants[i] && live==live_words[i] && live<=host_words,label,"live root-constant layout mismatch");
}

ComPtr<ID3DBlob> runtime_recipe(unsigned i) {
    const auto& shader=entries[i];
    const char* label=names[i];
    need(std::strcmp(shader.name,names[i])==0 &&
         std::strcmp(shader.profile,i==0?"vs_5_0":"ps_5_0")==0,label,"entry name or profile changed");
    ComPtr<ID3DBlob> code, messages;
    const auto hr=D3DCompile(source,sizeof(source)-1,nullptr,nullptr,nullptr,shader.name,shader.profile,
                             D3DCOMPILE_OPTIMIZATION_LEVEL3,0,code.GetAddressOf(),messages.GetAddressOf());
    if(FAILED(hr) && messages) std::fwrite(messages->GetBufferPointer(),1,messages->GetBufferSize(),stderr);
    checked(hr,label,"runtime-recipe D3DCompile");
    return code;
}
} // namespace

int main() {
    try {
        std::array<Abi,kPrograms> reflected{};
        static_assert(sizeof(ipa::overlay_hlsl::built::bytecode)/sizeof(ipa::overlay_hlsl::built::bytecode[0])==kPrograms);
        for(unsigned i=0;i<kPrograms;++i) {
            const auto current=runtime_recipe(i);
            const auto embedded=ipa::overlay_hlsl::built::bytecode[i];
            need(current->GetBufferSize()==embedded.BytecodeLength &&
                 std::memcmp(current->GetBufferPointer(),embedded.pShaderBytecode,embedded.BytecodeLength)==0,
                 names[i],"generated and runtime-recipe blobs diverged");
            const auto a=inspect(current->GetBufferPointer(),current->GetBufferSize(),names[i]);
            reflected[i]=inspect(embedded.pShaderBytecode,embedded.BytecodeLength,names[i]);
            need(a==reflected[i],names[i],"reflected ABI differs between compiler paths");
            verify(i,a);
            std::printf("overlay-shader-abi: name=%s bytecode=%zu bindings=%zu cb_fields=%u cb_bytes=%u root_live_words=%u\n",
                        names[i],embedded.BytecodeLength,a.bindings.size(),a.cbcount,a.cbsize,live_words[i]);
        }
        bool rejected=false;
        try{verify(1,reflected[2]);}
        catch(const std::runtime_error&){rejected=true;}
        need(rejected,"control","masked shader incorrectly accepted as plain slot");
        std::puts("overlay-shader-abi: exact_pairs=9 reflections=18 wrong_entry_rejected=1 compiler_only=1 device=0");
        return 0;
    }catch(const std::exception& error) {
        std::fprintf(stderr,"overlay-shader-abi failed: %s\n",error.what());
        return 1;
    }
}
