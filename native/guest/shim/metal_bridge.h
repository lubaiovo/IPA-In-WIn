#pragma once
#include <stdint.h>
#include <stddef.h>

// Process-local handles. The bridge copies plain data across the guest boundary.
enum IPAMetalOp {
    IPAMetalDeviceName = 16, IPAMetalNewQueue, IPAMetalNewTexture, IPAMetalRelease,
    IPAMetalCommit, IPAMetalReadPixels, IPAMetalNewLayer, IPAMetalPresent,
    IPAMetalCreateTexture, IPAMetalWriteRegion, IPAMetalReadRegionBytes,
    IPAMetalNewBuffer, IPAMetalSubmit, IPAMetalBufferLayout, IPAMetalTextureLayout,
    IPAMetalNewHeap, IPAMetalHeapMetric, IPAMetalHeapBuffer, IPAMetalHeapTexture,
    IPAMetalMakeAliasable, IPAMetalNewSampler, IPAMetalNewDepthStencil, IPAMetalDiscard, IPAMetalCompileLibrary,
    IPAMetalSubmitTransfers, IPAMetalNewPipeline, IPAMetalSchedule, IPAMetalComplete,
    IPAMetalPrepareCompute, IPAMetalComputeWidth,
    // (length, address of the contents pointer) -> buffer the GPU reads in place, or 0
    IPAMetalNewMappedBuffer, IPAMetalMaxBufferLength,
    // Precompiled libraries: (bytes, length) -> library or 0, (library, C string) ->
    // MTLFunctionType << 32 | index + 1 or 0, (library, index, buffer or 0) -> length, IPAMetalTranslation -> function or 0
    IPAMetalOpenLibrary, IPAMetalFindFunction, IPAMetalFunctionName, IPAMetalTranslateFunction,
    IPAMetalNewTextureView, // (texture, IPAMetalTextureView) -> texture
    IPAMetalOpenLibraryFile, // readable guest file descriptor
    IPAMetalAdapterMemorySize, // (0: shared system memory, 1: dedicated video memory) -> bytes
    IPAMetalOverlayTexture, // snapshot an ordinary full-frame overlay texture on the GPU
    IPAMetalStitchLibrary, // (UTF-8 graph JSON, length) -> copied, owned library
    IPAMetalAttachSurface, // (texture, guest pixels, row stride); shares storage with matching aliases
    IPAMetalOverlayLayers, // (array of IPAMetalOverlayLayer, count), back to front
    IPAMetalFilteredOverlayLayers, // extended planes with live backdrop filters
    IPAMetalArgumentLayout, // IPAMetalArgumentQuery -> 1, or 0 when the buffer index is no argument buffer
    IPAMetalFunctionArguments, // IPAMetalArgumentsRequest -> JSON length
    IPAMetalFunctionConstants, // IPAMetalArgumentsRequest -> JSON length of the function constants
    IPAMetalLastOp = IPAMetalFunctionConstants
};
// Set in the ticket of IPAMetalSchedule: GPU writes to shared buffers become
// visible to the CPU, and to later command buffers, in IPAMetalComplete.
// IPAMetalComplete(ticket, address of two doubles) stores the GPU start and end time in CACurrentMediaTime() seconds.
#define IPAMetalTicketWritesShared 0x8000000000000000ull

typedef struct {
    uint32_t width, height, pixel_format;
} IPAMetalTextureInfo;

// Optional bitmap below a full-frame drawable; a null pointer reuses the
// previous bitmap. A descriptor with zero dimensions clears it.
typedef struct {
    uint64_t bytes;
    uint32_t width, height;
} IPAMetalOverlayBitmap;

typedef struct {
    uint64_t texture; // zero selects a bitmap; a null bitmap reuses this slot
    IPAMetalOverlayBitmap bitmap;
    float x, y, width, height; // rectangle relative to the base window
} IPAMetalOverlayLayer;

typedef struct {
    IPAMetalOverlayLayer plane;
    float sigma_x, sigma_y; // Gaussian radius in normalized screen units
    float saturation;
    uint32_t backdrop; // 1: filtered backdrop, the bitmap is its coverage; 2 (ABI 12): the texture through the bitmap's coverage
    // ABI 11, applied first: the QuartzCore luminanceCurve, a cubic in the
    // luminance (Horner coefficients, highest first) mixed in by curve_amount;
    // then saturation, then brightness added to the premultiplied color.
    float curve[4], curve_amount, brightness;
    // ABI 12: the part of the plane's picture that is shown, as origin and
    // size relative to the picture; all zero shows all of it.
    float crop[4];
    // ABI 16. Mode 1 applies three RGB rows to premultiplied RGBA, leaving
    // alpha unchanged. Each row's fourth value is the alpha-scaled bias.
    float color_matrix[12];
    uint32_t color_matrix_mode; // 0: legacy colors, 1: alpha-preserving matrix
    uint32_t reserved;
} IPAFilteredOverlayLayer;

#if defined(__cplusplus)
static_assert(sizeof(IPAFilteredOverlayLayer) == 152, "filtered overlay ABI 16 size");
static_assert(offsetof(IPAFilteredOverlayLayer, crop) == 80, "filtered overlay crop");
static_assert(offsetof(IPAFilteredOverlayLayer, color_matrix) == 96, "filtered overlay matrix");
static_assert(offsetof(IPAFilteredOverlayLayer, color_matrix_mode) == 144, "filtered overlay mode");
static_assert(offsetof(IPAFilteredOverlayLayer, reserved) == 148, "filtered overlay reserved");
#else
_Static_assert(sizeof(IPAFilteredOverlayLayer) == 152, "filtered overlay ABI 16 size");
_Static_assert(offsetof(IPAFilteredOverlayLayer, crop) == 80, "filtered overlay crop");
_Static_assert(offsetof(IPAFilteredOverlayLayer, color_matrix) == 96, "filtered overlay matrix");
_Static_assert(offsetof(IPAFilteredOverlayLayer, color_matrix_mode) == 144, "filtered overlay mode");
_Static_assert(offsetof(IPAFilteredOverlayLayer, reserved) == 148, "filtered overlay reserved");
#endif

typedef struct {
    uint32_t type, format, width, height, depth, levels, array_length, samples, usage;
    uint32_t swizzle; // MTLTextureSwizzle of each channel in a byte, red lowest, XOR 0x05040302
} IPAMetalTextureDescriptor;
typedef struct {
    IPAMetalTextureDescriptor info;
    uint32_t level, slice, plane; // in the parent
} IPAMetalTextureView;

typedef struct {
    uint32_t x, y, z, width, height, depth, level, slice;
    uint64_t bytes, row_stride, image_stride;
} IPAMetalTransfer;

typedef struct { uint64_t size, align; } IPAMetalAllocation;
typedef struct {
    uint64_t source, source_length, options, options_length, result, result_capacity;
} IPAMetalLibraryRequest;
typedef struct {
    uint64_t library, index, vertex; // vertex: the translated vertex function in front of a fragment function
    uint32_t threadgroup[3], partial;
    uint64_t error, error_capacity;  // text for a link error, when 0 is returned
    uint64_t linkage;                // result: identity of a vertex function's outputs
    uint64_t max_total_threads;      // result: 0 when the kernel does not state it
    // MTLFunctionConstantValues of the function (air_constants.h
    // read_constant_values); 0, 0 when it was made without values.
    uint64_t constants, constants_length;
    // Kernel: setThreadgroupMemoryLength:atIndex: in bytes, for the
    // [[threadgroup(n)]] pointer arguments; 0 where none was set.
    uint32_t threadgroup_memory[32];
    uint32_t point_size; // result: the vertex function writes [[point_size]]
    // Fragment: the pipeline's rasterSampleCount. Framebuffer fetch reads the
    // current sample of a multisample attachment.
    uint32_t samples;
} IPAMetalTranslation;
enum IPAMetalHeapMetricKind { IPAMetalHeapSize, IPAMetalHeapUsed, IPAMetalHeapLargest };

typedef struct {
    uint32_t min_filter, mag_filter, mip_filter, anisotropy, address[3], border, compare;
    float lod_min, lod_max;
} IPAMetalSamplerInfo;
typedef struct {
    uint32_t stencil_fail, depth_fail, pass, compare, read_mask, write_mask;
} IPAMetalStencilFace;
typedef struct {
    uint32_t compare, write;
    IPAMetalStencilFace front, back;
} IPAMetalDepthInfo;

typedef struct {
    uint32_t format, mask, blend, src_rgb, dst_rgb, rgb_op, src_alpha, dst_alpha, alpha_op;
} IPAMetalColorTarget;
typedef struct { uint32_t format, offset, slot; } IPAMetalAttribute;
typedef struct { uint32_t stride, step, rate; } IPAMetalVertexLayout;
typedef struct {
    uint64_t vertex, fragment;
    IPAMetalColorTarget colors[8];
    IPAMetalAttribute attributes[31];
    IPAMetalVertexLayout layouts[31];
    uint32_t depth_format, stencil_format, samples, topology, alpha_to_coverage, rasterization;
    uint32_t gl_clip; // SPI openGLModeEnabled: clip space z in [-w, w]
    uint32_t clip_distances; // SPI clipDistanceEnableMask (0xff for a new descriptor)
    uint32_t depth_stencil_write_disabled; // SPI: the pipeline writes neither depth nor stencil
} IPAMetalPipelineInfo;

typedef struct {
    uint64_t texture;
    float color[4];
} IPAMetalClear;

typedef struct {
    uint64_t source, destination, source_offset, destination_offset, length;
    uint8_t fill_value;
} IPAMetalBufferCopy;

typedef struct {
    uint64_t buffer, texture, offset, options;
    IPAMetalTransfer region;
} IPAMetalBufferTextureCopy;
typedef struct { uint64_t handle, offset; } IPAMetalBufferBinding;
// Argument buffers. A resource member holds one 64-bit handle for each element:
// a buffer's gpuAddress (its handle above IPAMetalAddressOffsetBits, plus the
// byte offset) or a texture's or sampler's gpuResourceID (its handle).
#define IPAMetalAddressOffsetBits 36
typedef struct {
    uint32_t id, kind, offset, count, size; // kind: 0 buffer, 1 texture, 2 sampler, 3 constant data
} IPAMetalArgumentMember;
typedef struct {
    uint64_t library, index; // a function of a precompiled library
    uint32_t buffer_index, capacity;
    uint64_t members;        // array of `capacity` IPAMetalArgumentMember
    uint32_t length, alignment, count; // out; count may exceed capacity
    uint32_t reserved;
} IPAMetalArgumentQuery;
// The declared resource arguments of a function of a precompiled library, as
// a UTF-8 JSON array (the "arguments" of a function compiled from source).
typedef struct {
    uint64_t library, index;
    uint64_t result, result_capacity; // written only when the JSON fits
} IPAMetalArgumentsRequest;
typedef struct {
    IPAMetalBufferBinding buffers[31];
    uint64_t textures[128], samplers[16];
} IPAMetalStageBindings;
typedef struct {
    uint64_t function;
    IPAMetalStageBindings bindings;
    uint32_t groups[3], grid[3];
    uint64_t indirect_buffer, indirect_offset; // group counts
} IPAMetalDispatch;
typedef struct {
    uint64_t pipeline, color[8], depth_texture, depth_state, index_buffer, index_offset;
    IPAMetalStageBindings stages[2];
    uint32_t primitive, first, count, instances, base_instance, index_type, cull, winding, stencil_ref;
    int32_t base_vertex;
    double viewport[6];
    uint32_t scissor[4];
    float blend_color[4];
    float depth_bias, slope_scale, bias_clamp;
    uint32_t fill_mode, clip_mode;
    uint32_t provoking_vertex; // SPI MTLProvokingVertexMode: 0 first (Metal's default), 1 last (OpenGL)
    uint32_t no_restart;       // SPI setPrimitiveRestartEnabled:NO
    uint32_t point_coord_flip; // SPI MTLRenderPassDescriptor pointCoordYFlipEnabled
    // SPI yInvert of the attachments: their height in pixels, else 0. The
    // viewport and scissor arrive already flipped (Metal.m); the host flips
    // the winding, [[position]].y, dfdy and point coordinates back.
    uint32_t y_invert;
    uint64_t indirect_buffer, indirect_offset; // MTLDraw(Indexed)PrimitivesIndirectArguments
} IPAMetalDraw;
typedef struct {
    uint64_t source, destination;
    uint32_t source_level, source_slice, destination_level, destination_slice, from[3], to[3], size[3];
} IPAMetalTextureCopy;
typedef struct { uint64_t texture; float depth; uint32_t stencil, flags; } IPAMetalDepthClear;
enum IPAMetalCommandKind { IPAMetalClearColor = 1, IPAMetalCopyBuffer, IPAMetalFillBuffer,
    IPAMetalBufferToTexture, IPAMetalTextureToBuffer, IPAMetalDrawCall, IPAMetalClearDepthStencil,
    IPAMetalBeginGroup, IPAMetalEndGroup, IPAMetalSignpost, IPAMetalResolveColor, IPAMetalRasterDraw, IPAMetalDispatchCall,
    IPAMetalCopyTexture, IPAMetalGenerateMipmaps, // the latter uses clear.texture
    // Counts the samples that pass, as a 64-bit value in the buffer after completion.
    IPAMetalBeginVisibility, IPAMetalEndVisibility,
    // The depth plane of one whole subresource (image_copy source and
    // destination with their level and slice; ABI 10).
    IPAMetalCopyDepthPlane };
typedef struct {
    uint64_t kind;
    union { IPAMetalClear clear; IPAMetalBufferCopy copy; };
} IPAMetalCommandV1;
typedef struct {
    uint64_t kind;
    union { IPAMetalClear clear; IPAMetalBufferCopy copy; IPAMetalBufferTextureCopy texture_copy;
            uint64_t draw_address; IPAMetalDepthClear depth_clear; struct { uint64_t address, length; } label;
            struct { uint64_t source, destination; uint32_t destination_level, destination_slice; } resolve;
            IPAMetalTextureCopy image_copy; struct { uint64_t buffer, offset; uint32_t counting; } visibility; };
} IPAMetalCommand;

typedef struct {
    uint32_t x, y, width, height;
    uint64_t destination, row_bytes;
} IPAMetalReadRegion;
