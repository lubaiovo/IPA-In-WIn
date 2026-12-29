#pragma once

// Draw, stage and read only project-authored bytes. No graphics device,
// swap chain, actual Map/Present, window, screen, file or guest.
#include "d3d12_surface_capacity.h"
#include "frame_capture_rows.h"
#include "frame_scene_samples.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <vector>

namespace owned_present_resize {
namespace sc = ipa::surface_capacity;
namespace fs = ipa::frame_scene;
using Size = sc::Extent;
using Byte = std::uint8_t;
using Bytes = std::vector<Byte>;
enum class Format { Rgba8, Rgb10, Half };
enum class Change { Initial, KeepAllocation, GrowRetained, GrowExact };
struct Step { Size active, backing; Change change; };
struct Scene { const char* name; const Step* first; const Step* last; };

constexpr Step rotation[]{
    {{844,390},{844,390},Change::Initial},
    {{390,844},{390,844},Change::GrowExact},
    {{844,390},{844,390},Change::GrowExact}
};
constexpr Step minor[]{
    {{321,257},{321,257},Change::Initial},
    {{319,261},{321,261},Change::GrowRetained},
    {{253,199},{321,261},Change::KeepAllocation},
    {{321,259},{321,261},Change::KeepAllocation}
};
constexpr Step pitch_boundary[]{
    {{65,67},{65,67},Change::Initial},
    {{63,69},{65,69},Change::GrowRetained},
    {{63,65},{65,69},Change::KeepAllocation},
    {{129,51},{129,51},Change::GrowExact},
    {{127,49},{129,51},Change::KeepAllocation}
};
constexpr Scene scenes[]{
    {"landscape-portrait-landscape",std::begin(rotation),std::end(rotation)},
    {"nearby-cross-axis",std::begin(minor),std::end(minor)},
    {"pitch-boundary",std::begin(pitch_boundary),std::end(pitch_boundary)}
};
constexpr Byte padding=0xcd;

inline void check(bool ok,const char* detail) { if (!ok) throw std::runtime_error(detail); }
inline bool same(Size a,Size b) { return a.width==b.width && a.height==b.height; }
inline unsigned pixel_stride(Format f) { return f==Format::Half ? 8u : 4u; }
inline std::size_t aligned_pitch(unsigned w,unsigned stride) {
    const auto row=std::size_t(w)*stride;
    const auto pad=(256-row%256)%256;
    return row+pad;
}
inline Size compact(Size cap) { return {cap.width/2+cap.width%2,cap.height/2+cap.height%2}; }

struct Pixel {
    std::array<Byte,8> code{};
    std::uint64_t key=0;
};
inline Pixel paint(Format format,unsigned x,unsigned y,unsigned generation) {
    Pixel p;
    if (format==Format::Rgba8) {
        p.code={Byte(17+13*generation),Byte((x*3+y)%199),Byte((x+y*5)%193),Byte(128+(x+y)%97)};
        p.key=p.code[0]+(std::uint64_t(p.code[1])<<8)+(std::uint64_t(p.code[2])<<16);
    } else if (format==Format::Rgb10) {
        const std::uint32_t r=17+64*generation+(x+y)%31,g=(x*7+y*3)%983,b=(x*3+y*11)%997;
        p.key=r+(g<<10)+(b<<20);
        const auto storage=std::uint32_t(p.key)+(((x+y)%4)<<30);
        for (unsigned n=0;n<4;++n) p.code[n]=Byte(storage>>(8*n));
    } else {
        // All RGB components are ordinary finite, positive binary16 values.
        const unsigned r=(0x2c00+generation*0x400)+((x*7+y*3)%509);
        const unsigned g=0x3800+((x*5+y)%397),b=0x3400+((x+y*3)%359),a=0x3c00;
        const unsigned components[]{r,g,b,a};
        for (unsigned n=0;n<4;++n) {
            p.code[n*2]=Byte(components[n]);
            p.code[n*2+1]=Byte(components[n]/256);
        }
        p.key=r+(std::uint64_t(g)<<16)+(std::uint64_t(b)<<32);
    }
    return p;
}

struct Counts {
    unsigned layouts=0,exact_growth=0,retained_growth=0,reuse=0,compact_roi=0,full_roi=0,captures=0;
    unsigned capture_after_larger_pitch=0, reallocated_full_pitch_changes=0;
    std::size_t copied=0,sampled=0,stale_padding=0;
    std::uint64_t fingerprint=14695981039346656037ull;
};

// A test fixture for adapter orchestration. Only for_growth(), PackedCaptureRows,
// center/layout/reserve_history/collect are production functions exercised here.
struct Stage {
    explicit Stage(Format f,Counts& c): format(f),counts(c) {}
    Format format;
    Counts& counts;
    Size active{}, backing{};
    bool full_backing=false;
    Bytes mapped, capture;
    std::vector<fs::Rgb8> history_8;
    std::vector<std::uint64_t> history_wide;

    void resize(Step goal) {
        const auto stride=pixel_stride(format);
        if (!backing.width) {
            check(goal.change==Change::Initial && same(goal.active,goal.backing),"first allocation reference");
            backing=goal.active;
        } else if (goal.active.width>backing.width || goal.active.height>backing.height) {
            const auto old_pitch=aligned_pitch(backing.width,stride);
            const auto pick=sc::for_growth(backing,goal.active,stride,2);
            check(goal.change==(pick.retained?Change::GrowRetained:Change::GrowExact),
                  "capacity retention decision differs from fixture");
            ++(pick.retained ? counts.retained_growth : counts.exact_growth);
            backing=pick.allocation;
            counts.reallocated_full_pitch_changes+=unsigned(old_pitch!=aligned_pitch(backing.width,stride));
            mapped.clear();
            full_backing=false;
        } else {
            check(goal.change==Change::KeepAllocation,"in-capacity resize unexpectedly needs allocation");
            ++counts.reuse;
        }
        check(same(backing,goal.backing),"unexpected swap capacity");
        check(!same(active,goal.active),"resize fixture repeated the same extent");
        active=goal.active;
        // Match the adapter's scene baseline semantics. This is not a test
        // that the real swap chain emits an orientation or resize event.
        history_8.clear();
        history_wide.clear();
        ++counts.layouts;
    }

    std::optional<double> read(bool full_copy,unsigned generation) {
        const auto stride=pixel_stride(format);
        const auto expected_center=fs::Region{active.width/4,active.height/4,
            active.width-(active.width+3)/4,active.height-(active.height+3)/4};
        const auto center=fs::center(active.width,active.height);
        check(center.left==expected_center.left && center.top==expected_center.top &&
              center.right==expected_center.right && center.bottom==expected_center.bottom,"wrong scene rectangle");
        if (mapped.empty() || (full_copy && !full_backing)) {
            full_backing=full_copy;
            const auto alloc=full_backing ? backing : compact(backing);
            const auto pitch=aligned_pitch(alloc.width,stride);
            const auto bytes=(alloc.height-1)*pitch+std::size_t(alloc.width)*stride;
            check(bytes==sc::linear_bytes_unchecked(alloc,stride),"allocation pitch reference");
            mapped.assign(bytes,padding);
        }
        const auto last_capture=full_copy ? Bytes{} : capture;
        const auto alloc=full_backing ? backing : compact(backing);
        const auto pitch=aligned_pitch(alloc.width,stride);
        const Size sized=full_copy ? active : Size{center.right-center.left,center.bottom-center.top};
        const unsigned left=full_copy?0:center.left,top=full_copy?0:center.top;
        const std::size_t row=std::size_t(sized.width)*stride;
        check(alloc.width>=sized.width && alloc.height>=sized.height && pitch>=row && pitch%256==0 &&
              pitch*(sized.height-1)+row<=mapped.size(),"only normal readback footprints are accepted");
        // Leave old bytes outside the copied rectangle intact. A compact
        // copy into retained full storage still starts at zero, not center.
        const auto old_storage=mapped;
        for (unsigned y=0;y<sized.height;++y) for (unsigned x=0;x<sized.width;++x) {
            const auto p=paint(format,x+left,y+top,generation);
            std::memcpy(mapped.data()+y*pitch+std::size_t(x)*stride,p.code.data(),stride);
        }
        for (std::size_t i=0;i<mapped.size();++i) {
            if (i/pitch<sized.height && i%pitch<row) continue;
            check(mapped[i]==old_storage[i],"write escaped the active row");
            counts.stale_padding+=std::size_t(mapped[i]!=padding);
        }

        if (full_copy) {
            const auto packing=ipa::PackedCaptureRows::checked(active.width,active.height,stride,pitch,mapped.size());
            capture.resize(packing.packed_bytes());
            packing.copy_to(capture.data(),mapped.data());
            check(capture.size()==std::size_t(active.width)*active.height*stride,"capture kept old dimensions");
            std::size_t exact=0;
            for (unsigned y=0;y<active.height;++y) for (unsigned x=0;x<active.width;++x) {
                const auto valid=paint(format,x,y,generation);
                for(unsigned i=0;i<stride;++i) {
                    const auto one=capture[exact++];
                    check(one==valid.code[i],"wrong frame byte, padding or prior edge leaked");
                    counts.fingerprint=(counts.fingerprint^one)*1099511628211ull;
                }
            }
            check(exact==capture.size(),"not all capture bytes were compared");
            ++counts.captures;
            counts.copied+=exact;
            counts.capture_after_larger_pitch+=unsigned(pitch>aligned_pitch(active.width,stride));
        } else {
            check(capture==last_capture,"scene sampling overwrote the previous full capture");
            ++(full_backing ? counts.full_roi : counts.compact_roi);
        }

        const auto plan=fs::layout(center,full_copy,pitch,stride,mapped.size(),0);
        check(plan.has_value() && plan->pitch==pitch &&
              plan->first==(full_copy ? center.top*pitch+std::size_t(center.left)*stride : 0),"wrong sample origin or pitch");
        const auto delta=[&] {
            if (format==Format::Rgba8) {
                fs::reserve_history(history_8,*plan);
                return fs::collect(*plan,mapped.data(),history_8,fs::rgb8);
            }
            fs::reserve_history(history_wide,*plan);
            return fs::collect(*plan,mapped.data(),history_wide,format==Format::Rgb10?fs::rgb10:fs::rgb_half);
        }();
        std::size_t index=0;
        for (unsigned y=center.top;y<center.bottom;y+=4) for (unsigned x=center.left;x<center.right;x+=4) {
            const auto expected=paint(format,x,y,generation);
            if (format==Format::Rgba8) {
                check(index<history_8.size() && history_8[index]==fs::Rgb8{expected.code[0],expected.code[1],expected.code[2]},
                      "RGBA center lattice sampled stale pixels or padding");
            } else check(index<history_wide.size() && history_wide[index]==expected.key,
                         "wide center lattice sampled stale pixels or padding");
            ++index;
        }
        check(index==plan->count,"sample lattice changed size");
        counts.sampled+=index;
        return delta;
    }
};

inline void run() {
    Counts count;
    for (const auto f:{Format::Rgba8,Format::Rgb10,Format::Half}) for (const auto& scene:scenes) {
        Stage stage(f,count);
        try {
            unsigned generation=0;
            for (auto step=scene.first;step!=scene.last;++step) {
                stage.resize(*step);
                check(!stage.read(false,generation),"resized scene incorrectly compared with old coordinates");
                check(stage.read(true,generation)==0.0,"full and compact copy disagree on the same scene");
                check(stage.read(false,generation)==0.0,"ROI-only copy into full backing shifted the origin");
                check(stage.read(true,++generation)==1.0,"new frame RGB was confused with the previous frame");
                ++generation;
            }
        } catch(const std::exception&) {
            std::fprintf(stderr,"owned-readback-resize scenario=%s format=%u active=%ux%u\n",
                         scene.name,unsigned(f),stage.active.width,stage.active.height);
            throw;
        }
    }
    check(count.layouts==36 && count.exact_growth==9 && count.retained_growth==6 && count.reuse==12 &&
          count.compact_roi==24 && count.full_roi==48 && count.captures==72 &&
          count.capture_after_larger_pitch==30 && count.reallocated_full_pitch_changes==9 &&
          count.copied>0 && count.sampled>0 && count.stale_padding>0,"incomplete readback matrix");
    std::printf("owned-readback-resize: layouts=%u exact_growth=%u retained_growth=%u reused=%u compact_roi=%u full_roi=%u captures=%u capacity_pitch_reads=%u changed_pitches=%u\n",
                count.layouts,count.exact_growth,count.retained_growth,count.reuse,
                count.compact_roi,count.full_roi,count.captures,count.capture_after_larger_pitch,count.reallocated_full_pitch_changes);
    std::printf("owned-readback-resize: copied_bytes=%zu lattice_samples=%zu stale_unread_bytes=%zu fingerprint=%016llx device=0\n",
                count.copied,count.sampled,count.stale_padding,static_cast<unsigned long long>(count.fingerprint));
}
} // namespace owned_present_resize
