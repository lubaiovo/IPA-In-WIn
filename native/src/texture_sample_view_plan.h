#pragma once
#include <d3d12.h>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

namespace ipa::texture_sample_view {
enum class Representation { Regular, StencilGreen, RedSrgb, RedGreenSrgb, AlphaOne };

inline UINT mapping(std::uint32_t swizzle, Representation representation) {
    if (!swizzle && representation==Representation::Regular) return D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    UINT mapped[4]{};
    for (UINT i=0;i<4;++i) {
        UINT channel=(swizzle >> (8*i) & 0xff) ^ (i+2);
        if (channel>5) throw std::invalid_argument("MTLTextureSwizzle " + std::to_string(channel));
        if ((representation==Representation::RedSrgb && channel>2) ||
            (representation==Representation::RedGreenSrgb && channel>3)) channel=channel==5 ? 1 : 0;
        if (representation==Representation::AlphaOne && channel==5) channel=1;
        mapped[i]=channel==0 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 : channel==1 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 :
                  representation==Representation::StencilGreen && channel==2 ? 1 : channel-2;
    }
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(mapped[0],mapped[1],mapped[2],mapped[3]);
}

// The caller already owns the texture and its usual serialization. Cache
// presence means description and binding both reached their completion point.
template<class Entry,class Describe,class Allocate,class Bind>
void ensure(Entry& stored,Describe&& describe,Allocate&& allocate,Bind&& bind) {
    if (stored) return;
    const auto desc=describe();
    auto pending=allocate();
    if (!pending) throw std::runtime_error("Metal texture view heap unavailable");
    bind(pending,desc);
    stored=std::move(pending);
}
} // namespace ipa::texture_sample_view
