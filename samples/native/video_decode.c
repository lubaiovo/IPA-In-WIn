// Decodes a generated H.264 stream with VTDecompressionSession and checks
// every output pixel. The stream is Baseline profile, 64x64, three IDR
// pictures made only of I_PCM macroblocks (ITU-T H.264 7.3.5, mb_type 25),
// so the decoded samples equal the coded ones exactly.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 64, H = 64, FRAMES = 3 };

static uint8_t luma(int k, int x, int y) { return (uint8_t)(16 + ((x * 3 + y * 5 + k * 40) % 200)); }
static uint8_t cb(int k, int x, int y) { return (uint8_t)(64 + ((x * 7 + y + k * 30) % 128)); }
static uint8_t cr(int k, int x, int y) { return (uint8_t)(64 + ((y * 9 + x + k * 50) % 128)); }

typedef struct { uint8_t data[16384]; size_t size; uint32_t acc; int bits; } Bits;
static void put_bit(Bits *b, int v) {
    b->acc = (b->acc << 1) | (uint32_t)(v & 1);
    if (++b->bits == 8) { b->data[b->size++] = (uint8_t)b->acc; b->acc = 0; b->bits = 0; }
}
static void put_bits(Bits *b, uint32_t v, int n) { for (int i = n - 1; i >= 0; --i) put_bit(b, (int)(v >> i) & 1); }
static void put_ue(Bits *b, uint32_t v) {
    int n = 0;
    for (uint32_t t = v + 1; t > 1; t >>= 1) ++n;
    put_bits(b, 0, n);
    put_bits(b, v + 1, n + 1);
}
static void put_se(Bits *b, int32_t v) { put_ue(b, v <= 0 ? (uint32_t)(-2 * v) : (uint32_t)(2 * v - 1)); }
static void align_zero(Bits *b) { while (b->bits) put_bit(b, 0); }
static void trailing(Bits *b) { put_bit(b, 1); align_zero(b); }

// NAL unit: header byte, then the RBSP with emulation prevention (7.4.1).
static size_t nal(uint8_t *out, int header, const Bits *rbsp) {
    size_t n = 0;
    int zeros = 0;
    out[n++] = (uint8_t)header;
    for (size_t i = 0; i < rbsp->size; ++i) {
        if (zeros == 2 && rbsp->data[i] <= 3) { out[n++] = 3; zeros = 0; }
        out[n++] = rbsp->data[i];
        zeros = rbsp->data[i] ? 0 : zeros + 1;
    }
    return n;
}

static uint8_t sps[64], pps[64], slices[FRAMES][16384];
static size_t sps_size, pps_size, slice_size[FRAMES];

static void build_stream(void) {
    Bits b = {0};
    put_bits(&b, 66, 8);  // profile_idc: Baseline
    put_bits(&b, 0xc0, 8); // constraint_set0/1
    put_bits(&b, 30, 8);  // level_idc 3.0
    put_ue(&b, 0);        // seq_parameter_set_id
    put_ue(&b, 0);        // log2_max_frame_num_minus4
    put_ue(&b, 2);        // pic_order_cnt_type: output order is decode order
    put_ue(&b, 1);        // max_num_ref_frames
    put_bit(&b, 0);       // gaps_in_frame_num_value_allowed_flag
    put_ue(&b, W / 16 - 1);
    put_ue(&b, H / 16 - 1);
    put_bit(&b, 1);       // frame_mbs_only_flag
    put_bit(&b, 1);       // direct_8x8_inference_flag
    put_bit(&b, 0);       // frame_cropping_flag
    put_bit(&b, 0);       // vui_parameters_present_flag
    trailing(&b);
    sps_size = nal(sps, 0x67, &b);

    memset(&b, 0, sizeof b);
    put_ue(&b, 0); put_ue(&b, 0); // pic and seq parameter set ids
    put_bit(&b, 0);       // entropy_coding_mode_flag: CAVLC
    put_bit(&b, 0);       // bottom_field_pic_order_in_frame_present_flag
    put_ue(&b, 0);        // num_slice_groups_minus1
    put_ue(&b, 0); put_ue(&b, 0); // num_ref_idx_l0/l1_default_active_minus1
    put_bit(&b, 0); put_bits(&b, 0, 2); // weighted prediction
    put_se(&b, 0); put_se(&b, 0); put_se(&b, 0); // pic_init_qp/qs, chroma_qp_index_offset
    put_bit(&b, 1);       // deblocking_filter_control_present_flag
    put_bit(&b, 0);       // constrained_intra_pred_flag
    put_bit(&b, 0);       // redundant_pic_cnt_present_flag
    trailing(&b);
    pps_size = nal(pps, 0x68, &b);

    for (int k = 0; k < FRAMES; ++k) {
        memset(&b, 0, sizeof b);
        put_ue(&b, 0);    // first_mb_in_slice
        put_ue(&b, 7);    // slice_type: I, all slices of the picture
        put_ue(&b, 0);    // pic_parameter_set_id
        put_bits(&b, 0, 4); // frame_num
        put_ue(&b, (uint32_t)k); // idr_pic_id differs between consecutive IDR pictures
        put_bit(&b, 0); put_bit(&b, 0); // no_output_of_prior_pics, long_term_reference
        put_se(&b, 0);    // slice_qp_delta
        put_ue(&b, 1);    // disable_deblocking_filter_idc
        for (int my = 0; my < H / 16; ++my)
            for (int mx = 0; mx < W / 16; ++mx) {
                put_ue(&b, 25); // I_PCM
                align_zero(&b);
                for (int y = 0; y < 16; ++y)
                    for (int x = 0; x < 16; ++x) put_bits(&b, luma(k, mx * 16 + x, my * 16 + y), 8);
                for (int y = 0; y < 8; ++y)
                    for (int x = 0; x < 8; ++x) put_bits(&b, cb(k, mx * 8 + x, my * 8 + y), 8);
                for (int y = 0; y < 8; ++y)
                    for (int x = 0; x < 8; ++x) put_bits(&b, cr(k, mx * 8 + x, my * 8 + y), 8);
            }
        trailing(&b);
        slice_size[k] = nal(slices[k], 0x65, &b);
    }
}

typedef struct {
    OSType format;
    int outputs, errors, order[FRAMES];
} Result;

static uint8_t clamp8(double v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : lround(v)); }

static int check_frame(Result *r, int k, CVPixelBufferRef image) {
    if (CVPixelBufferGetPixelFormatType(image) != r->format || CVPixelBufferGetWidth(image) != W ||
        CVPixelBufferGetHeight(image) != H) {
        printf("frame %d: format %08x %zux%zu\n", k, (unsigned)CVPixelBufferGetPixelFormatType(image),
               CVPixelBufferGetWidth(image), CVPixelBufferGetHeight(image));
        return 0;
    }
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return 0;
    int bad = 0;
    if (r->format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        const uint8_t *y_plane = CVPixelBufferGetBaseAddressOfPlane(image, 0);
        const uint8_t *c_plane = CVPixelBufferGetBaseAddressOfPlane(image, 1);
        const size_t y_row = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        const size_t c_row = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        for (int y = 0; y < H && !bad; ++y)
            for (int x = 0; x < W; ++x)
                if (y_plane[y * y_row + x] != luma(k, x, y)) {
                    printf("frame %d: luma (%d,%d) %u != %u\n", k, x, y, y_plane[y * y_row + x], luma(k, x, y));
                    bad = 1;
                    break;
                }
        for (int y = 0; y < H / 2 && !bad; ++y)
            for (int x = 0; x < W / 2; ++x)
                if (c_plane[y * c_row + 2 * x] != cb(k, x, y) || c_plane[y * c_row + 2 * x + 1] != cr(k, x, y)) {
                    printf("frame %d: chroma (%d,%d)\n", k, x, y);
                    bad = 1;
                    break;
                }
    } else {
        // ITU-R BT.601 video range, the default for standard-definition
        // content without colour description.
        const uint8_t *base = CVPixelBufferGetBaseAddress(image);
        const size_t row = CVPixelBufferGetBytesPerRow(image);
        for (int y = 0; y < H && !bad; ++y)
            for (int x = 0; x < W; ++x) {
                const double c = 1.164 * (luma(k, x, y) - 16), u = cb(k, x / 2, y / 2) - 128.0,
                             v = cr(k, x / 2, y / 2) - 128.0;
                const uint8_t want[3] = {clamp8(c + 2.018 * u), clamp8(c - 0.391 * u - 0.813 * v), clamp8(c + 1.596 * v)};
                const uint8_t *p = base + y * row + 4 * x;
                for (int i = 0; i < 3; ++i)
                    if (abs((int)p[i] - (int)want[i]) > 3) bad = 1;
                if (p[3] != 255) bad = 1;
                if (bad) {
                    printf("frame %d: BGRA (%d,%d) %u %u %u %u want %u %u %u\n", k, x, y, p[0], p[1], p[2], p[3],
                           want[0], want[1], want[2]);
                    break;
                }
            }
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    return !bad;
}

static void output(void *refcon, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image,
                   CMTime pts, CMTime duration) {
    (void)duration;
    Result *r = refcon;
    const int k = (int)(intptr_t)frame;
    if (status || !image || (flags & kVTDecodeInfo_FrameDropped)) {
        printf("frame %d: status %d flags %u image %p\n", k, (int)status, (unsigned)flags, (void *)image);
        r->errors++;
        return;
    }
    if (pts.value != k) {
        printf("frame %d: presentation time %lld\n", k, (long long)pts.value);
        r->errors++;
    }
    if (r->outputs < FRAMES) r->order[r->outputs] = k;
    r->outputs++;
    if (!check_frame(r, k, image)) r->errors++;
}

static int decode(OSType format, VTDecodeFrameFlags decode_flags, int *hardware) {
    const uint8_t *sets[2] = {sps, pps};
    const size_t sizes[2] = {sps_size, pps_size};
    CMVideoFormatDescriptionRef description = NULL;
    OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &description);
    if (status) { printf("format description: %d\n", (int)status); return 0; }

    CFMutableDictionaryRef attributes = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                                  &kCFTypeDictionaryValueCallBacks);
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &format);
    CFDictionarySetValue(attributes, kCVPixelBufferPixelFormatTypeKey, number);
    CFRelease(number);
    Result result = {format, 0, 0, {0}};
    VTDecompressionOutputCallbackRecord callback = {output, &result};
    VTDecompressionSessionRef session = NULL;
    status = VTDecompressionSessionCreate(NULL, description, NULL, attributes, &callback, &session);
    CFRelease(attributes);
    if (status) { printf("session: %d\n", (int)status); CFRelease(description); return 0; }

    CFBooleanRef accelerated = NULL;
    if (!VTSessionCopyProperty(session, CFSTR("UsingHardwareAcceleratedVideoDecoder"), NULL,
                               &accelerated) && accelerated) {
        *hardware = CFBooleanGetValue(accelerated);
        CFRelease(accelerated);
    }

    for (int k = 0; k < FRAMES && !status; ++k) {
        const size_t size = 4 + slice_size[k];
        uint8_t *sample = malloc(size);
        sample[0] = (uint8_t)(slice_size[k] >> 24); sample[1] = (uint8_t)(slice_size[k] >> 16);
        sample[2] = (uint8_t)(slice_size[k] >> 8); sample[3] = (uint8_t)slice_size[k];
        memcpy(sample + 4, slices[k], slice_size[k]);
        CMBlockBufferRef block = NULL;
        status = CMBlockBufferCreateWithMemoryBlock(NULL, sample, size, kCFAllocatorMalloc, NULL, 0, size, 0, &block);
        CMSampleBufferRef buffer = NULL;
        const CMSampleTimingInfo timing = {CMTimeMake(1, 30), CMTimeMake(k, 30), kCMTimeInvalid};
        if (!status) status = CMSampleBufferCreateReady(NULL, block, description, 1, 1, &timing, 1, &size, &buffer);
        VTDecodeInfoFlags info = 0;
        if (!status) status = VTDecompressionSessionDecodeFrame(session, buffer, decode_flags, (void *)(intptr_t)k, &info);
        if (status) printf("decode %d: %d\n", k, (int)status);
        if (buffer) CFRelease(buffer);
        if (block) CFRelease(block);
    }
    if (!status) status = VTDecompressionSessionFinishDelayedFrames(session);
    if (!status) status = VTDecompressionSessionWaitForAsynchronousFrames(session);
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(description);
    int ordered = 1;
    for (int k = 0; k < FRAMES && k < result.outputs; ++k) ordered &= result.order[k] == k;
    printf("%c%c%c%c: %d frames, %d errors, status %d%s\n", (char)(format >> 24), (char)(format >> 16),
           (char)(format >> 8), (char)format, result.outputs, result.errors, (int)status, ordered ? "" : ", out of order");
    return !status && !result.errors && result.outputs == FRAMES && ordered;
}

int main(void) {
    build_stream();
    // Answered in this process by the decoder registry, which loads the
    // paravirtualized decoders the host lists.
    printf("hardware decode supported: avc1=%d\n", (int)VTIsHardwareDecodeSupported(kCMVideoCodecType_H264));
    // The encoder registry asks the host for its encoders ('encs'); this host
    // lists none, so only encoders built into VideoToolbox can appear.
    CFArrayRef encoders = NULL;
    const OSStatus listed = VTCopyVideoEncoderList(NULL, &encoders);
    printf("encoder list: status %d, %ld encoders\n", (int)listed, encoders ? (long)CFArrayGetCount(encoders) : -1L);
    if (encoders) CFRelease(encoders);
    fflush(stdout);
    int hardware = 0;
    const int planar = decode(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 0, &hardware);
    const int bgra = decode(kCVPixelFormatType_32BGRA, kVTDecodeFrame_EnableAsynchronousDecompression, &hardware);
    if (!planar || !bgra) return 1;
    printf("video decode verified: 420v and BGRA, %d frames each, hardware decoder %d\n", FRAMES, hardware);
    return 0;
}
