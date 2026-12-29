#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace ipa {

// Byte-only capture row plan. D3D objects, mapping and sample ROI lifetime
// remain with the adapter; only the active bytes of each row are required.
class PackedCaptureRows {
    std::size_t row_bytes_, row_pitch_, rows_, packed_bytes_;
    PackedCaptureRows(std::size_t row_bytes,std::size_t row_pitch,std::size_t rows,
                      std::size_t packed_bytes) noexcept
        : row_bytes_(row_bytes), row_pitch_(row_pitch), rows_(rows), packed_bytes_(packed_bytes) {}
public:
    static PackedCaptureRows checked(std::uint64_t width,std::uint64_t height,std::size_t pixel_bytes,
                                     std::uint64_t pitch,std::uint64_t source_bytes,
                                     std::uint64_t zero_offset=0) {
        constexpr std::uint64_t limit=(std::numeric_limits<std::size_t>::max)();
        if (!width || !height || !pixel_bytes || width>limit/pixel_bytes)
            throw std::invalid_argument("invalid packed capture row width");
        const std::uint64_t row=width*pixel_bytes;
        // Keep the last row's active bytes, not an assumed trailing stride.
        // Division also avoids overflow before any pointer arithmetic.
        if (zero_offset!=0 || pitch<row || pitch>limit || source_bytes>limit || height>limit/row ||
            source_bytes<row || height-1>(source_bytes-row)/pitch)
            throw std::invalid_argument("invalid mapped capture row layout");
        return PackedCaptureRows(std::size_t(row),std::size_t(pitch),std::size_t(height),std::size_t(row*height));
    }

    std::size_t packed_bytes() const noexcept { return packed_bytes_; }

    // The caller allocates packed_bytes() and maps the validated source
    // extent, with disjoint ownership. No allocation or exception after Map.
    void copy_to(std::uint8_t* packed,const std::uint8_t* source) const noexcept {
        for (std::size_t y=0;y<rows_;++y)
            std::memcpy(packed+y*row_bytes_,source+y*row_pitch_,row_bytes_);
    }
};

} // namespace ipa
