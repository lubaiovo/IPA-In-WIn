#include "pvrtc_decode.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using U=std::uint32_t;
using Byte=std::uint8_t;
using Bytes=std::vector<Byte>;
struct Size {U w,h;};
constexpr std::size_t guard=16;
void require(bool yes,const char* text) {if(!yes) throw std::runtime_error(text);}

// Equivalent independent bit placement: low columns have Y first and X second,
// then untouched bits of the longer word-grid axis.
constexpr U address(U cols,U rows,U x,U y) {
    const U narrow=std::min(cols,rows), bits=std::bit_width(narrow)-1;
    U result=((cols>rows?x:y)>>bits)<<(2*bits);
    for (U i=0;i<bits;++i) {
        result|=((y>>i)&1u)<<(2*i);
        result|=((x>>i)&1u)<<(2*i+1);
    }
    return result;
}
static_assert(address(4,4,1,0)==2 && address(4,4,0,1)==1);
static_assert(address(8,4,4,0)==16 && address(4,8,0,4)==16 && address(8,4,7,3)==31);

struct Guarded {
    std::vector<U> words;
    std::span<Byte> data;
    explicit Guarded(std::size_t bytes) : words((bytes+2*guard)/sizeof(U)),
        data(reinterpret_cast<Byte*>(words.data()),bytes+2*guard) {
        std::fill(data.begin(),data.end(),Byte(0xa7));
    }
    std::span<Byte> active(){return data.subspan(guard,data.size()-2*guard);}
    void guards() const {
        require(std::all_of(data.begin(),data.begin()+guard,[](Byte b){return b==0xa7;}) &&
                std::all_of(data.end()-guard,data.end(),[](Byte b){return b==0xa7;}),"owned buffer bounds changed");
    }
};

U color(U cols,U rows,U x,U y) {
    // Legal mode-zero words. Both color endpoints agree within each word,
    // but not with the adjacent words; one red endpoint is nonopaque.
    if (x==0 && y==0) return 0x3f003f00u;
    if (x==cols-1 && y==0) return 0x801f801eu;
    if (x==0 && y==rows-1) return 0xfffffffEu;
    if (x==cols/2 && y==rows/2) return 0xfc00fc00u;
    return 0x83e083e0u;
}

void generate_words(std::span<Byte> data,U cols,U rows,U shift_x,U shift_y) {
    std::vector<bool> seen(cols*rows);
    for (U y=0;y<rows;++y) for (U x=0;x<cols;++x) {
        const auto where=address(cols,rows,(x+shift_x)%cols,(y+shift_y)%rows);
        require(where<seen.size() && !seen[where],"word index is a permutation of the full grid");
        seen[where]=true;
        const U word=color(cols,rows,x,y);
        for(U i=0;i<4;++i) {
            data[where*8+i]=0;
            data[where*8+i+4]=Byte(word>>(8*i));
        }
    }
    require(std::all_of(seen.begin(),seen.end(),[](bool b){return b;}),"generated stream is complete");
}
Bytes decode_stream(U format,Size s,Guarded& input) {
    const auto plan=ipa::pvrtc_mip_layout(format,s.w,s.h);
    Guarded output(plan.rgba_bytes);
    const auto preserved=input.words;
    ipa::decode_pvrtc_mip(format,s.w,s.h,input.active(),output.active());
    require(input.words==preserved,"named CPU decode must not change input");
    input.guards(); output.guards();
    const auto decoded=output.active();
    return Bytes(decoded.begin(),decoded.end());
}

Bytes decode(U format,Size s,U shift_x,U shift_y) {
    const U word_w=(format&2u)==0?8u:4u;
    const U cols=s.w/word_w,rows=s.h/4;
    const auto plan=ipa::pvrtc_mip_layout(format,s.w,s.h);
    require(s.w>=(word_w==8?16u:8u) && s.h>=8 && plan.compressed_bytes==cols*rows*8 &&
            plan.rgba_bytes==s.w*s.h*4,"positive full physical word topology");
    Guarded input(plan.compressed_bytes);
    generate_words(input.active(),cols,rows,shift_x,shift_y);
    return decode_stream(format,s,input);
}

int verify_logical_crop() {
    unsigned checks=0,pixels=0,both=0,width=0,height=0,extended=0,distinguishable=0,centers=0;
    for(U id=160;id<168;++id) {
        const U min_w=(id&2u)==0?16u:8u, min_h=8u, word_w=min_w/2;
        const Size logicals[]{{1,1},{1,4},{min_w/2,1},{min_w/2,4},
                              {min_w,4},{min_w/2,min_h},{min_w/2,2*min_h},{2*min_w,4}};
        for(const auto s:logicals) {
            const Size physical{std::max(s.w,min_w),std::max(s.h,min_h)};
            const auto plan=ipa::pvrtc_mip_layout(id,s.w,s.h);
            const U cols=physical.w/word_w, rows=physical.h/4;
            require(plan.compressed_bytes==cols*rows*8 && plan.rgba_bytes==s.w*s.h*4,
                    "logical packed range and physical word grid");
            Guarded stream(plan.compressed_bytes);
            generate_words(stream.active(),cols,rows,0,0);
            // Decode the *same* unchanged input buffer into independent exact
            // output spans: once full-size, once with a legal logical crop.
            const auto full=decode_stream(id,physical,stream);
            const auto a=decode_stream(id,s,stream);
            for(U y=0;y<s.h;++y) {
                const U start=y*physical.w*4;
                require(std::equal(full.begin()+start,full.begin()+start+s.w*4,a.begin()+y*s.w*4),
                        "logical mip is not the top-left region with physical row stride");
                pixels+=s.w;
            }
            const bool px=s.w<physical.w,py=s.h<physical.h;
            both+=px && py;
            width+=px && !py;
            height+=!px && py;
            extended+=physical.w>min_w || physical.h>min_h;
            const bool different=!std::equal(a.begin(),a.end(),full.begin());
            distinguishable+=different;
            if(s.w==min_w/2 && s.h==4)
                require(different,"chosen strided crop must differ from a naive global prefix");
            if(s.w>word_w/2 && s.h>2) {
                const std::array<Byte,4> expect{255,0,0,id<164?Byte(255):Byte(102)};
                require(std::equal(expect.begin(),expect.end(),a.begin()+(2*s.w+word_w/2)*4),
                        "cropped word center lost its authored half-red endpoint");
                ++centers;
            }
            ++checks;
        }
    }
    require(checks==64 && pixels==2584 && both==32 && width==16 && height==16 &&
            extended==16 && distinguishable>=8 && centers==40,"logical crop coverage");
    std::printf("pvrtc-word-crop-cpu: variants=8 crops=%u exact_pixels=%u both=%u width_only=%u height_only=%u extended_other_axis=%u\n",
                checks,pixels,both,width,height,extended);
    std::printf("pvrtc-word-crop-cpu: strided_not_flat_prefix=%u exact_centers=%u same_const_word_stream=1 guards=1\n",
                distinguishable,centers);
    return 0;
}

std::array<unsigned,5> run() {
    unsigned shifts=0,pixels=0,alpha_checks=0,tag_checks=0,centers=0;
    constexpr Size shapes[]{{16,16},{32,16},{16,32},{64,16}};
    for(const auto s:shapes) {
        std::array<Bytes,8> original;
        for(U i=0;i<original.size();++i) {
            const U id=160+i, wx=(id&2u)==0?8u:4u, cols=s.w/wx, rows=s.h/4;
            original[i]=decode(id,s,0,0);
            const auto& base=original[i];
            // Independent authored anchors: a whole-word shift alone cannot
            // detect a uniform center offset or a consistently wrong palette.
            const auto center = [&](U x,U y,std::array<Byte,4> pixel) {
                const U n=((y*4+2)*s.w+x*wx+wx/2)*4;
                require(std::equal(pixel.begin(),pixel.end(),base.begin()+n),
                        "positive word center must equal its authored RGBA");
                ++centers;
            };
            center(0,0,{255,0,0,id<164?Byte(255):Byte(102)});
            center(cols-1,0,{0,0,255,255});
            center(0,rows-1,{255,255,255,255});
            center(cols/2,rows/2,{255,0,0,255});
            center(1,1,{0,255,0,255});
            bool variety=false;
            for(U p=4;p<base.size();p+=4) variety|=!std::equal(base.begin(),base.begin()+3,base.begin()+p);
            require(variety,"generated pixels must be nonuniform");
            const std::array offsets{std::array{1u,0u},std::array{0u,1u},std::array{1u,1u},std::array{cols-1,rows-1}};
            for(const auto& offset:offsets) {
                const auto moved=decode(id,s,offset[0],offset[1]);
                require(moved!=base,"a generated shift must not be identity");
                const U dx=offset[0]*wx, dy=offset[1]*4;
                for(U y=0;y<s.h;++y) for(U x=0;x<s.w;++x) {
                    const U from=((y+s.h-dy)%s.h*s.w+(x+s.w-dx)%s.w)*4;
                    const U to=(y*s.w+x)*4;
                    if (!std::equal(base.begin()+from,base.begin()+from+4,moved.begin()+to)) {
                        std::fprintf(stderr,"valid word shift disagrees format=%u extent=%u,%u shift=%u,%u pixel=%u,%u\n",
                                     id,s.w,s.h,dx,dy,x,y);
                        throw std::runtime_error("decoded pixels not shifted at exact word pitch");
                    }
                    ++pixels;
                }
                ++shifts;
            }
        }
        for(U i=0;i<4;++i) {
            bool nonopaque=false;
            for (U p=0;p<original[i].size();p+=4) {
                require(std::equal(original[i].begin()+p,original[i].begin()+p+3,original[i+4].begin()+p) &&
                        original[i][p+3]==255,"same authored RGB, opaque presentation only for RGB mode");
                nonopaque|=original[i+4][p+3]<255;
            }
            require(nonopaque,"RGBA counterpart retains differing alpha");
            ++alpha_checks;
        }
        for(U i=0;i<8;i+=2) {
            require(original[i]==original[i+1],"raw byte decoder does not transform gamma tag");
            ++tag_checks;
        }
    }
    require(shifts==128 && pixels==73728 && alpha_checks==16 && tag_checks==16 && centers==160,"full fixture coverage");
    return {shifts,pixels,alpha_checks,tag_checks,centers};
}
} // namespace

int main(int argc,char** argv) {
    try {
        if (argc==2 && std::string_view(argv[1])=="--verify-logical-crop") return verify_logical_crop();
        if (argc!=1) return 2;
        const auto [shifts,pixels,alpha,tags,centers]=run();
        std::printf("pvrtc-word-mip-cpu: variants=8 shapes=4 full_mip_shifts=%u exact_pixels=%u alpha_pairs=%u tag_pairs=%u exact_centers=%u\n",
            shifts,pixels,alpha,tags,centers);
        std::puts("pvrtc-word-mip-cpu: full valid generated word grids only; CPU decode without transfer, window, image input or device");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"pvrtc-word-mip-cpu: %s\n",e.what()); return 1;
    }
}
