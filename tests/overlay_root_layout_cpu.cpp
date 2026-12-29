// In-memory Windows root-signature serializer/deserializer; no device or PSO.
#include "d3d12_overlay_contract.h"

#include <wrl/client.h>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <span>
#include <stdexcept>

namespace {
using namespace ipa::overlay_contract;
using Microsoft::WRL::ComPtr;
using Words=std::array<std::uint32_t,49>;

void need(bool okay,const char* reason) {
    if (!okay) throw std::runtime_error(reason);
}

ComPtr<ID3DBlob> encode(const D3D12_ROOT_SIGNATURE_DESC& desc) {
    ComPtr<ID3DBlob> result,error;
    const HRESULT hr=D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,result.GetAddressOf(),error.GetAddressOf());
    if (FAILED(hr) && error) std::fwrite(error->GetBufferPointer(),1,error->GetBufferSize(),stderr);
    need(SUCCEEDED(hr) && result && result->GetBufferSize()>0,"CPU root signature serialization failed");
    return result;
}

ComPtr<ID3D12RootSignatureDeserializer> decode(ID3DBlob* bytes) {
    ComPtr<ID3D12RootSignatureDeserializer> result;
    const HRESULT hr=D3D12CreateRootSignatureDeserializer(bytes->GetBufferPointer(),bytes->GetBufferSize(),
                                                         IID_PPV_ARGS(result.GetAddressOf()));
    need(SUCCEEDED(hr)&&result&&result->GetRootSignatureDesc(),"CPU root signature deserialization failed");
    return result;
}

ComPtr<ID3DBlob> legacy_descriptor() {
    // The application's prior descriptor initialization reproduced independently.
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,0,0,0};
    D3D12_ROOT_PARAMETER parameters[2]{};
    parameters[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable={1,&range};
    parameters[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants={0,0,49};
    parameters[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy=1;
    sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    return encode(D3D12_ROOT_SIGNATURE_DESC{2,parameters,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE});
}

void golden(const D3D12_ROOT_SIGNATURE_DESC& root) {
    need(root.NumParameters==2 && root.pParameters && root.NumStaticSamplers==1 &&
         root.pStaticSamplers && root.Flags==D3D12_ROOT_SIGNATURE_FLAG_NONE,"unexpected overlay root shape");
    const auto& table=root.pParameters[0];
    const auto& constants=root.pParameters[1];
    need(table.ParameterType==D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
         table.ShaderVisibility==D3D12_SHADER_VISIBILITY_PIXEL &&
         table.DescriptorTable.NumDescriptorRanges==1 && table.DescriptorTable.pDescriptorRanges,
         "unexpected overlay SRV table");
    const auto& range=table.DescriptorTable.pDescriptorRanges[0];
    need(range.RangeType==D3D12_DESCRIPTOR_RANGE_TYPE_SRV && range.NumDescriptors==3 &&
         range.BaseShaderRegister==0 && range.RegisterSpace==0 && range.OffsetInDescriptorsFromTableStart==0,
         "unexpected overlay SRV binding");
    need(constants.ParameterType==D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS &&
         constants.ShaderVisibility==D3D12_SHADER_VISIBILITY_PIXEL &&
         constants.Constants.Num32BitValues==49 && constants.Constants.ShaderRegister==0 &&
         constants.Constants.RegisterSpace==0,"unexpected overlay b0 upload size or binding");
    const auto& samp=root.pStaticSamplers[0];
    need(samp.Filter==D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT &&
         samp.AddressU==D3D12_TEXTURE_ADDRESS_MODE_CLAMP && samp.AddressV==D3D12_TEXTURE_ADDRESS_MODE_CLAMP &&
         samp.AddressW==D3D12_TEXTURE_ADDRESS_MODE_CLAMP && samp.MipLODBias==0.f && samp.MaxAnisotropy==1 &&
         samp.ComparisonFunc==D3D12_COMPARISON_FUNC_ALWAYS &&
         samp.BorderColor==D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK && samp.MinLOD==0.f && samp.MaxLOD==0.f &&
         samp.ShaderRegister==0 && samp.RegisterSpace==0 && samp.ShaderVisibility==D3D12_SHADER_VISIBILITY_PIXEL,
         "unexpected overlay sampler");
}

void upload_words() {
    // Independent expected full backdrop layout, including both padding words.
    BackdropConstants full{};
    Words want{};
    const auto block=[&](std::span<float> values,unsigned fixed) {
        for(std::size_t i=0;i<values.size();++i) {
            const auto raw=0x3f000000u+static_cast<std::uint32_t>(fixed+i)*0x1000u;
            values[i]=std::bit_cast<float>(raw);
            want[fixed+i]=raw;
        }
    };
    block(full.texel,0); block(full.size,2); block(full.axis,4);
    block({&full.saturation,1},6); block({&full.reduction,1},7);
    for(unsigned i=0;i<4;++i) block(full.taps[i],8+4*i);
    block(full.curve,24); block({&full.curve_amount,1},28); block({&full.brightness,1},29);
    block(full.crop,32); block(full.color_matrix,36);
    full.color_matrix_mode=1;
    want[48]=1;
    need(std::bit_cast<Words>(full)==want,"typed full backdrop layout differs from literal DWORD offsets");

    const float crop[]{0.125f,-0.0f,0.75f,0.5f};
    BackdropConstants plane{};
    std::memcpy(plane.crop,crop,sizeof crop);
    Words old{};
    std::memcpy(old.data()+32,crop,sizeof crop);
    need(std::bit_cast<Words>(plane)==old,"typed plane no longer matches previous full upload");
    Words partial; partial.fill(0x6dc43fb1);
    std::memcpy(partial.data()+crop_offset_words,crop,crop_words*sizeof(float));
    for(unsigned i=0;i<partial.size();++i) {
        const auto expect=(i>=32&&i<=35) ? std::bit_cast<std::uint32_t>(crop[i-32]) : 0x6dc43fb1u;
        need(partial[i]==expect,"partial crop overwrote another root word");
    }
}

void root_checks() {
    const RootLayout owner;
    const auto current=owner.description();
    const auto before=legacy_descriptor();
    const auto after=encode(current);
    need(before->GetBufferSize()==after->GetBufferSize() &&
         std::memcmp(before->GetBufferPointer(),after->GetBufferPointer(),after->GetBufferSize())==0,
         "new CPU root serializer bytes differ from previous descriptor");
    auto parsed=decode(after.Get());
    golden(*parsed->GetRootSignatureDesc());

    std::array<D3D12_ROOT_PARAMETER,2> wrong{current.pParameters[0],current.pParameters[1]};
    wrong[1].Constants.Num32BitValues=48;
    auto off_by_one=current;
    off_by_one.pParameters=wrong.data();
    const auto wrong_blob=encode(off_by_one);
    auto wrong_read=decode(wrong_blob.Get());
    bool rejected=false;
    try { golden(*wrong_read->GetRootSignatureDesc()); }
    catch(const std::runtime_error& error) {
        rejected=std::strcmp(error.what(),"unexpected overlay b0 upload size or binding")==0;
    }
    need(rejected,"test did not reject otherwise valid 48-word descriptor");
    wrong[1].Constants.Num32BitValues=64; // 64 constants plus one table = 65.
    ComPtr<ID3DBlob> invalid_blob,error;
    const HRESULT oversized=D3D12SerializeRootSignature(&off_by_one,D3D_ROOT_SIGNATURE_VERSION_1,
                                                        invalid_blob.GetAddressOf(),error.GetAddressOf());
    // The serializer need not perform device/root-signature-budget validation.
    // The app's known contract must reject the out-of-spec layout regardless.
    bool over_rejected=false;
    const bool serializer_returned=SUCCEEDED(oversized);
    try {
        if (serializer_returned) {
            need(invalid_blob && invalid_blob->GetBufferSize()>0,"oversized success without a blob");
            auto oversized_read=decode(invalid_blob.Get());
            golden(*oversized_read->GetRootSignatureDesc());
        } else {
            golden(off_by_one);
        }
    } catch(const std::runtime_error& exc) {
        over_rejected=std::strcmp(exc.what(),"unexpected overlay b0 upload size or binding")==0;
    }
    need(over_rejected,"app contract did not reject 65-DWORD input");
    ComPtr<ID3D12RootSignatureDeserializer> truncated;
    const HRESULT short_blob=D3D12CreateRootSignatureDeserializer(after->GetBufferPointer(),3,
                                                                  IID_PPV_ARGS(truncated.GetAddressOf()));
    need(FAILED(short_blob)&&!truncated,"truncated blob incorrectly deserialized");
    std::printf("overlay-root-cpu: encoded=3 decoded=2 old_new_bytes_equal=1 bytes_each=%zu srv_count=3 static_sampler=1\n",
                after->GetBufferSize());
    std::printf("overlay-root-cpu: overbudget_65_serialized=%d app_guard_rejected=1 truncated_bytes_3_rejected=1\n",serializer_returned);
}
} // namespace

int main() {
    try {
        root_checks();
        upload_words();
        std::puts("overlay-root-cpu: full_dwords=49 plane_bytes=196 crop_offset_dwords=32 crop_dwords=4 wrong_48_rejected=1 device=0");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr,"overlay-root-cpu failed: %s\n",error.what());
        return 1;
    }
}
