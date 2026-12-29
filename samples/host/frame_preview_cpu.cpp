#include <utility>
#include "frame_capture_pixels.h"

#include <array>
#include <algorithm>
#include <chrono>
#include <string_view>
#ifdef IPA_CPU_FRAME_PREVIEW_ACTUAL_EXPERIMENT
#include "frame_preview_actual_experiment.h"
#endif
#ifdef IPA_CPU_FRAME_PREVIEW_EXPERIMENT
#include "preview_table_experiment.h"
#endif
#include <cmath>
#include <cstdio>

namespace {
using Bytes=std::vector<uint8_t>;

D3D12_RESOURCE_DESC description(DXGI_FORMAT format,UINT64 width,UINT height) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width=width; d.Height=height; d.Format=format;
    return d;
}
void check(bool valid,const char* reason) {
    if (!valid) throw std::runtime_error(reason);
}
void append(Bytes& dst,uint32_t value,unsigned size) {
    for (unsigned i=0;i<size;++i) dst.push_back(uint8_t(value>>(8*i)));
}

uint8_t half_reference(uint16_t bits,bool rgb) {
    const unsigned exponent=(bits>>10)&31;
    const uint64_t fraction=bits&1023;
    if ((bits&0x8000) || (exponent==31 && fraction)) return 0;
    if (exponent>=15) return 255;
    // An exact rational binary16 value; alpha can round by integer arithmetic.
    const uint64_t numerator=exponent ? fraction+1024 : fraction;
    const uint64_t denominator=uint64_t(1)<<(exponent ? 25-exponent : 24);
    if (!rgb) return uint8_t((255*numerator+denominator/2)/denominator);
    const long double linear=static_cast<long double>(numerator)/denominator;
    const auto encoded=linear<=0.0031308L ? 12.92L*linear
        : 1.055L*std::pow(linear,5.0L/12.0L)-0.055L;
    return uint8_t(std::lround(255.0L*encoded));
}
void anchors() {
    struct Sample { uint16_t bits; uint8_t color,alpha; };
    constexpr std::array<Sample,14> examples{{
        {0x0000,0,0},{0x0001,0,0},{0x3400,137,64},{0x3800,188,128},{0x3a00,225,191},
        {0x3c00,255,255},{0x7c00,255,255},{0x7c01,0,0},{0xbc00,0,0},{0xfc00,0,0},
        {0x08f9,0,0},{0x08fa,1,0},{0x1804,6,0},{0x1805,6,1}
    }};
    for (const auto& s:examples)
        check(ipa::capture_half_to_preview(s.bits,true)==s.color &&
              ipa::capture_half_to_preview(s.bits,false)==s.alpha,"hard-coded FP16 preview anchors");
}
using Convert=decltype(&ipa::standardize_capture_preview);
void converted(DXGI_FORMAT source,UINT width,UINT height,Bytes pixels,const Bytes& expected,
               Convert render=ipa::standardize_capture_preview) {
    auto d=description(source,width,height);
    render(d,pixels);
    check(d.Width==width && d.Height==height && d.Format==DXGI_FORMAT_R8G8B8A8_UNORM &&
          pixels.size()==expected.size(),"packed preview extent or format");
    for (size_t i=0;i<expected.size();++i) {
        if (pixels[i]==expected[i]) continue;
        std::fprintf(stderr,"pixel=%zu channel=%zu observed=%u expected=%u\n",
                     i/4,i%4,unsigned(pixels[i]),unsigned(expected[i]));
        throw std::runtime_error("packed preview byte");
    }
}
void all_half_codes(Convert render=ipa::standardize_capture_preview,bool log=true) {
    constexpr unsigned width=256,height=256,count=width*height;
    Bytes source, expected;
    source.reserve(count*8);
    expected.reserve(count*4);
    // Each channel enumerates every binary16 bit encoding, in a different
    // order, to expose channel swaps, wrong byte order and forward alias bugs.
    for (unsigned i=0;i<count;++i) {
        const std::array<uint16_t,4> code{uint16_t(i),uint16_t(0xffffu^i),
            uint16_t(i*257u+19u),uint16_t((i<<5)|(i>>11))};
        for (size_t channel=0;channel<code.size();++channel) {
            append(source,code[channel],2);
            expected.push_back(half_reference(code[channel],channel<3));
        }
    }
    converted(DXGI_FORMAT_R16G16B16A16_FLOAT,width,height,std::move(source),expected,render);
    if (log) std::puts("[capture-preview-cpu] fp16 pixels=65536 channel_codes=262144 anchors=14");
}
void all_rgb10_codes(Convert render=ipa::standardize_capture_preview,bool log=true) {
    constexpr unsigned width=64,height=64,count=width*height;
    Bytes source, expected;
    source.reserve(count*4);
    expected.reserve(count*4);
    for (unsigned i=0;i<count;++i) {
        const unsigned x=i&1023,a=i/1024;
        const unsigned red=x, green=(3*x+11)&1023, blue=1023-x;
        const auto word=red|(green<<10)|(blue<<20)|(a<<30);
        append(source,word,4);
        for (const unsigned color:{red,green,blue}) expected.push_back(uint8_t(std::lround(color*255.0/1023.0)));
        expected.push_back(uint8_t(std::lround(a*255.0/3.0)));
    }
    converted(DXGI_FORMAT_R10G10B10A2_UNORM,width,height,std::move(source),expected,render);
    const Bytes literal{0x03,0x04,0xf8,0x3f,0xff,0x07,0x38,0xc0};
    converted(DXGI_FORMAT_R10G10B10A2_UNORM,2,1,literal,{1,128,255,0,255,128,1,255},render);
    if (log) std::puts("[capture-preview-cpu] rgb10 pixels=4096 channel_codes=16384 alpha_levels=4 byte_anchors=2");
}
void existing_and_malformed(Convert render=ipa::standardize_capture_preview,bool log=true) {
    const Bytes seed{1,77,3,142,15,33,21,8,0,49,11,255,5,93,40,120};
    for (const auto format:{DXGI_FORMAT_R8G8B8A8_UNORM,DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                            DXGI_FORMAT_B8G8R8A8_UNORM,DXGI_FORMAT_B8G8R8A8_UNORM_SRGB}) {
        auto d=description(format,2,2);
        auto bytes=seed;
        render(d,bytes);
        check(d.Format==format && d.Width==2 && d.Height==2 && bytes==seed,"8-bit format pass-through");
    }
    struct Bad { DXGI_FORMAT format; UINT64 w; UINT h; size_t bytes; };
    const std::array<Bad,7> bad{{
        {DXGI_FORMAT_UNKNOWN,1,1,4},
        {DXGI_FORMAT_R8G8B8A8_UNORM,0,1,0},
        {DXGI_FORMAT_R8G8B8A8_UNORM,1,0,0},
        {DXGI_FORMAT_R16G16B16A16_FLOAT,(std::numeric_limits<UINT64>::max)(),2,4},
        {DXGI_FORMAT_R8G8B8A8_UNORM,2,1,7},
        {DXGI_FORMAT_R16G16B16A16_FLOAT,2,1,15},
        {DXGI_FORMAT_R10G10B10A2_UNORM,2,1,9}
    }};
    for (const auto& b:bad) {
        auto d=description(b.format,b.w,b.h);
        const Bytes original(b.bytes,0x6d);
        auto bytes=original;
        bool rejected=false;
        try { render(d,bytes); }
        catch (const std::invalid_argument&) { rejected=true; }
        check(rejected && d.Format==b.format && d.Width==b.w && d.Height==b.h && bytes==original,
              "malformed packed size must reject without mutation");
    }
    if (log) std::puts("[capture-preview-cpu] passthrough=4 invalid_shapes=7");
}

enum class PreviewVariant { Reference, ZeroEarly, StaticTable };

#ifdef IPA_CPU_FRAME_PREVIEW_EXPERIMENT
uint8_t experimental_table_byte(uint16_t bits,bool rgb) {
    if (bits & 0x8000) return 0;
    if (bits>=0x3c00) return bits<=0x7c00 ? 255 : 0;
    return rgb ? preview_table_experiment::rgb[bits] : preview_table_experiment::alpha[bits];
}
int verify_experimental_table() {
    static_assert(preview_table_experiment::rgb.size()+preview_table_experiment::alpha.size()==30720);
    for (unsigned bits=0;bits<65536;++bits) for (bool rgb:{false,true}) {
        const auto half=uint16_t(bits);
        const auto observed=experimental_table_byte(half,rgb);
        if (observed!=half_reference(half,rgb) || observed!=ipa::capture_half_to_preview(half,rgb)) {
            std::fprintf(stderr,"lookup bitcode=%04x rgb=%u\n",bits,unsigned(rgb));
            return 3;
        }
    }
    std::puts("[preview-static-table] fp16_codes=65536 rgb_equal=65536 alpha_equal=65536 table_bytes=30720");
    std::puts("CPU static preview table: exact match to existing conversion and independent reference");
    return 0;
}
#endif

template<PreviewVariant Variant>
void half_preview_model(Bytes& pixels) {
    const auto count=pixels.size()/8;
    for (size_t i=0;i<count;++i) {
        const auto* source=pixels.data()+i*8;
        auto* dest=pixels.data()+i*4;
        for (unsigned c=0;c<4;++c) {
            const auto word=ipa::capture_read_half(source+c*2);
            if constexpr (Variant==PreviewVariant::ZeroEarly) {
                if (word==0) { dest[c]=0; continue; }
            }
#ifdef IPA_CPU_FRAME_PREVIEW_EXPERIMENT
            if constexpr (Variant==PreviewVariant::StaticTable)
                dest[c]=experimental_table_byte(word,c<3);
            else
#endif
                dest[c]=ipa::capture_half_to_preview(word,c<3);
        }
    }
    pixels.resize(count*4);
}
struct SceneBytes { Bytes source,expected; };
SceneBytes model_scene(std::string_view scene) {
    constexpr std::array<uint16_t,6> palette{0x2e66,0x3555,0x3800,0x3a00,0x3b43,0x3c00};
    constexpr size_t pixels=96*64;
    SceneBytes out;
    out.source.reserve(pixels*8);
    out.expected.reserve(pixels*4);
    for (size_t i=0;i<pixels;++i) {
        const bool zero=scene=="black" || (scene=="sparse" && i%16!=3);
        for (unsigned c=0;c<4;++c) {
            const auto half=zero ? uint16_t(0) : palette[(i+c*3)%palette.size()];
            append(out.source,half,2);
            out.expected.push_back(half_reference(half,c<3));
        }
    }
    return out;
}
template<PreviewVariant Variant>
int measure_half_preview(std::string_view scene) {
    using Clock=std::chrono::steady_clock;
    using T=std::chrono::nanoseconds;
    // Source construction, reference math, memory allocation and validation
    // are excluded from the timed interval. No call to the tested table yet.
    const auto sample=model_scene(scene),later=model_scene("dense");
    const auto run=[](const SceneBytes& raw) {
        auto pixels=raw.source;
        const auto start=Clock::now();
        half_preview_model<Variant>(pixels);
        const auto stop=Clock::now();
        check(pixels==raw.expected,"benchmark candidate bytes differ");
        return std::chrono::duration_cast<T>(stop-start).count();
    };
    const auto cold=run(sample);
    std::array<int64_t,9> warm{};
    for (auto& t:warm) t=run(sample);
    const auto handoff=run(later); // Might be the first nonzero preview after black.
    std::sort(warm.begin(),warm.end());
    converted(DXGI_FORMAT_R16G16B16A16_FLOAT,96,64,sample.source,sample.expected);
    std::printf("[preview-bench] %.*s,%s,%lld,%lld,%lld,24576\n",int(scene.size()),scene.data(),
                Variant==PreviewVariant::StaticTable ? "static" : Variant==PreviewVariant::ZeroEarly ? "zero" : "reference",
                static_cast<long long>(cold),
                static_cast<long long>(warm[warm.size()/2]),static_cast<long long>(handoff));
    return 0;
}



#ifdef IPA_CPU_FRAME_PREVIEW_ACTUAL_EXPERIMENT
int verify_actual_compact_table() {
    for (unsigned word=0;word<65536;++word) for (bool rgb:{false,true}) {
        const auto half=uint16_t(word);
        const auto value=ipa_compact_preview::capture_half_to_preview(half,rgb);
        if (value!=half_reference(half,rgb) || value!=ipa::capture_half_to_preview(half,rgb)) {
            std::fprintf(stderr,"compact lookup bitcode=%04x rgb=%u\n",word,unsigned(rgb));
            return 4;
        }
    }
    const auto convert=ipa_compact_preview::standardize_capture_preview;
    all_half_codes(convert,false);
    all_rgb10_codes(convert,false);
    existing_and_malformed(convert,false);
    std::puts("[preview-actual-table] fp16_codes=65536 rgb_equal=65536 alpha_equal=65536 payload=30720");
    std::puts("[preview-actual-table] packed_fp16=65536 packed_rgb10=4096 passthrough=4 rejects=7");
    std::puts("CPU compact table: actual conversion loop and synthetic bytes verified");
    return 0;
}

template<bool Compact>
int measure_actual_preview(std::string_view scene) {
    using Clock=std::chrono::steady_clock;
    using Ns=std::chrono::nanoseconds;
    const auto initial=model_scene(scene), dense=model_scene("dense");
    const auto transform=[](D3D12_RESOURCE_DESC& desc,Bytes& bytes) {
        if constexpr (Compact) ipa_compact_preview::standardize_capture_preview(desc,bytes);
        else ipa::standardize_capture_preview(desc,bytes);
    };
    const auto equal=[](const D3D12_RESOURCE_DESC& desc,const Bytes& bytes,const SceneBytes& checked) {
        check(desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM && desc.Width==96 && desc.Height==64 &&
              bytes==checked.expected,"actual converter byte mismatch");
    };
    auto cold_bytes=initial.source, handoff_bytes=dense.source;
    auto cold_desc=description(DXGI_FORMAT_R16G16B16A16_FLOAT,96,64);
    auto handoff_desc=cold_desc;
    const auto before=Clock::now();
    transform(cold_desc,cold_bytes);
    const auto middle=Clock::now();
    transform(handoff_desc,handoff_bytes);
    const auto after=Clock::now();
    const auto cold=std::chrono::duration_cast<Ns>(middle-before).count();
    const auto first_dense_after=std::chrono::duration_cast<Ns>(after-middle).count();
    equal(cold_desc,cold_bytes,initial);
    equal(handoff_desc,handoff_bytes,dense);
    std::array<int64_t,9> warm{};
    for (auto& t:warm) {
        auto bytes=initial.source;
        auto desc=description(DXGI_FORMAT_R16G16B16A16_FLOAT,96,64);
        const auto start=Clock::now();
        transform(desc,bytes);
        const auto stop=Clock::now();
        equal(desc,bytes,initial);
        t=std::chrono::duration_cast<Ns>(stop-start).count();
    }
    std::sort(warm.begin(),warm.end());
    std::printf("[preview-actual-bench] %.*s,%s,%lld,%lld,%lld,24576\n",int(scene.size()),scene.data(),
                Compact ? "compact" : "reference",static_cast<long long>(cold),
                static_cast<long long>(first_dense_after),static_cast<long long>(warm[warm.size()/2]));
    return 0;
}
#endif



#ifdef IPA_CPU_FRAME_PREVIEW_ACTUAL_EXPERIMENT
int verify_rgb10_table() {
    all_rgb10_codes(ipa_compact_preview::standardize_capture_preview,false);
    std::puts("[preview-rgb10-table] pixels=4096 codes_per_color=1024 alpha_levels=4 byte_anchors=2");
    std::puts("CPU RGB10 actual table: byte-for-byte equal on the complete synthetic packed cases");
    return 0;
}
SceneBytes rgb10_scene(bool mixed) {
    constexpr unsigned width=256,height=128,count=width*height;
    uint32_t rng=271;
    SceneBytes out;
    out.source.reserve(count*4);
    out.expected.reserve(count*4);
    for (unsigned i=0;i<count;++i) {
        rng=1664525u*rng+1013904223u;
        const unsigned x=i&1023;
        const unsigned r=mixed ? (rng>>12)&1023 : x;
        const unsigned g=mixed ? (rng>>22)&1023 : (3*x+11)&1023;
        const unsigned b=mixed ? (rng>>2)&1023 : 1023-x;
        const unsigned a=mixed ? (rng>>30)&3 : (i/1024)&3;
        append(out.source,r|(g<<10)|(b<<20)|(a<<30),4);
        for (const unsigned color:{r,g,b}) out.expected.push_back(uint8_t(std::lround(color*255.0/1023.0)));
        out.expected.push_back(uint8_t(std::lround(a*255.0/3.0)));
    }
    return out;
}
template<bool Lookup>
int measure_rgb10_table(bool mixed,const char* treatment="lookup") {
    using Clock=std::chrono::steady_clock;
    using Ns=std::chrono::nanoseconds;
    const auto sample=rgb10_scene(mixed);
    const auto run=[&] {
        auto bytes=sample.source;
        auto d=description(DXGI_FORMAT_R10G10B10A2_UNORM,256,128);
        const auto before=Clock::now();
        if constexpr (Lookup) ipa_compact_preview::standardize_capture_preview(d,bytes);
        else ipa::standardize_capture_preview(d,bytes);
        const auto after=Clock::now();
        check(d.Format==DXGI_FORMAT_R8G8B8A8_UNORM && d.Width==256 && d.Height==128 &&
              bytes==sample.expected,"actual RGB10 quantizer byte mismatch");
        return std::chrono::duration_cast<Ns>(after-before).count();
    };
    const auto cold=run();
    std::array<int64_t,9> warm{};
    for (auto& t:warm) t=run();
    std::sort(warm.begin(),warm.end());
    std::printf("[preview-rgb10-bench] %s,%s,%lld,%lld,32768\n",mixed?"mixed":"ramp",
                Lookup?treatment:"reference",static_cast<long long>(cold),
                static_cast<long long>(warm[warm.size()/2]));
    return 0;
}
#endif



#if defined(IPA_CPU_RGB10_SSE2_FIXTURE) && defined(IPA_CPU_RGB10_SSE2_ACTIVE)
int verify_rgb10_simd() {
    const auto render=ipa_compact_preview::standardize_capture_preview;
    all_rgb10_codes(render,false);
    all_half_codes(render,false);
    existing_and_malformed(render,false);
    for (unsigned len=1;len<=17;++len) {
        Bytes raw;
        Bytes expected;
        const unsigned width=len==15 ? 5 : len, height=len==15 ? 3 : 1;
        for (unsigned i=0;i<len;++i) {
            const unsigned r=(133*i+2)&1023,g=(341*i+511)&1023,b=(567*i+1020)&1023,a=i&3;
            append(raw,r|(g<<10)|(b<<20)|(a<<30),4);
            for (const unsigned color:{r,g,b}) expected.push_back(uint8_t(std::lround(color*255.0/1023.0)));
            expected.push_back(uint8_t(std::lround(a*255.0/3.0)));
        }
        converted(DXGI_FORMAT_R10G10B10A2_UNORM,width,height,std::move(raw),expected,render);
    }
    // Rotate the full ramp through every SIMD lane. Offset the worker from
    // the vector's allocation and keep an explicit three-pixel scalar tail.
    for (unsigned rotation=0;rotation<4;++rotation) {
        constexpr size_t groups=4096, total=groups+3;
        const size_t prefix=1+rotation;
        Bytes data(prefix,0x6d), expected;
        for (size_t i=0;i<total;++i) {
            const unsigned r=unsigned(i+rotation)&1023,g=(r+341)&1023,b=1023-r,a=(unsigned(i)/1024)&3;
            append(data,r|(g<<10)|(b<<20)|(a<<30),4);
            for (const unsigned color:{r,g,b}) expected.push_back(uint8_t(std::lround(color*255.0/1023.0)));
            expected.push_back(uint8_t(std::lround(a*255.0/3.0)));
        }
        data.insert(data.end(),9,0xa5);
        const auto before=data;
        if (ipa_compact_preview::rgb10_convert_groups(data.data()+prefix,total)!=groups ||
            !std::equal(data.begin(),data.begin()+prefix,before.begin()) ||
            !std::equal(data.begin()+prefix,data.begin()+prefix+groups*4,expected.begin()) ||
            !std::equal(data.begin()+prefix+groups*4,data.end(),before.begin()+prefix+groups*4))
            return 5;
    }
    std::puts("[preview-rgb10-sse2] full_range_pixels=4096 alpha_levels=4 byte_anchors=2 vector_group=4");
    std::puts("[preview-rgb10-sse2] lengths=1..17 odd_width_rows=5x3 lane_rotations=4 offset_guards=ok");
    std::puts("CPU RGB10 SSE2: full codes, scalar tails and byte guards verified");
    return 0;
}
#endif


int verify_rgb10_runtime_path() {
    constexpr bool enabled=ipa::capture_preview_detail::rgb10_sse2_enabled;
    for (unsigned len=1;len<=17;++len) {
        Bytes raw, expected;
        for (unsigned i=0;i<len;++i) {
            const unsigned r=(133*i+2)&1023,g=(341*i+511)&1023,b=(567*i+1020)&1023,a=i&3;
            append(raw,r|(g<<10)|(b<<20)|(a<<30),4);
            for (const unsigned c:{r,g,b}) expected.push_back(uint8_t(std::lround(c*255.0/1023.0)));
            expected.push_back(uint8_t(std::lround(a*255.0/3.0)));
        }
        const auto offset=size_t(1+(len%4));
        Bytes guarded(offset,0x6d);
        guarded.insert(guarded.end(),raw.begin(),raw.end());
        guarded.insert(guarded.end(),9,0xa5);
        const auto original=guarded;
        const auto done=ipa::capture_preview_detail::rgb10_convert_groups(guarded.data()+offset,len);
        if (done!=(enabled ? len/4*4 : 0) ||
            !std::equal(guarded.begin(),guarded.begin()+offset,original.begin()) ||
            !std::equal(guarded.begin()+offset,guarded.begin()+offset+done*4,expected.begin()) ||
            !std::equal(guarded.begin()+offset+done*4,guarded.end(),original.begin()+offset+done*4))
            return 6;
        converted(DXGI_FORMAT_R10G10B10A2_UNORM,len==15 ? 5 : len,len==15 ? 3 : 1,std::move(raw),expected);
    }
    std::printf("[preview-rgb10-runtime] path=%s lengths=1..17 group_tail_and_offset_guards=ok\n",
                enabled?"sse2":"scalar-lut");
    std::puts("CPU RGB10 runtime path: complete output and preserved outside bytes verified");
    return 0;
}


}

int main(int argc,char** argv) {
    try {
        const std::string_view command=argc>1 ? argv[1] : "";
        if (argc==2 && command=="--verify-rgb10-runtime-path") return verify_rgb10_runtime_path();
#ifdef IPA_CPU_FRAME_PREVIEW_ACTUAL_EXPERIMENT
        if (argc==2 && command=="--verify-preview-actual-table") return verify_actual_compact_table();
        if (argc==2 && command=="--verify-rgb10-byte-table") return verify_rgb10_table();
#if defined(IPA_CPU_RGB10_SSE2_FIXTURE) && defined(IPA_CPU_RGB10_SSE2_ACTIVE)
        if (argc==2 && command=="--verify-rgb10-sse2") return verify_rgb10_simd();
        if (argc==4 && command=="--benchmark-rgb10-sse2") {
            const std::string_view scene=argv[2], mode=argv[3];
            if (scene!="ramp" && scene!="mixed") return 2;
            if (mode=="reference") return measure_rgb10_table<false>(scene=="mixed");
            if (mode=="sse2") return measure_rgb10_table<true>(scene=="mixed","sse2");
            return 2;
        }
#endif
        if (argc==4 && command=="--benchmark-rgb10-byte-table") {
            const std::string_view scene=argv[2], mode=argv[3];
            if (scene!="ramp" && scene!="mixed") return 2;
            if (mode=="reference") return measure_rgb10_table<false>(scene=="mixed");
            if (mode=="lookup") return measure_rgb10_table<true>(scene=="mixed");
            return 2;
        }
        if (argc==4 && command=="--benchmark-preview-actual") {
            const std::string_view scene=argv[2], variant=argv[3];
            if (scene!="black" && scene!="sparse" && scene!="dense") return 2;
            if (variant=="reference") return measure_actual_preview<false>(scene);
            if (variant=="compact") return measure_actual_preview<true>(scene);
            return 2;
        }
#endif
#ifdef IPA_CPU_FRAME_PREVIEW_EXPERIMENT
        if (argc==2 && command=="--verify-preview-static-table") return verify_experimental_table();
#endif
        if (argc==4 && (command=="--benchmark-preview-zero" || command=="--benchmark-preview-table")) {
            const std::string_view scene=argv[2], variant=argv[3];
            if (scene!="black" && scene!="sparse" && scene!="dense") return 2;
            if (variant=="reference") return measure_half_preview<PreviewVariant::Reference>(scene);
            if (variant=="zero" && command=="--benchmark-preview-zero")
                return measure_half_preview<PreviewVariant::ZeroEarly>(scene);
#ifdef IPA_CPU_FRAME_PREVIEW_EXPERIMENT
            if (variant=="static" && command=="--benchmark-preview-table")
                return measure_half_preview<PreviewVariant::StaticTable>(scene);
#endif
            return 2;
        }
        if (argc!=1) return 2;
        anchors();
        all_half_codes();
        all_rgb10_codes();
        existing_and_malformed();
        std::puts("CPU frame preview: exact synthetic bytes and size guards verified; no graphics device");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"%s\n",e.what());
        return 1;
    }
}
