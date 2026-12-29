#pragma once

namespace ipa::overlay_hlsl {
enum class Program : unsigned { Vertex, Plain, Masked, Backdrop, Reduce, Blur, XR, LinearBitmap, LinearMasked, Count };
struct Entry { const char* name; const char* profile; };
inline constexpr Entry entries[]{
    {"vertex","vs_5_0"}, {"pixel","ps_5_0"}, {"masked","ps_5_0"},
    {"backdrop","ps_5_0"}, {"reduce","ps_5_0"}, {"blur","ps_5_0"}, {"xr","ps_5_0"},
    {"linearBitmap","ps_5_0"}, {"linearMasked","ps_5_0"},
};
static_assert(sizeof(entries) / sizeof(*entries) == static_cast<unsigned>(Program::Count));

// The bitmap is top-down premultiplied RGBA. Source-over applies in the
// compositor; the shader source is the same for build-time and runtime use.
inline constexpr char source[] = R"(
    struct Vertex { float4 pos : SV_Position; float2 uv : TEXCOORD; };
    Vertex vertex(uint id : SV_VertexID) {
        Vertex v;
        v.uv = float2((id << 1) & 2, id & 2);
        v.pos = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
        return v;
    }
    Texture2D<float4> overlay : register(t0);
    Texture2D<float4> coverage : register(t1);
    Texture2D<float4> unfiltered : register(t2);
    cbuffer Backdrop : register(b0) {
        float2 texel;     // of the texture that is read
        float2 size;      // of its part in use, in texels
        float2 axis;      // one step of the Gaussian, in texels
        float saturation;
        float reduction;  // source pixels along one side of a reduced pixel
        float4 taps[4];   // two each: offset in texels and weight
        float4 curve;     // luminance curve, Horner coefficients
        float curve_amount;
        float brightness;
        float4 crop;      // shown part of a plane's picture: origin, size
        float4 color_matrix[3]; // RGB rows, with alpha-scaled bias in w
        uint color_matrix_mode;
    };
    SamplerState filtering : register(s0);
    float4 pixel(Vertex v) : SV_Target { return overlay.SampleLevel(filtering, crop.xy + v.uv*crop.zw, 0); }
    // Layer -> linear scRGB. texel.xy indicate an sRGB view and
    // implicit alpha. size.xy indicate a linear space and P3 primaries.
    float4 xr(Vertex v) : SV_Target {
        float4 c = pixel(v);
        if (texel.x == size.x) {
            float3 a = abs(c.rgb);
            if (size.x) c.rgb = sign(c.rgb) * (a <= 0.0031308 ? 12.92*a : 1.055*pow(a,1/2.4)-0.055);
            else c.rgb = sign(c.rgb) * (a <= 0.04045 ? a/12.92 : pow((a+0.055)/1.055,2.4));
        }
        // Linear Display P3 -> XYZ D65 -> linear sRGB. Preserve negatives
        // and highlights for the desktop compositor.
        if (size.y) c.rgb = mul(float3x3(1.2249402,-0.2249402,0,
                                        -0.0420570,1.0420570,0,
                                        -0.0196376,-0.0786360,1.0982736), c.rgb);
        if (texel.y) c.a = 1;
        return c;
    }
    // A drawable in a rounded clip: its picture times the clip's coverage.
    float4 masked(Vertex v) : SV_Target { return pixel(v)*coverage.SampleLevel(filtering, v.uv, 0).a; }
    // UI planes carry premultiplied sRGB bytes. Coverage is linear.
    float4 linearBitmap(Vertex v) : SV_Target {
        float4 c = pixel(v);
        if (c.a <= 0) return 0;
        float3 a = c.rgb / c.a;
        float3 light = a <= 0.04045 ? a/12.92 : pow((a+0.055)/1.055,2.4);
        return float4(light * c.a, c.a);
    }
    float4 linearMasked(Vertex v) : SV_Target {
        return linearBitmap(v) * coverage.SampleLevel(filtering, v.uv, 0).a;
    }
    // The mean of a square of source pixels, four of them in one linear sample.
    float4 reduce(Vertex v) : SV_Target {
        float2 corner = floor(v.pos.xy)*reduction;
        float4 sum = 0;
        for (float y=1; y<reduction; y+=2)
            for (float x=1; x<reduction; x+=2)
                sum += overlay.SampleLevel(filtering,min(corner+float2(x,y),size-0.5)*texel,0);
        return sum*4/(reduction*reduction);
    }
    // Every tap covers two neighboring Gaussian weights in one linear sample.
    float4 blur(Vertex v) : SV_Target {
        float4 sum = 0;
        // The host binds b0 as inline root constants; keep tap addresses static.
        [unroll(4)]
        for (int i=0; i<4; ++i) {
            float2 near = axis*taps[i].x, far = axis*taps[i].z;
            sum += taps[i].y*(overlay.SampleLevel(filtering,clamp(v.pos.xy-near,0.5,size-0.5)*texel,0)+
                              overlay.SampleLevel(filtering,clamp(v.pos.xy+near,0.5,size-0.5)*texel,0));
            sum += taps[i].w*(overlay.SampleLevel(filtering,clamp(v.pos.xy-far,0.5,size-0.5)*texel,0)+
                              overlay.SampleLevel(filtering,clamp(v.pos.xy+far,0.5,size-0.5)*texel,0));
        }
        return sum;
    }
    float4 backdrop(Vertex v) : SV_Target {
        float4 color = overlay.SampleLevel(filtering,clamp(v.pos.xy/reduction,0.5,size-0.5)*texel,0);
        // QuartzCore's luminanceCurve, then the saturation and brightness matrices.
        float y = dot(color.rgb,float3(.2125,.7154,.0721));
        y = saturate(((curve.x*y+curve.y)*y+curve.z)*y+curve.w);
        color.rgb = lerp(color.rgb,y,curve_amount);
        color.rgb = lerp(dot(color.rgb,float3(0.2126,0.7152,0.0722)),color.rgb,saturation);
        color.rgb += brightness*color.a;
        if (color_matrix_mode) {
            // Mode 1 keeps alpha (QuartzCore's shader 19). Mode 2 is its shader 20: the
            // unpremultiplied color through the matrix, premultiplied by the new alpha.
            float3 rgb = color.rgb;
            float bias = color.a;
            if (color_matrix_mode == 2) {
                rgb /= max(color.a,.005);
                bias = 1;
                color.a = curve.x*color.a+curve.y;
            }
            color.rgb = float3(dot(color_matrix[0].xyz,rgb) + color_matrix[0].w*bias,
                               dot(color_matrix[1].xyz,rgb) + color_matrix[1].w*bias,
                               dot(color_matrix[2].xyz,rgb) + color_matrix[2].w*bias);
            if (color_matrix_mode == 2) color.rgb *= color.a;
        }
        return lerp(unfiltered.Load(int3(int2(v.pos.xy),0)),color,coverage.SampleLevel(filtering,v.uv,0).a);
    }
)";
} // namespace ipa::overlay_hlsl
