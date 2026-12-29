#pragma once
#include <d3d12.h>
#include <cmath>
#include <cstring>

namespace ipa::backdrop_region {
// Preserve the host's paired bilinear taps; the second and fourth lanes
// are weights consumed symmetrically by the separable backdrop shader.
inline void gaussian_taps(float sigma,UINT factor,float (&taps)[4][4]) {
    const float k = float(factor);
    const float variance = std::fmax(0.f,sigma*sigma-(factor > 1 ? (k*k-1)/12+k*k/6 : 0.f))/(k*k);
    float weights[13] = {1}, total = 1;
    for (int i = 1; i < 13; ++i) {
        weights[i] = variance > 0 ? std::exp(-0.5f*float(i*i)/variance) : 0.f;
        total += 2*weights[i];
    }
    std::memset(taps,0,sizeof taps);
    // The middle pixel is read by both sides of the first tap.
    for (int i = 0; i < 8; ++i) {
        float offset = 0, weight = weights[0]/2;
        if (i) {
            const int first = 2*i-1;
            const float next = first+1 < 13 ? weights[first+1] : 0.f;
            weight = first < 13 ? weights[first]+next : 0.f;
            offset = weight > 0 ? float(first)+next/weight : 0.f;
        }
        taps[i/2][i%2*2] = offset;
        taps[i/2][i%2*2+1] = weight/total;
    }
}
} // namespace ipa::backdrop_region
