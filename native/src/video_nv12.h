#pragma once
#include "media_decoder.h"
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace ipa::video_nv12 {
struct Plane {
    uint32_t width,height,offset,pitch;
};
struct Planes { Plane y,uv; };

// Plane widths are in samples: one for Y, two for interleaved CbCr, of one byte or two.
// Caller owns a normal IOSurface description and checks the plane count.
inline Planes describe(const uint8_t* description) {
    const auto u32=[&](size_t at) {
        uint32_t v;
        std::memcpy(&v,description+at,4);
        return v;
    };
    const auto plane=[&](size_t at) {
        return Plane{u32(at),u32(at+4),u32(at+0xc),u32(at+0x10)};
    };
    return {plane(0x68),plane(0x68+0x80)};
}

inline bool write(const HostVideoDecoder::Frame& frame,uint8_t* base,uint64_t limit,Planes out,bool full_range) {
    const auto fits=[&](Plane p,uint64_t row_bytes) {
        const uint64_t offset=p.offset,pitch=p.pitch;
        return p.height && row_bytes<=pitch && offset<=limit && pitch*(p.height-1)+row_bytes<=limit-offset;
    };
    const uint64_t size=frame.sample,y_bytes=out.y.width*size,uv_bytes=uint64_t(out.uv.width)*2*size;
    if (!fits(out.y,y_bytes) || !fits(out.uv,uv_bytes)) return false;
    // Decoded frames may expose a smaller visible aperture than the
    // output pool. Only neutralize the uncovered *visible* samples of the
    // destination; never touch stride padding or the gap between planes.
    const auto copy_plane=[&](Plane p,uint64_t row_bytes,const uint8_t* source,uint64_t source_bytes,
                              uint32_t source_rows,uint8_t black) {
        const auto blank=[&](uint8_t* at,uint64_t n) {
            if (size==1) std::memset(at,black,n);
            else for (uint64_t i=0;i+1<n;i+=2) at[i]=0,at[i+1]=black; // ten bits in the upper part of 16
        };
        const auto copied=std::min(row_bytes,source_bytes);
        const auto rows=std::min(p.height,source_rows);
        if (copied==row_bytes && copied==p.pitch && copied==frame.stride && rows==p.height) {
            std::memcpy(base+p.offset,source,copied*rows);
            return;
        }
        for (uint32_t y=0;y<rows;++y) {
            auto* row=base+p.offset+uint64_t(p.pitch)*y;
            std::memcpy(row,source+uint64_t(frame.stride)*y,copied);
            if (copied<row_bytes) blank(row+copied,row_bytes-copied);
        }
        for (uint32_t y=rows;y<p.height;++y)
            blank(base+p.offset+uint64_t(p.pitch)*y,row_bytes);
    };
    copy_plane(out.y,y_bytes,frame.y_data(),frame.width*size,frame.height,full_range?0:16);
    copy_plane(out.uv,uv_bytes,frame.uv_data(),((uint64_t(frame.width)+1)&~uint64_t(1))*size,
               frame.height/2+(frame.height&1u),128);
    return true;
}
} // namespace ipa::video_nv12
