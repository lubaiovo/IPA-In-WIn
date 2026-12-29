// CPU-only experiment for ordinary signed EAC. Candidate is a frozen
// copy of the production wrapper with one conditional change below.
#include "etc.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace s332_candidate {
void decode_etc(std::uint32_t,unsigned,unsigned,const std::uint8_t*,std::uint8_t*);
}
namespace {
using Bytes=std::vector<std::uint8_t>;
using Decoder=void (*)(std::uint32_t,unsigned,unsigned,const std::uint8_t*,std::uint8_t*);
using Clock=std::chrono::steady_clock;

void require(bool yes,const char* why) {
    if (!yes) throw std::runtime_error(why);
}

enum class Mix { legal, rare, mixed, stress };
struct Case {
    const char* name;
    std::uint32_t tag;
    unsigned w,h;
    Mix mix;
    unsigned iterations;
};
struct Stream {
    Case c;
    unsigned block_bytes,texel_bytes;
    Bytes blocks;
    std::vector<std::uint32_t> a,b;
    std::size_t out_bytes, normalized_blocks=0;
    Stream(Case pick)
        : c(pick),block_bytes(c.tag==172?8u:16u),texel_bytes(c.tag==172?2u:4u),
          out_bytes(std::size_t(c.w)*c.h*texel_bytes) {
        const auto count=((c.w+3)/4)*((c.h+3)/4);
        blocks.resize(count*block_bytes);
        a.resize((out_bytes+32+3)/4);
        b=a;
        std::uint32_t state=0xee947cc1u;
        for (unsigned p=0;p<count;++p) {
            for (unsigned k=0;k<block_bytes;++k) {
                state^=state<<13; state^=state>>17; state^=state<<5;
                blocks[p*block_bytes+k]=std::uint8_t(state>>24);
            }
            bool touched=false;
            for (unsigned lane=0;lane<block_bytes;lane+=8) {
                auto& base=blocks[p*block_bytes+lane];
                if (base==0x80) base=0x81;
                const auto pair=lane/8;
                const bool selected=block_bytes==8 || (p/2)%3==2 || (p/2)%3==pair;
                const bool inject=(c.mix==Mix::rare && ((p+11*pair)%113==0 || p%997==0)) ||
                                  (c.mix==Mix::mixed && p%2==0 && selected) ||
                                  c.mix==Mix::stress;
                if (inject) { base=0x80; touched=true; }
            }
            if (touched) ++normalized_blocks;
        }
    }
    std::uint8_t* bytes(std::vector<std::uint32_t>& v) { return reinterpret_cast<std::uint8_t*>(v.data()); }
    void verify() {
        const auto saved=blocks;
        std::fill_n(bytes(a),out_bytes+32,std::uint8_t{0x1d});
        std::fill_n(bytes(b),out_bytes+32,std::uint8_t{0x1d});
        ipa::decode_etc(c.tag,c.w,c.h,blocks.data(),bytes(a)+16);
        s332_candidate::decode_etc(c.tag,c.w,c.h,blocks.data(),bytes(b)+16);
        require(std::equal(bytes(a),bytes(a)+out_bytes+32,bytes(b)) && blocks==saved,
                "signed ETC candidate output or source differs");
        require(std::all_of(bytes(b),bytes(b)+16,[](auto v){return v==0x1d;}) &&
                std::all_of(bytes(b)+16+out_bytes,bytes(b)+32+out_bytes,[](auto v){return v==0x1d;}),
                "signed ETC probe modified a guard");
    }
    double measure(Decoder fn) {
        const auto start=Clock::now();
        for (unsigned i=0;i<c.iterations;++i) {
            fn(c.tag,c.w,c.h,blocks.data(),bytes(a)+16);
            std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        return std::chrono::duration<double,std::micro>(Clock::now()-start).count()/c.iterations;
    }
};

constexpr std::size_t pairs=41;
double median(std::array<double,pairs> v) { std::sort(v.begin(),v.end()); return v[v.size()/2]; }

void time_case(Case c) {
    Stream specimen(c);
    specimen.verify();
    (void)specimen.measure(ipa::decode_etc);
    (void)specimen.measure(s332_candidate::decode_etc);
    std::array<double,pairs> old{},next{},ratios{};
    unsigned wins=0;
    for (std::size_t p=0;p<pairs;++p) {
        if (p%2==0) {
            old[p]=specimen.measure(ipa::decode_etc); next[p]=specimen.measure(s332_candidate::decode_etc);
        } else {
            next[p]=specimen.measure(s332_candidate::decode_etc); old[p]=specimen.measure(ipa::decode_etc);
        }
        require(old[p]>0 && next[p]>0,"did not measure an elapsed CPU period");
        ratios[p]=next[p]/old[p];
        wins+=next[p]<old[p];
    }
    std::printf("etc-sign-copy: case=%s blocks=%zu reserved=%zu pairs=41 old_us=%.4f new_us=%.4f ratio=%.6f wins=%u\n",
                c.name,specimen.blocks.size()/specimen.block_bytes,specimen.normalized_blocks,median(old),median(next),
                median(ratios),wins);
    for (std::size_t i=0;i<pairs;++i)
        std::printf("etc-sign-pair: case=%s pair=%zu old_us=%.4f new_us=%.4f\n",c.name,i,old[i],next[i]);
}
} // namespace

int main() {
    try {
        Stream({"odd-R",172,9,5,Mix::mixed,1}).verify();
        Stream({"odd-RG",176,7,9,Mix::mixed,1}).verify();
        Stream({"one-pixel",176,1,1,Mix::rare,1}).verify();
        std::puts("etc-sign-copy: edge_guards=3 active_cases=5 candidate_only=1 no_device_or_fps=1");
        time_case({"r-legal",172,768,512,Mix::legal,3});
        time_case({"rg-legal",176,768,512,Mix::legal,3});
        time_case({"rg-rare",176,768,512,Mix::rare,3});
        time_case({"rg-mixed",176,768,512,Mix::mixed,3});
        time_case({"rg-all-reserved",176,768,512,Mix::stress,3});
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"etc signed copy experiment: %s\n",e.what());
        return 1;
    }
}

// Frozen production source with a private namespace and one guarded copy.
#include "etc.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <detex.h>

namespace s332_candidate {
using ipa::EtcFormat;
std::optional<EtcFormat> etc_format(uint32_t format) {
    switch (format) { // MTLPixelFormat.h, all ETC2 and EAC blocks cover 4x4 texels
    case 170: case 172: return EtcFormat{8, 2};
    case 174: case 176: case 178: case 179: return EtcFormat{16, 4};
    case 180: case 181: case 182: case 183: return EtcFormat{8, 4};
    default: return {};
    }
}

void decode_etc(uint32_t format, unsigned width, unsigned height, const uint8_t* blocks, uint8_t* pixels) {
    const auto layout = etc_format(format).value();
    auto decoder = detexDecompressBlockETC2;
    switch (format) {
    case 170: decoder = detexDecompressBlockEAC_R11; break;
    case 172: decoder = detexDecompressBlockEAC_SIGNED_R11; break;
    case 174: decoder = detexDecompressBlockEAC_RG11; break;
    case 176: decoder = detexDecompressBlockEAC_SIGNED_RG11; break;
    case 178: case 179: decoder = detexDecompressBlockETC2_EAC; break;
    case 182: case 183: decoder = detexDecompressBlockETC2_PUNCHTHROUGH; break;
    }
    for (unsigned y = 0; y < height; y += 4) {
        for (unsigned x = 0; x < width; x += 4, blocks += layout.block_bytes) {
            alignas(8) uint8_t decoded[64];
            uint8_t signed_block[16];
            const uint8_t* input = blocks;
            if ((format == 172 || format == 176) &&
                (blocks[0] == 0x80 || (format == 176 && blocks[8] == 0x80))) {
                // OpenGL ES 3.0 Appendix C: decode the reserved signed base
                // -128 as -127. detex otherwise rejects that block.
                std::memcpy(signed_block, blocks, layout.block_bytes);
                for (unsigned i = 0; i < layout.block_bytes; i += 8)
                    if (signed_block[i] == 0x80) signed_block[i] = 0x81;
                input = signed_block;
            }
            if (!decoder(input, DETEX_MODE_MASK_ALL, 0, decoded))
                throw std::invalid_argument("Metal ETC2/EAC block decode failed");
            for (unsigned row = 0; row < std::min(4u, height - y); ++row)
                std::memcpy(pixels + (size_t(y + row) * width + x) * layout.texel_bytes,
                            decoded + 4 * row * layout.texel_bytes, std::min(4u, width - x) * layout.texel_bytes);
        }
    }
}
}
