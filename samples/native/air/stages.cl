// GPU-only functions for metal_air.m: shared threadgroup memory and atomics,
// textures, and the vertex and fragment stages. Structures are returned through
// a pointer here; build_air_library.py adds entry points with Metal's signatures.
#pragma OPENCL EXTENSION cl_khr_fp16 : enable
typedef global struct texture_opaque *texture;
typedef constant struct sampler_opaque *sampler;
#define AIR(name) __asm__("air." name)
void barrier_group(int flags, int scope) AIR("wg.barrier") __attribute__((convergent));
uint add_shared(local uint *, uint, int, int) AIR("atomic.local.add.u.i32");
uint add_device(global uint *, uint, int, int) AIR("atomic.global.add.u.i32");
uint max_device(global uint *, uint, int, int) AIR("atomic.global.max.u.i32");
float4 read_2d(texture, int2, int) AIR("read_texture_2d.v4f32");
void write_2d(texture, int2, float4, int) AIR("write_texture_2d.v4f32");
float4 sample_2d(texture, sampler, float2, bool, int2, bool, float) AIR("sample_texture_2d.v4f32");
uint4 sample_uint(texture, sampler, float2, bool, int2, bool, float) AIR("sample_texture_2d.v4i32");
float4 sample_grad(texture, sampler, float2, float2, float2, float, bool, int2, int) AIR("sample_texture_2d_grad.v4f32");
void gradient_pixels(texture t, sampler s, global float *out, uint index) {
    // Four texels at level 0. A gradient of one half selects level 1.
    float slope = index ? 0.5f : 0.125f;
    out[index] = sample_grad(t, s, (float2)(0.375f), (float2)(slope,0), (float2)(0,slope),
                             0, true, (int2)(1,0), 0).x;
}
// SIMD-group functions, twelve words per thread (metal_air.m checks them
// against threadExecutionWidth).
uint simd_sum_u(uint) AIR("simd_sum.u.i32") __attribute__((convergent));
float simd_sum_f(float) AIR("simd_sum.f32") __attribute__((convergent));
uint simd_max_u(uint) AIR("simd_max.u.i32") __attribute__((convergent));
uint simd_prefix_u(uint) AIR("simd_prefix_exclusive_sum.u.i32") __attribute__((convergent));
uint simd_down_u(uint, ushort) AIR("simd_shuffle_down.u.i32") __attribute__((convergent));
uint simd_xor_u(uint, ushort) AIR("simd_shuffle_xor.u.i32") __attribute__((convergent));
uint simd_first_u(uint) AIR("simd_broadcast_first.u.i32") __attribute__((convergent));
uint simd_fill_up_u(uint, uint, ushort) AIR("simd_shuffle_and_fill_up.u.i32") __attribute__((convergent));
void simd_lanes(global uint *out, uint id, ushort lane, ushort width, ushort group, ushort groups) {
    uint v = id * 7 + 3;
    global uint *o = out + id * 12;
    o[0] = lane; o[1] = group; o[2] = width; o[3] = groups;
    o[4] = simd_sum_u(v);
    o[5] = simd_down_u(v, 1);
    o[6] = simd_xor_u(v, 1);
    o[7] = simd_first_u(v);
    o[8] = simd_prefix_u(v);
    o[9] = simd_max_u(v);
    o[10] = as_uint(simd_sum_f((float)lane));
    o[11] = simd_fill_up_u(v, v + 1000, 2);
}
uint quad_sum_u(uint) AIR("quad_sum.u.i32") __attribute__((convergent));
float quad_max_f(float) AIR("quad_max.f32") __attribute__((convergent));
// A pointer that starts at a computed offset plus a constant and advances in
// a loop: a pointer phi whose incoming values have both parts.
void pointer_walk(global uint *out, uint id) {
    global uint *p = out + id * 8 + 1;
    for (uint k = 0; k < (id & 3) + 1; ++k) { *p = id * 10 + k; p += 1; }
}
// Quad reductions in a kernel; every eighth thread from the sixth sits out.
void quad_lanes(global uint *out, uint id) {
    if (id % 8 != 5) {
        out[id * 2] = quad_sum_u(id * 7 + 3);
        out[id * 2 + 1] = as_uint(quad_max_f((float)(id % 3)));
    }
}
// pack_float_to_*, inverse hyperbolic functions, and structure copies that
// stay memcpy calls (the dynamic indices keep the copies in memory).
uint pack_unorm8(float4) AIR("pack.unorm4x8.v4f32");
uint pack_snorm8(float4) AIR("pack.snorm4x8.v4f32");
uint pack_unorm16(float2) AIR("pack.unorm2x16.v2f32");
float4 asinh4(float4) AIR("fast_asinh.v4f32");
float4 acosh4(float4) AIR("fast_acosh.v4f32");
float4 atanh4(float4) AIR("fast_atanh.v4f32");
typedef struct { uint words[6]; float reals[2]; } blob;
void packs(global uint *out, constant blob *in, uint index) {
    global uint *o = out + index * 12;
    float x = (float)((int)(index * 37 % 300) - 20) / 255.0f;
    // No lane lands on a rounding tie, where one unit in the last place would decide.
    float4 v = (float4)(x, x * 0.5f + 0.101f, 1.0f - x, 0.33f);
    o[0] = pack_unorm8(v);
    o[1] = pack_snorm8(v * 2.0f - 1.0f);
    o[2] = pack_unorm16(v.xy);
    float4 h = (float4)(index * 0.25f - 2.0f, index * 0.5f + 1.0f, index * 0.11f - 0.9f, 0.0f);
    o[3] = as_uint(asinh4(h).x);
    o[4] = as_uint(acosh4(h).y);
    o[5] = as_uint(atanh4(h).z);
    blob first = in[index & 3];
    blob second = first;
    second.words[index % 6] += 1000;
    o[6] = first.words[(index + 1) % 6];
    o[7] = second.words[index % 6];
    o[8] = second.words[(index + 5) % 6];
    o[9] = as_uint(second.reals[index & 1]);
    o[10] = first.words[index % 6];
    o[11] = index;
}
// Constexpr samplers as older libraries write them: the state as a pointer
// constant. Seven values per thread from a 4x2 texture.
float4 gather_2d(texture, sampler, float2, bool, int2, int) AIR("gather_texture_2d.v4f32");
#define PIXEL_LINEAR ((sampler)0x8000000000008a49UL)   /* coord::pixel, clamp_to_edge, linear */
#define REPEAT_LINEAR ((sampler)0x8000000000080a92UL)  /* repeat, linear */
#define CLAMP_NEAREST ((sampler)0x8000000000000049UL)  /* clamp_to_edge, nearest */
void legacy_samplers(texture t, global float *out, uint index) {
    global float *o = out + index * 7;
    float2 corner = (float2)(index + 1.0f, 1.0f);
    o[0] = sample_2d(t, PIXEL_LINEAR, corner, false, (int2)(0), true, 0.0f).x;
    float4 g = gather_2d(t, PIXEL_LINEAR, corner, false, (int2)(0), 0);
    o[1] = g.x; o[2] = g.y; o[3] = g.z; o[4] = g.w;
    o[5] = sample_2d(t, REPEAT_LINEAR, (float2)(1.0f + (index + 0.5f) / 4.0f, 0.25f), false, (int2)(0), true, 0.0f).x;
    o[6] = sample_2d(t, CLAMP_NEAREST, (float2)((index + 0.5f) / 4.0f, 0.75f), false, (int2)(0), true, 0.0f).x;
}
// A texel offset computed in the shader: texel 1 shifted by index - 1.
void offset_pixels(texture t, sampler s, global float *out, uint index) {
    out[index] = sample_2d(t, s, (float2)(0.375f, 0.5f), true, (int2)((int)index - 1, 0), true, 0.0f).x;
}
// Texel coordinates: the centre of texel index, for a sampler made with
// normalizedCoordinates NO (MPSImage's samplers, 21D61 MPSCore+0x42218).
void texel_pixels(texture t, sampler s, global float *out, uint index) {
    out[index] = sample_2d(t, s, (float2)(index + 0.5f, 0.5f), false, (int2)(0), true, 0.0f).x;
}
void integer_pixels(texture t, sampler s, global uint *out, uint index) {
    float2 uv = (float2)((index + 0.5f) / 4.0f, 0.5f);
    out[index] = sample_uint(t, s, uv, false, (int2)(0), true, 0).x;
}
// An argument buffer ([[id(n)]] members): two buffers, an array of two
// textures, a sampler and constant data, next to a buffer bound directly.
typedef struct {
    global const float *src; // [[id(0)]]
    global float *dst;       // [[id(1)]]
    texture images[2];       // [[id(2)]]
    sampler s;               // [[id(4)]]
    float scale;             // [[id(5)]]
} table;
void argument_table(constant table *args, global const float *direct, uint index) {
    float2 uv = (float2)((index + 0.5f) / 4.0f, 0.5f);
    float a = sample_2d(args->images[0], args->s, uv, false, (int2)(0), true, 0.0f).x;
    float b = sample_2d(args->images[1], args->s, uv, false, (int2)(0), true, 0.0f).x;
    args->dst[index] = args->src[index] * args->scale + a + b * 100.0f + direct[index];
}
// Arrays bound directly: array<texture2d<float>, 3> [[texture(1)]] indexed by a
// constant and by the thread, array<sampler, 2> [[sampler(1)]] (nearest, linear).
// Two words per thread: the sampled value, and bit fields of a constant.
uint extract_u(uint, uint, uint) AIR("extract_bits.u.i32");
int extract_s(int, uint, uint) AIR("extract_bits.s.i32");
uint insert_u(uint, uint, uint, uint) AIR("insert_bits.u.i32");
void resource_arrays(global uint *out, __private texture *images, __private sampler *samplers, uint index) {
    float2 uv = (float2)(0.375f, 0.5f);
    float fixed = sample_2d(images[2], samplers[0], uv, false, (int2)(0), true, 0.0f).x;
    float chosen = sample_2d(images[index % 3], samplers[index & 1], uv, false, (int2)(0), true, 0.0f).x;
    out[index * 2] = as_uint(fixed * 1000.0f + chosen);
    uint offset = index * 5, bits = index == 0 ? 32 : index == 5 ? 0 : index * 3, x = 0xF0F0A5C3u;
    out[index * 2 + 1] = extract_u(x, offset, bits) ^ ((uint)extract_s((int)x, offset, bits) * 7u) ^ insert_u(x, 0x12345678u, offset, bits);
}
float compare_2d(texture, sampler, int, float2, float, bool, int2, bool, float) AIR("sample_compare_depth_2d.f32");
void discard_fragment(void) AIR("discard_fragment");
float dfdx(float) AIR("dfdx.f32");

// Every thread adds to shared memory, waits, and reads what its neighbour wrote.
void groups(global uint *out, global uint *counters, uint id, uint lane, uint3 group, uint3 size, local uint *slots, local uint *sum) {
    slots[lane] = id * 10 + 1;
    if (lane == 0) *sum = 0;
    barrier_group(2, 1);
    add_shared(sum, slots[(lane + 1) % size.x], 0, 1);
    barrier_group(2, 1);
    out[id] = *sum + (slots[(lane + size.x - 1) % size.x] << 16) + group.x * 0x1000000;
    add_device(counters, id, 0, 2);
    max_device(counters + 1, id ^ 5, 0, 2);
}
// [[threadgroup(0)]] and [[threadgroup(1)]] pointer arguments, whose lengths
// the encoder sets (setThreadgroupMemoryLength:atIndex:).
void group_arguments(global uint *out, uint id, uint lane, uint3 size, local uint *ring, local uint *bias) {
    ring[lane] = id * 3 + 1;
    if (lane < 4) bias[lane] = lane + 100;
    barrier_group(2, 1);
    out[id] = ring[(lane + 1) % size.x] + (bias[lane % 4] << 16);
}
// Reads level 1, samples level 0 between texels, and writes both.
void image(texture from, texture to, sampler s, uint2 p) {
    const float4 a = read_2d(from, (int2)(p.x & 1, p.y & 1), 1);
    const float4 b = sample_2d(from, s, (float2)(0.5f, 0.5f), true, (int2)(0, 0), true, 0.0f);
    write_2d(to, (int2)(p.x, p.y), p.x < 4 ? a : b, 0);
}

// Textures over the rows of a buffer (MTLBuffer newTextureWithDescriptor:
// offset:bytesPerRow:): one kernel writes p.x + 10 p.y, another reads back.
void fill_texels(texture to, uint2 p) { write_2d(to, (int2)(p.x, p.y), (float4)(p.x + 10.0f * p.y), 0); }
void read_texels(texture from, global float *out, uint2 p) { out[p.y * 4 + p.x] = read_2d(from, (int2)(p.x, p.y), 0).x; }

// Writes at mipmap levels: level 1 by a constant, levels[0] and levels[1] (past
// the texture: not written) chosen at run time.
void mip_writes(texture to, constant uint *levels, uint2 p) {
    const float v = (float)(p.x + 10 * p.y);
    if (p.x < 4 && p.y < 4) write_2d(to, (int2)(p.x, p.y), (float4)(100.0f + v), 1);
    if (p.x < 2 && p.y < 2) write_2d(to, (int2)(p.x, p.y), (float4)(200.0f + v), levels[0]);
    if (p.x < 1 && p.y < 1) write_2d(to, (int2)(p.x, p.y), (float4)(900.0f), levels[1]);
}

// constexpr samplers, as Apple's front end emits them: 64-bit states in the
// constant address space that !air.sampler_states lists (build_air_library.py).
// shadow_state: clamp_to_zero, linear, compare_func::less (a state seen in an
// app library); point_state: the default constexpr sampler (clamp_to_edge, nearest).
constant ulong shadow_state = 0x807bff0000010a00UL;
constant ulong point_state = 0x807bff0000080049UL;
float sample_depth(texture, sampler, int, float2, bool, int2, bool, float) AIR("sample_depth_2d.f32");
// The comparison sampler also serves plain sampling, without its compare_func.
void constexpr_samplers(texture depth, texture integers, global float *out, uint index) {
    const float u = index == 0 ? 0.25f : index == 1 ? 0.75f : -0.5f;
    out[index * 3] = compare_2d(depth, (sampler)&shadow_state, 1, (float2)(u, 0.5f), 0.5f, true, (int2)(0), true, 0.0f);
    out[index * 3 + 2] = sample_depth(depth, (sampler)&shadow_state, 1, (float2)(u, 0.5f), false, (int2)(0), true, 0.0f);
    out[index * 3 + 1] = (float)sample_uint(integers, (sampler)&point_state, (float2)(u, 0.5f), false, (int2)(0), true, 0.0f).x;
}
// A constexpr sampler chosen at run time, as MetalFilter's colorCubeFragment2D
// does: a select of two states, and a phi of them after a branch that stores.
constant ulong linear_state = 0x807bff0000080a49UL;  /* clamp_to_edge, linear */
constant ulong nearest_state = 0x807bff0000080049UL; /* clamp_to_edge, nearest */
void sampler_choice(texture t, global float *out, uint index) {
    const float2 uv = (float2)(0.3125f, 0.5f);
    sampler chosen = (index & 1) ? (sampler)&linear_state : (sampler)&nearest_state;
    out[index * 2] = sample_2d(t, chosen, uv, false, (int2)(0), true, 0.0f).x;
    sampler merged = (sampler)&nearest_state;
    if (index & 2) {
        out[8 + index] = 1.0f;
        merged = (sampler)&linear_state;
    }
    out[index * 2 + 1] = sample_2d(t, merged, uv, false, (int2)(0), true, 0.0f).x;
}
struct Vertex { float4 position; float2 uv; float3 color; uint id; };
struct PointVertex { float4 position; float size; float tone; };
void point_vertex_body(struct PointVertex *out, uint id) {
    out->position = id ? (float4)(0.5f,0,0.5f,1) : (float4)(-1,0,1,2);
    out->size = id ? 2 : 4;
    out->tone = id ? 0.75f : 0.25f;
}
void point_fragment_body(half4 *out, float2 uv, float tone) {
    *out = (half4)((half)uv.x,(half)uv.y,(half)tone,(half)1);
}
// position and colour from [[stage_in]], an offset for each instance from a buffer
void vertex_body(struct Vertex *out, float3 position, half4 color, constant float4 *offsets, uint vid, uint iid) {
    out->position = (float4)(position + offsets[iid].xyz, 1.0f);
    out->uv = position.xy * 0.5f + 0.5f;
    out->color = (float3)(color.x, color.y, color.z);
    out->id = vid + iid * 100;
}
void textured_body(half4 *out, float4 position, float3 color, float2 uv, uint id, texture t, sampler s, constant float4 *tint) {
    const float4 c = sample_2d(t, s, uv, true, (int2)(0, 0), false, 0.0f);
    if (position.x < 2.0f && position.y < 2.0f) discard_fragment();
    const float slope = dfdx(position.x); // 1 everywhere
    const float4 r = (float4)(c.xyz * color * slope, 1.0f) * *tint;
    *out = (half4)((half)r.x, (half)r.y, (half)r.z, (half)(id / 255.0f));
}
// framebuffer fetch: programmable blending of the colour below
void blend_body(half4 *out, half4 below, constant float4 *tint) {
    *out = below * (half)0.5f + (half4)((half)tint->x, (half)tint->y, (half)tint->z, (half)0.5f);
}
void shadow_body(half4 *out, float4 position, texture depth, sampler s) {
    const float lit = compare_2d(depth, s, 1, position.xy * (1.0f / 16), 0.5f, true, (int2)(0, 0), true, 0.0f);
    *out = (half4)((half)lit, (half)position.z, (half)position.w, (half)1.0f);
}void unlinked_body(half4 *out, float3 missing) { *out = (half4)((half)missing.x); }
