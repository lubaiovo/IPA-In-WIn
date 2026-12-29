// Standalone CPU reference for the renderer's XR conversion and its cost.
// The reference decodes IEEE 754 binary16 into a double for every component.
#include "../native/src/metal_xr.h"
#include <chrono>
#include <cstdio>
#include <vector>

static unsigned reference(uint16_t bits, bool alpha) {
    const unsigned exp = (bits >> 10) & 31, mantissa = bits & 1023;
    if (exp == 31 && mantissa) return alpha ? 0 : 384;
    if (exp == 31) return bits & 32768 ? 0 : alpha ? 255 : 1023;
    double value = std::ldexp(double(mantissa + (exp ? 1024 : 0)), int(exp ? exp : 1) - 25);
    if (bits & 32768) value = -value;
    return unsigned(std::clamp(std::nearbyint(alpha ? value * 255 : value * 510 + 384), 0., alpha ? 255. : 1023.));
}

static void scalar(const uint8_t* src, uint8_t* dst, size_t count, uint8_t* alpha) {
    for (size_t x=0; x<count; ++x) {
        uint16_t h[4];
        std::memcpy(h, src+8*x, 8);
        uint32_t word = reference(h[2], false) | reference(h[1], false) << 10 | reference(h[0], false) << 20;
        std::memcpy(dst+4*x, &word, 4);
        if (alpha) alpha[x] = uint8_t(reference(h[3], true));
    }
}

int main() {
    constexpr size_t count = 1290 * 2796;
    std::vector<uint8_t> texels(8*count), words(4*count), alpha(count), expected(4*count), opacity(count);
    for (unsigned i=0; i<65536; ++i) {
        uint16_t pixel[4] = {uint16_t(i), uint16_t(i+32768), uint16_t(i+1), uint16_t(i)};
        std::memcpy(texels.data()+8*i, pixel, 8);
    }
    scalar(texels.data(), expected.data(), 65536, opacity.data());
    ipa::xr_pack(texels.data(), words.data(), 65536, alpha.data());
    if (words != expected || alpha != opacity) return 1;
    for (size_t i=0; i<count; ++i) {
        uint32_t word = (i & 1023) | ((i+127) & 1023) << 10 | ((i+321) & 1023) << 20;
        std::memcpy(expected.data()+4*i, &word, 4);
        opacity[i] = uint8_t(i);
    }
    ipa::xr_unpack(expected.data(), texels.data(), count, opacity.data());
    using Clock = std::chrono::steady_clock;
    for (bool dual : {false, true}) {
        std::vector<double> times[2];
        for (int i=0; i<10; ++i) {
            const int fast = (i ^ (i >> 1)) & 1;
            const auto start = Clock::now();
            (fast ? ipa::xr_pack : scalar)(texels.data(), words.data(), count, dual ? alpha.data() : nullptr);
            times[fast].push_back(std::chrono::duration<double, std::milli>(Clock::now()-start).count());
            if (words != expected || (dual && alpha != opacity)) return 2;
        }
        for (auto& t : times) std::sort(t.begin(),t.end());
        std::printf("1290x2796 %s median of 5 scalar=%.3f ms table=%.3f ms\n",
                    dual ? "b3a8" : "w30r", times[0][2], times[1][2]);
    }
    std::puts("65536 half encodings, 1024 RGB and 256 alpha codes verified");
}
