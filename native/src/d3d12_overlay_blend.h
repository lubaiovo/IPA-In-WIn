#pragma once
#include <d3d12.h>

namespace ipa::overlay_blend {
enum class Pass { Bitmap, Masked, BaseScale, BackdropChain };

// The masked shader scales all premultiplied channels by coverage. The
// backdrop shader already mixes with the previous unfiltered target, and
// the base scale replaces old swap-buffer pixels, including their alpha.
constexpr D3D12_RENDER_TARGET_BLEND_DESC target(Pass pass) noexcept {
    D3D12_RENDER_TARGET_BLEND_DESC state{};
    state.BlendEnable = pass == Pass::Bitmap || pass == Pass::Masked;
    state.SrcBlend = state.SrcBlendAlpha = D3D12_BLEND_ONE;
    state.DestBlend = state.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    state.BlendOp = state.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    state.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    return state;
}
} // namespace ipa::overlay_blend
