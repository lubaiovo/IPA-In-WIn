// Shared by the Metal client and the D3D12 WARP probe.
#pragma once
#include <stdint.h>

static const char inputs[] =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct CP { float2 p [[attribute(0)]]; };\n"
    "struct Data { float tag [[attribute(1)]]; };\n"
    "struct Input { patch_control_point<CP> cp; Data data; };\n"
    "struct V { float4 pos [[position]]; float4 color; };\n";

static const char triangle[] =
    "[[patch(triangle, 3)]] vertex V post(Input a [[stage_in]], float3 uv [[position_in_patch]],\n"
    "  uint pid [[patch_id]], uint iid [[instance_id]], uint base [[base_instance]]) {\n"
    "  float2 p = a.cp[0].p * uv.x + a.cp[1].p * uv.y + a.cp[2].p * uv.z;\n"
    "  V v; v.pos = float4(p.x - 1.0, 1.0 - p.y - float(iid - base), 0, 1);\n"
    "  v.color = float4(float(pid) + a.data.tag, float(iid + base), float(a.cp.size()), uv.y * uv.y * 255.0) / 255.0;\n"
    "  return v; }\n";

static const char quad[] =
    "[[patch(quad)]] vertex V post(Input a [[stage_in]], float2 uv [[position_in_patch]],\n"
    "  uint pid [[patch_id]], uint iid [[instance_id]], uint base [[base_instance]]) {\n"
    "  float2 p = (a.cp[0].p * (1.0 - uv.x) + a.cp[1].p * uv.x) * (1.0 - uv.y)\n"
    "           + (a.cp[2].p * (1.0 - uv.x) + a.cp[3].p * uv.x) * uv.y;\n"
    "  V v; v.pos = float4(p.x - 1.0, 1.0 - p.y - float(iid - base), 0, 1);\n"
    "  v.color = float4(float(pid) + a.data.tag, float(iid + base), float(a.cp.size()), uv.x * uv.x * 255.0) / 255.0;\n"
    "  return v; }\n";

static const char fragment[] =
    "struct V { float4 pos [[position]]; float4 color; };\n"
    "fragment float4 paint(V a [[stage_in]]) { return a.color; }\n";

static const float vertices[][2] = {{0,0},{1,0},{0,1},{1,1},{2,0},{2,1}};
static const float tags[] = {16,32};
static const uint16_t tri_indices[] = {0,1,2,1,4,3};
static const uint32_t quad_indices[] = {0,1,2,3,1,4,3,5};

// Two columns of patches and two rows of instances. Zero the last outer
// factor of the bottom-right patch; only that patch should be culled.
static inline void fill_factors(uint16_t *dst, int tri, uint16_t factor) {
    const int lanes = tri ? 4 : 6;
    for (int i = 0; i < 4 * lanes; ++i) dst[i] = factor;
    dst[3 * lanes + (tri ? 2 : 3)] = 0;
}

// Pixel centers never lie on the triangle diagonal (tiles are 8 x 6).
// At factor one the interpolated square is the linear ramp. For higher
// levels its value must stay between u*u and u (convexity).
static inline int pixel_ok(const uint8_t *p, int x, int y, int tri, int linear) {
    int u = 2 * (x % 8) + 1, v = 2 * (y % 6) + 1;
    if ((x >= 8 && y >= 6) || (tri && u * 12 + v * 16 > 192))
        return !(p[0] | p[1] | p[2] | p[3]);
    int top = (u * 255 + 8) / 16;
    return p[0] == (x < 8 ? 16 : 33) && p[1] == y / 6 && p[2] == (tri ? 3 : 4) &&
           p[3] <= top + 1 && p[3] >= (linear ? top : u * u * 255 / 256) - 1;
}
