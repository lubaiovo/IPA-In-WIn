#include "metal_xr.h"
#include <array>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
struct Mode {
    const char* name;
    int rounding;
    unsigned former_quarter, former_three_quarters;
};
constexpr Mode modes[]{
    {"nearest",FE_TONEAREST,512,766}, {"down",FE_DOWNWARD,511,766},
    {"up",FE_UPWARD,512,767}, {"zero",FE_TOWARDZERO,511,766},
};
struct RoundingRestore { int previous; ~RoundingRestore(){std::fesetround(previous);} };

unsigned reference(std::uint16_t bits) {
    const unsigned exponent=(bits>>10)&31u, fraction=bits&1023u;
    if(exponent==31) return fraction?384u : (bits&0x8000u)?0u:1023u;
    // Completely exact dyadic computation for every finite half. floor is
    // independent of the ambient direction, unlike the former nearbyint.
    const double magnitude=std::ldexp(double(fraction+(exponent?1024u:0u)),
                                      exponent?int(exponent)-25:-24);
    const double code=384.0+((bits&0x8000u)?-magnitude:magnitude)*510.0;
    if(code<=0.0) return 0;
    if(code>=1023.0) return 1023;
    const auto lower=static_cast<unsigned>(std::floor(code));
    const double distance=code-double(lower);
    return lower+(distance>0.5 || (distance==0.5 && (lower&1u)));
}

int exercise(const Mode& mode) {
    const RoundingRestore restore{std::fegetround()};
    if(restore.previous<0 || std::fesetround(mode.rounding)!=0 || std::fegetround()!=mode.rounding) return 5;
    volatile double half_a=511.5, half_b=766.5;
    const auto former_a=unsigned(std::nearbyint(half_a)), former_b=unsigned(std::nearbyint(half_b));
    if(former_a!=mode.former_quarter || former_b!=mode.former_three_quarters) return 6;
    std::printf("metal-xr-rounding-cpu: mode=%s ambient_former_ties=%u,%u\n",mode.name,former_a,former_b);
    const std::array<std::array<std::uint16_t,4>,2> anchors{{
        {0x3400,0x3a00,0x0000,0x3c00},{0x7e00,0x7c00,0xfc00,0x0000}
    }};
    constexpr std::uint32_t sentinel=0xdeadbeefu;
    std::array<std::uint32_t,4> anchor_words{sentinel,sentinel,sentinel,sentinel};
    // First use of the static lookup in this fresh process.
    ipa::xr_pack(reinterpret_cast<const std::uint8_t*>(anchors.data()),
                 reinterpret_cast<std::uint8_t*>(anchor_words.data()+1),anchors.size(),nullptr);
    if(anchor_words.front()!=sentinel || anchor_words.back()!=sentinel) return 7;
    if(anchor_words[1]!=0x200bf980u || anchor_words[2]!=0x180ffc00u) {
        std::printf("metal-xr-rounding-cpu: RGB GOLD MISMATCH first=%08x special=%08x\n",
                    unsigned(anchor_words[1]),unsigned(anchor_words[2]));
        return 4;
    }

    constexpr unsigned count=65536;
    using Texel=std::array<std::uint16_t,4>;
    static_assert(sizeof(Texel)==8);
    std::vector<Texel> texels(count+2,Texel{0xa711,0xa722,0xa733,0xa744});
    for(unsigned i=0;i<count;++i) {
        texels[i+1]={std::uint16_t(i),std::uint16_t(i^0x8000u),std::uint16_t(i^0xfd41u),std::uint16_t(i)};
    }
    const auto original=texels;
    std::vector<std::uint32_t> packed(count+2,sentinel);
    ipa::xr_pack(reinterpret_cast<const std::uint8_t*>(texels.data()+1),
                 reinterpret_cast<std::uint8_t*>(packed.data()+1),count,nullptr);
    if(packed.front()!=sentinel || packed.back()!=sentinel || texels!=original) return 8;
    for(unsigned i=0;i<count;++i) {
        const auto& t=original[i+1];
        const std::uint32_t expected=reference(t[2]) | reference(t[1])<<10 | reference(t[0])<<20;
        if(packed[i+1]!=expected) {
            std::printf("metal-xr-rounding-cpu: RGB mismatch index=%u expected=%08x actual=%08x\n",
                        i,unsigned(expected),unsigned(packed[i+1]));
            return 9;
        }
    }
    if(std::fegetround()!=mode.rounding) return 10;
    std::printf("metal-xr-rounding-cpu: packed_texels=%u checked_rgb_codes=%u hard_words=2 guards=1\n",count,count*3);
    return 0;
}

int exercise_unpack(const Mode& mode) {
    const RoundingRestore restore{std::fegetround()};
    if(restore.previous<0 || std::fesetround(mode.rounding)!=0 || std::fegetround()!=mode.rounding) return 5;
    volatile double old_tie=511.5;
    const auto effective=unsigned(std::nearbyint(old_tie));
    if(effective!=mode.former_quarter) return 6;
    std::printf("metal-xr-unpack-rounding-cpu: mode=%s ambient_control=%u\n",mode.name,effective);

    using Texel=std::array<std::uint16_t,4>;
    static_assert(sizeof(Texel)==8);
    constexpr auto rgb=[](unsigned r,unsigned g,unsigned b){return std::uint32_t((r<<20)|(g<<10)|b);};
    constexpr Texel sentinel{0xa711,0xa722,0xa733,0xa744};
    const std::array<std::uint32_t,3> gold_words{rgb(0,385,684),rgb(383,384,1023),rgb(639,894,386)};
    constexpr std::array<Texel,3> gold{{
        {0xba06,0x1804,0x38b5,0x3c00},
        {0x9804,0x0000,0x3d03,0x3c00},
        {0x3800,0x3c00,0x1c04,0x3c00},
    }};
    std::array<Texel,5> anchors{sentinel,sentinel,sentinel,sentinel,sentinel};
    // First-ever unpack call in this probe process; opaque row gives hard alpha 1.
    ipa::xr_unpack(reinterpret_cast<const std::uint8_t*>(gold_words.data()),
                   reinterpret_cast<std::uint8_t*>(anchors.data()+1),gold_words.size(),nullptr);
    if(anchors.front()!=sentinel || anchors.back()!=sentinel) return 7;
    if(!std::equal(gold.begin(),gold.end(),anchors.begin()+1)) {
        std::printf("metal-xr-unpack-rounding-cpu: HALF GOLD MISMATCH first=%04x,%04x,%04x,%04x\n",
                    unsigned(anchors[1][0]),unsigned(anchors[1][1]),unsigned(anchors[1][2]),unsigned(anchors[1][3]));
        return 4;
    }

    // Independent oracle: walk the positive binary16 codebook by successive
    // ULP distances, then choose the closest member after exact cross multiplication.
    // No rational normalization from production is used.
    constexpr unsigned count=1024;
    std::vector<std::uint64_t> grid(0x4000);
    for(unsigned i=1;i<grid.size();++i) {
        const unsigned previous_exp=(i-1)>>10;
        grid[i]=grid[i-1] + (std::uint64_t{510} << (previous_exp?previous_exp-1:0));
    }
    const auto expected=[&](unsigned code) {
        const int c=int(code)-384;
        const auto target=std::uint64_t(c<0?-c:c)<<24;
        const auto candidate=std::lower_bound(grid.begin(),grid.end(),target);
        if(candidate==grid.end()) throw std::logic_error("valid opaque code outside the oracle grid");
        unsigned index=unsigned(candidate-grid.begin());
        if(index!=0) {
            const auto lower=target-grid[index-1], upper=grid[index]-target;
            if(lower<upper || (lower==upper && (index&1u))) --index;
        }
        return std::uint16_t(index | (c<0?0x8000u:0u));
    };
    auto source=std::vector<std::uint32_t>(count+2,0xaaaaaaaa);
    for(unsigned i=0;i<count;++i) source[i+1]=rgb(i,i^0x355u,i^0x296u);
    const auto old=source;
    auto expanded=std::vector<Texel>(count+2,sentinel);
    ipa::xr_unpack(reinterpret_cast<const std::uint8_t*>(source.data()+1),
                   reinterpret_cast<std::uint8_t*>(expanded.data()+1),count,nullptr);
    if(source!=old || expanded.front()!=sentinel || expanded.back()!=sentinel) return 8;
    for(unsigned i=0;i<count;++i) {
        const Texel want{expected(i),expected(i^0x355u),expected(i^0x296u),0x3c00};
        if(expanded[i+1]!=want) return 9;
    }
    std::vector<std::uint32_t> roundtrip(count+2,0xaaaaaaaa);
    ipa::xr_pack(reinterpret_cast<const std::uint8_t*>(expanded.data()+1),
                 reinterpret_cast<std::uint8_t*>(roundtrip.data()+1),count,nullptr);
    if(roundtrip!=source || std::fegetround()!=mode.rounding) return 10;
    std::printf("metal-xr-unpack-rounding-cpu: unpacked_texels=%u rgb_halves=%u opaque_alphas=%u hard_texels=3 roundtrip=%u guards=1\n",
                count,3*count,count,count);
    return 0;
}

unsigned alpha_nearest_reference(std::uint16_t h) {
    const unsigned e=(h>>10)&31u, fraction=h&1023u;
    if((h&0x8000u) || (e==31 && fraction)) return 0;
    if(e==31) return 255;
    const double code=255.0*std::ldexp(double(fraction+(e?1024u:0u)),e?int(e)-25:-24);
    if(code>=255.0) return 255;
    const unsigned low=unsigned(std::floor(code));
    const double distance=code-double(low);
    return low+(distance>.5 || (distance==.5 && (low&1u)));
}

bool alpha_mode_control(const Mode& mode,const char* direction) {
    if(std::fesetround(mode.rounding)!=0 || std::fegetround()!=mode.rounding) return false;
    volatile double control=511.5;
    const auto effective=unsigned(std::nearbyint(control));
    if(effective!=mode.former_quarter) return false;
    std::printf("metal-xr-alpha-cpu: direction=%s mode=%s ambient_control=%u\n",direction,mode.name,effective);
    return true;
}

int exercise_alpha_pack(const Mode& mode) {
    const RoundingRestore restore{std::fegetround()};
    if(restore.previous<0 || !alpha_mode_control(mode,"pack")) return 5;
    using Texel=std::array<std::uint16_t,4>;
    static_assert(sizeof(Texel)==8);
    constexpr unsigned count=65536;
    constexpr std::uint32_t mark=0xdeadbeefu, rgb_word=0x200bf980u;
    constexpr std::uint8_t alpha_mark=0xa7;
    const std::array<std::uint16_t,11> bits{0,0x3800,0x3a00,0xfc00,0x7c00,0x7e00,0xfe00,0x1804,0x1805,0x3bfb,0x3bfc};
    const std::array<std::uint8_t,11> gold{0,128,191,0,255,0,0,0,1,254,255};
    std::array<Texel,11> source{};
    for(unsigned i=0;i<bits.size();++i) source[i]={0x3400,0x3a00,0,bits[i]};
    std::array<std::uint32_t,13> words{};
    std::array<std::uint8_t,13> bytes{};
    words.fill(mark); bytes.fill(alpha_mark);
    ipa::xr_pack(reinterpret_cast<const std::uint8_t*>(source.data()),
                 reinterpret_cast<std::uint8_t*>(words.data()+1),bits.size(),bytes.data()+1);
    if(words.front()!=mark || words.back()!=mark || bytes.front()!=alpha_mark || bytes.back()!=alpha_mark ||
       !std::all_of(words.begin()+1,words.end()-1,[](auto word){return word==rgb_word;})) return 7;
    if(!std::equal(gold.begin(),gold.end(),bytes.begin()+1)) {
        std::printf("metal-xr-alpha-cpu: ALPHA GOLD MISMATCH pack half=%u three_quarter=%u below_one=%u\n",
                    unsigned(bytes[2]),unsigned(bytes[3]),unsigned(bytes[8]));
        return 4;
    }

    const Texel guard{0x7a01,0x7a02,0x7a03,0x7a04};
    auto texels=std::vector<Texel>(count+2,guard);
    for(unsigned i=0;i<count;++i) texels[i+1]={0x3400,0x3a00,0,std::uint16_t(i)};
    const auto original=texels;
    auto packed=std::vector<std::uint32_t>(count+2,mark);
    auto alpha=std::vector<std::uint8_t>(count+2,alpha_mark);
    ipa::xr_pack(reinterpret_cast<const std::uint8_t*>(texels.data()+1),
                 reinterpret_cast<std::uint8_t*>(packed.data()+1),count,alpha.data()+1);
    if(texels!=original || packed.front()!=mark || packed.back()!=mark ||
       alpha.front()!=alpha_mark || alpha.back()!=alpha_mark) return 8;
    for(unsigned i=0;i<count;++i) if(packed[i+1]!=rgb_word ||
       alpha[i+1]!=alpha_nearest_reference(std::uint16_t(i))) return 9;
    if(std::fegetround()!=mode.rounding) return 10;
    std::printf("metal-xr-alpha-cpu: packed_alphas=%u opaque_rgb_words=%u hard_alphas=11 guards=1\n",count,count);
    return 0;
}

int exercise_alpha_unpack(const Mode& mode) {
    const RoundingRestore restore{std::fegetround()};
    if(restore.previous<0 || !alpha_mode_control(mode,"unpack")) return 5;
    using Texel=std::array<std::uint16_t,4>;
    static_assert(sizeof(Texel)==8);
    constexpr unsigned count=256;
    constexpr std::uint32_t rgb_word=(385u<<10)|684u;
    constexpr Texel mark{0x7a01,0x7a02,0x7a03,0x7a04};
    constexpr std::uint8_t alpha_mark=0xa7;
    const std::array<std::uint8_t,7> alpha_ids{0,1,127,128,150,254,255};
    const std::array<std::uint16_t,7> gold{0x0000,0x1c04,0x37f8,0x3804,0x38b5,0x3bf8,0x3c00};
    std::array<std::uint32_t,7> rgb{};
    rgb.fill(rgb_word);
    std::array<Texel,9> out{};
    out.fill(mark);
    ipa::xr_unpack(reinterpret_cast<const std::uint8_t*>(rgb.data()),
                   reinterpret_cast<std::uint8_t*>(out.data()+1),alpha_ids.size(),alpha_ids.data());
    if(out.front()!=mark || out.back()!=mark) return 7;
    bool exact=true;
    for(unsigned i=0;i<gold.size();++i) {
        const auto& got=out[i+1];
        if(got[0]!=0xba06 || got[1]!=0x1804 || got[2]!=0x38b5) return 7;
        exact=exact && got[3]==gold[i];
    }
    if(!exact) {
        std::printf("metal-xr-alpha-cpu: ALPHA GOLD MISMATCH unpack one=%04x half_floor=%04x middle=%04x\n",
                    unsigned(out[2][3]),unsigned(out[3][3]),unsigned(out[5][3]));
        return 4;
    }

    // An independent nearest-neighbor oracle on the binary16 lattice.
    std::vector<std::uint64_t> grid(0x3c01);
    for(unsigned i=1;i<grid.size();++i) {
        const auto e=(i-1)>>10;
        grid[i]=grid[i-1]+(std::uint64_t{255}<<(e?e-1:0));
    }
    auto plane=std::vector<std::uint8_t>(count+2,alpha_mark);
    for(unsigned i=0;i<count;++i) plane[i+1]=std::uint8_t(i);
    const auto original=plane;
    auto data=std::vector<std::uint32_t>(count,rgb_word);
    auto texels=std::vector<Texel>(count+2,mark);
    ipa::xr_unpack(reinterpret_cast<const std::uint8_t*>(data.data()),
                   reinterpret_cast<std::uint8_t*>(texels.data()+1),count,plane.data()+1);
    if(plane!=original || texels.front()!=mark || texels.back()!=mark ||
       !std::all_of(data.begin(),data.end(),[](auto word){return word==rgb_word;})) return 8;
    for(unsigned i=0;i<count;++i) {
        const auto axis=std::uint64_t(i)<<24;
        const auto up=std::lower_bound(grid.begin(),grid.end(),axis);
        if(up==grid.end()) return 9;
        auto index=unsigned(up-grid.begin());
        if(index) {
            const auto lower=axis-grid[index-1], upper=grid[index]-axis;
            if(lower<upper || (lower==upper && (index&1))) --index;
        }
        if(texels[i+1]!=Texel{0xba06,0x1804,0x38b5,std::uint16_t(index)}) return 9;
    }
    auto packed=std::vector<std::uint32_t>(count,0xdeadbeefu);
    auto roundtrip=std::vector<std::uint8_t>(count+2,alpha_mark);
    ipa::xr_pack(reinterpret_cast<const std::uint8_t*>(texels.data()+1),
                 reinterpret_cast<std::uint8_t*>(packed.data()),count,roundtrip.data()+1);
    if(packed!=data || roundtrip!=original || std::fegetround()!=mode.rounding) return 10;
    std::printf("metal-xr-alpha-cpu: unpacked_alphas=%u unchanged_rgb_texels=%u hard_alphas=7 roundtrip=%u guards=1\n",
                count,count,count);
    return 0;
}
}

int main(int argc,char** argv) {
    static_assert(std::numeric_limits<double>::is_iec559);
    if(argc!=2 && argc!=3) return 3;
    const std::string_view selector=argc==3?argv[1]:"";
    for(const auto& mode:modes) if(std::string_view(argv[argc-1])==mode.name) {
        if(argc==2) return exercise(mode);
        if(selector=="--unpack") return exercise_unpack(mode);
        if(selector=="--alpha-pack") return exercise_alpha_pack(mode);
        if(selector=="--alpha-unpack") return exercise_alpha_unpack(mode);
    }
    return 3;
}
