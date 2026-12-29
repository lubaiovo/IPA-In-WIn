// Pure compressed-block subrectangle geometry plus owned byte stripes.
#include "compressed_block_geometry.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
using ipa::CompressedBlockBox;
using ipa::CompressedBlockShape;
using ipa::CompressedBox;
using ipa::CompressedMipExtent;
using Bytes=std::vector<std::uint8_t>;

void require(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}

bool same(CompressedBlockBox a,CompressedBlockBox b) {
    return a.row_bytes==b.row_bytes && a.rows==b.rows && a.mip_row_bytes==b.mip_row_bytes &&
           a.mip_rows==b.mip_rows && a.first==b.first;
}

Bytes stripe_ids(const CompressedBlockBox& got,CompressedBox area,CompressedBlockShape block,
                 CompressedMipExtent mip) {
    const auto plane=got.mip_row_bytes*got.mip_rows;
    Bytes owned(plane*mip.depth);
    for (std::size_t word=0;word<owned.size()/block.bytes;++word)
        for (unsigned i=0;i<block.bytes;++i) owned[word*block.bytes+i]=std::uint8_t(word+i);
    Bytes ids;
    for (std::uint32_t z=0;z<area.depth;++z) for (std::size_t y=0;y<got.rows;++y) {
        const auto at=plane*(area.z+z)+got.first+y*got.mip_row_bytes;
        require(at<=owned.size() && got.row_bytes<=owned.size()-at,"stripe escaped owned plane");
        for (std::size_t byte=0;byte<got.row_bytes;byte+=block.bytes) {
            const auto id=owned[at+byte];
            for (unsigned i=0;i<block.bytes;++i)
                require(owned[at+byte+i]==std::uint8_t(id+i),"selected bytes did not contain a complete block");
            ids.push_back(id);
        }
    }
    return ids;
}

void hard_cases() {
    struct Case { CompressedMipExtent mip; CompressedBox box; CompressedBlockShape block;
                  CompressedBlockBox want; Bytes ids; };
    const Case cases[]={
        {{13,9,3},{5,4,2,8,5,1},{5,4,16},{32,2,48,3,64},{22,23,25,26}},
        {{7,5,1},{4,4,0,3,1,1},{4,4,8},{8,1,16,2,24},{3}},
        {{7,5,1},{4,4,0,3,1,1},{4,4,16},{16,1,32,2,48},{3}},
        {{16,12,1},{4,0,0,8,8,1},{4,4,16},{32,2,64,3,16},{1,2,5,6}},
        {{13,9,3},{5,0,0,5,4,2},{5,4,16},{16,1,48,3,16},{1,10}},
        {{1,1,1},{0,0,0,1,1,1},{12,12,16},{16,1,16,1,0},{0}}
    };
    for (const auto& c:cases) {
        const auto got=ipa::compressed_block_box(c.mip,c.box,c.block);
        require(got && same(*got,c.want),"static compressed block layout");
        require(stripe_ids(*got,c.box,c.block,c.mip)==c.ids,"wrong authored block stripes");
    }
}

unsigned rejection_cases() {
    constexpr CompressedMipExtent mip{13,9,3};
    constexpr CompressedBlockShape block{5,4,16};
    constexpr std::array<CompressedBox,10> bad{{
        {0,0,0,0,4,1},{0,0,0,5,0,1},{0,0,0,5,4,0},
        {1,0,0,5,4,1},{0,2,0,5,4,1},{0,0,0,8,4,1},
        {0,0,0,5,5,1},{10,4,2,4,5,1},{5,8,0,8,2,1},{0,0,3,5,4,1}
    }};
    for (const auto box:bad) require(!ipa::compressed_block_box(mip,box,block),"invalid block region accepted");
    require(!ipa::compressed_block_box(mip,{0,0,0,5,4,1},{0,4,16}),"invalid block geometry accepted");
    constexpr auto limit=(std::numeric_limits<std::uint32_t>::max)();
    require(!ipa::compressed_block_box({limit,limit,2},{0,0,0,1,1,1},{1,1,16}),
            "unrepresentable mip byte layout");
    return 12;
}

std::size_t oracle_count(unsigned n,unsigned stride) {
    std::size_t count=0;
    for (unsigned x=0;x<n;x+=stride) ++count;
    return count;
}

std::size_t compare_small() {
    constexpr std::array<CompressedBlockShape,3> shapes{{{4,4,8},{5,4,16},{8,6,16}}};
    std::size_t cases=0,accepted=0;
    for (auto s:shapes) for (unsigned w=1;w<=17;++w) for (unsigned h=1;h<=13;++h)
        for (unsigned x=0;x<w;x+=s.width) for (unsigned y=0;y<h;y+=s.height)
            for (unsigned nw=1;nw<=w-x;++nw) for (unsigned nh=1;nh<=h-y;++nh) {
                const auto result=ipa::compressed_block_box({w,h,2},{x,y,1,nw,nh,1},s);
                const bool can_end=(x+nw==w || (x+nw)%s.width==0) &&
                                   (y+nh==h || (y+nh)%s.height==0);
                require(bool(result)==can_end,"mip-tail block clipping policy changed");
                if (result) {
                    const auto mip_row=oracle_count(w,s.width)*s.bytes;
                    const auto row=oracle_count(nw,s.width)*s.bytes;
                    const auto rows=oracle_count(nh,s.height);
                    require(same(*result,{row,rows,mip_row,oracle_count(h,s.height),
                                          (y/s.height)*mip_row+(x/s.width)*s.bytes}),"independent block-rounding mismatch");
                    ++accepted;
                }
                ++cases;
            }
    require(accepted>100 && accepted<cases,"insufficient synthetic subrectangles");
    return cases;
}
} // namespace

int main() {
    try {
        hard_cases();
        const auto fail=rejection_cases();
        const auto n=compare_small();
        std::printf("compressed-box-cpu: hard_layouts=6 exact_stripes=6 rejected=%u small_rectangles=%zu\n",fail,n);
        std::puts("compressed-box-cpu: pure metadata and owned bytes only; no guest, GPU, or transfer execution");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"compressed-box-cpu: %s\n",e.what());
        return 1;
    }
}
