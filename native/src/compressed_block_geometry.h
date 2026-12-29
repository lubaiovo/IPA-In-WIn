#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace ipa {

struct CompressedMipExtent { std::uint32_t width,height,depth; };
struct CompressedBox { std::uint32_t x,y,z,width,height,depth; };
struct CompressedBlockShape { std::uint32_t width,height,bytes; };
struct CompressedBlockBox {
    std::size_t row_bytes,rows,mip_row_bytes,mip_rows,first;
};

// Geometry only. The caller still owns pitch, buffers, subresources, and IO.
inline std::optional<CompressedBlockBox> compressed_block_box(CompressedMipExtent mip,
                                                             CompressedBox r,CompressedBlockShape block) noexcept {
    if (!block.width || !block.height || !block.bytes || !r.width || !r.height || !r.depth ||
        r.x%block.width || r.y%block.height ||
        r.x>mip.width || r.width>mip.width-r.x ||
        r.y>mip.height || r.height>mip.height-r.y ||
        r.z>mip.depth || r.depth>mip.depth-r.z ||
        (r.width%block.width && r.width!=mip.width-r.x) ||
        (r.height%block.height && r.height!=mip.height-r.y))
        return std::nullopt;

    const auto count=[](std::uint32_t n,std::uint32_t step) {
        return std::size_t(n/step)+std::size_t(n%step!=0);
    };
    constexpr auto limit=(std::numeric_limits<std::size_t>::max)();
    const auto mip_cols=count(mip.width,block.width), mip_rows=count(mip.height,block.height);
    if (mip_cols>limit/block.bytes) return std::nullopt;
    const auto mip_row=mip_cols*block.bytes;
    if (mip_rows>limit/mip_row || mip.depth>limit/(mip_row*mip_rows)) return std::nullopt;
    // Region columns/rows are bounded by the mip, and first addresses its
    // first selected word within a plane (slice/plane handling stays outside).
    return CompressedBlockBox{count(r.width,block.width)*block.bytes,count(r.height,block.height),
                              mip_row,mip_rows,mip_row*(r.y/block.height)+std::size_t(block.bytes)*(r.x/block.width)};
}

} // namespace ipa
