// VTDecompressionSessionFinishDelayedFrames between pictures that are made
// from the ones before them. mediaplaybackd calls it behind the first picture
// of a movie and goes on with the next: the decoder has to give out what is
// late and to keep its reference pictures. The streams are generated (ITU-T
// H.264, 64x64): one IDR picture of I_PCM macroblocks, then P pictures that
// replace one macroblock and skip the others, so each shows what all before it
// have left. The first stream comes out in the order of decoding, as software
// encoders write it (Kwaiying's exports have one IDR picture for a whole
// movie); in the second every other picture is shown before its reference. The
// third has another IDR picture, with parameter sets before the access unit
// delimiter that has to be first (7.4.1.2.3), as in a movie of iQIYI's.
// Without the asynchronous flag VTDecompressionSessionDecodeFrame returns
// behind the call back of its frame: ijkplayer gives each picture the time of
// the call that is under way.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 64, H = 64, FRAMES = 41, AGAIN = 20, LUMA = W * H, PICTURE = LUMA * 3 / 2 };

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

static uint8_t sps[64], pps[64], *units[FRAMES], pictures[FRAMES][PICTURE];
static size_t sps_size, pps_size, unit_size[FRAMES];
static int shown[FRAMES]; // the place of a picture in the order of output

static uint8_t sample(int k, int plane, int x, int y) { return (uint8_t)(32 + (x * (3 + plane) + y * 5 + k * 37 + plane * 50) % 190); }

// One I_PCM macroblock of picture k, into the stream and into the picture.
static void pcm(Bits *b, int k, int mb, uint32_t type) {
    const int mx = mb % (W / 16), my = mb / (W / 16);
    put_ue(b, type);
    align_zero(b);
    for (int plane = 0; plane < 3; ++plane) {
        const int size = plane ? 8 : 16;
        for (int y = my * size; y < (my + 1) * size; ++y)
            for (int x = mx * size; x < (mx + 1) * size; ++x) {
                const uint8_t v = sample(k, plane, x, y);
                put_bits(b, v, 8);
                if (plane) pictures[k][LUMA + y * W + 2 * x + plane - 1] = v;
                else pictures[k][y * W + x] = v;
            }
    }
}

// A NAL unit behind its length.
static size_t counted(uint8_t *out, const uint8_t *unit, size_t size) {
    for (int i = 0; i < 4; ++i) out[i] = (uint8_t)(size >> (24 - 8 * i));
    memcpy(out + 4, unit, size);
    return size + 4;
}

static void build_stream(int reordered, int twice) {
    static Bits b;
    memset(&b, 0, sizeof b);
    put_bits(&b, reordered ? 77 : 66, 8);   // profile_idc: Main or Baseline
    put_bits(&b, reordered ? 0 : 0xc0, 8);  // constraint_set0/1
    put_bits(&b, 30, 8);                    // level_idc 3.0
    put_ue(&b, 0);                          // seq_parameter_set_id
    put_ue(&b, 0);                          // log2_max_frame_num_minus4
    put_ue(&b, reordered ? 0 : 2);          // pic_order_cnt_type
    if (reordered) put_ue(&b, 4);           // log2_max_pic_order_cnt_lsb_minus4
    put_ue(&b, 1);                          // max_num_ref_frames
    put_bit(&b, 0);                         // gaps_in_frame_num_value_allowed_flag
    put_ue(&b, W / 16 - 1);
    put_ue(&b, H / 16 - 1);
    put_bit(&b, 1);                         // frame_mbs_only_flag
    put_bit(&b, 1);                         // direct_8x8_inference_flag
    put_bit(&b, 0);                         // frame_cropping_flag
    put_bit(&b, 0);                         // vui_parameters_present_flag
    trailing(&b);
    sps_size = nal(sps, 0x67, &b);

    memset(&b, 0, sizeof b);
    put_ue(&b, 0); put_ue(&b, 0);           // pic and seq parameter set ids
    put_bit(&b, 0);                         // entropy_coding_mode_flag: CAVLC
    put_bit(&b, 0);                         // bottom_field_pic_order_in_frame_present_flag
    put_ue(&b, 0);                          // num_slice_groups_minus1
    put_ue(&b, 0); put_ue(&b, 0);           // num_ref_idx_l0/l1_default_active_minus1
    put_bit(&b, 0); put_bits(&b, 0, 2);     // weighted prediction
    put_se(&b, 0); put_se(&b, 0); put_se(&b, 0); // pic_init_qp/qs, chroma_qp_index_offset
    put_bit(&b, 1);                         // deblocking_filter_control_present_flag
    put_bit(&b, 0);                         // constrained_intra_pred_flag
    put_bit(&b, 0);                         // redundant_pic_cnt_present_flag
    trailing(&b);
    pps_size = nal(pps, 0x68, &b);

    int reference = 0, frame_num = 0; // of the picture to come
    for (int k = 0; k < FRAMES; ++k) {
        // Decoded 0 2 1 4 3 ...; the odd ones refer to the one before them and nothing refers to them.
        shown[k] = !reordered || !k ? k : k % 2 ? k + 1 : k - 1;
        const int kept = !reordered || !k || k % 2, idr = !k || (twice && k == AGAIN);
        if (idr) frame_num = 0;
        memset(&b, 0, sizeof b);
        put_ue(&b, 0);                      // first_mb_in_slice
        put_ue(&b, idr ? 7 : 5);            // slice_type: all of the picture P or I
        put_ue(&b, 0);                      // pic_parameter_set_id
        put_bits(&b, (uint32_t)frame_num & 15, 4);
        if (idr) put_ue(&b, k ? 1 : 0);     // idr_pic_id
        if (reordered) put_bits(&b, (uint32_t)shown[k] * 2, 8); // pic_order_cnt_lsb
        if (!idr) { put_bit(&b, 0); put_bit(&b, 0); } // num_ref_idx_active_override, ref_pic_list_modification_flag_l0
        if (idr) { put_bit(&b, 0); put_bit(&b, 0); } // no_output_of_prior_pics, long_term_reference
        else if (kept) put_bit(&b, 0);      // adaptive_ref_pic_marking_mode_flag
        put_se(&b, 0);                      // slice_qp_delta
        put_ue(&b, 1);                      // disable_deblocking_filter_idc
        const int count = W * H / 256;
        if (idr) for (int mb = 0; mb < count; ++mb) pcm(&b, k, mb, 25);
        else {
            const int mb = k * 5 % count;
            memcpy(pictures[k], pictures[reference], PICTURE);
            put_ue(&b, (uint32_t)mb);       // mb_skip_run
            pcm(&b, k, mb, 5 + 25);         // the I types follow the five P types
            if (mb + 1 < count) put_ue(&b, (uint32_t)(count - mb - 1));
        }
        trailing(&b);
        static uint8_t slice[sizeof b.data * 3 / 2 + 8];
        const size_t size = nal(slice, idr ? 0x65 : kept ? 0x41 : 0x01, &b);
        free(units[k]);
        uint8_t *to = units[k] = malloc(size + 512);
        if (twice && k == AGAIN) {
            to += counted(to, sps, sps_size);
            to += counted(to, pps, pps_size);
            to += counted(to, (const uint8_t[]){0x09, 0xf0}, 2);
            to += counted(to, sps, sps_size);
            to += counted(to, pps, pps_size);
        }
        to += counted(to, slice, size);
        unit_size[k] = (size_t)(to - units[k]);
        if (kept) { reference = k; ++frame_num; }
    }
}

static int outputs, errors, current, seen[FRAMES];
static void output(void *refcon, void *frame, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime duration) {
    (void)refcon; (void)duration;
    const int k = (int)(intptr_t)frame;
    ++outputs;
    if (current >= 0 && k != current) { printf("picture %d during the call for %d\n", k, current); ++errors; }
    if (seen[k]++) { printf("picture %d again\n", k); ++errors; }
    if (status || !image || (flags & kVTDecodeInfo_FrameDropped) || pts.value != shown[k]) {
        printf("picture %d: status %d flags %u image %d time %lld\n", k, (int)status, (unsigned)flags, image != NULL, (long long)pts.value);
        ++errors;
        return;
    }
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) { ++errors; return; }
    int wrong = 0;
    for (int plane = 0; plane < 2; ++plane) {
        const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, (size_t)plane);
        const size_t row = CVPixelBufferGetBytesPerRowOfPlane(image, (size_t)plane);
        for (int y = 0; y < (plane ? H / 2 : H); ++y)
            for (int x = 0; x < W; ++x) wrong += base[(size_t)y * row + (size_t)x] != pictures[k][plane * LUMA + y * W + x];
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    if (wrong) { printf("picture %d: %d samples wrong\n", k, wrong); ++errors; }
}

// `drains` has a bit for every picture behind which the late ones are asked for.
static int decode(const char *title, uint64_t drains, int waits) {
    const uint8_t *sets[2] = {sps, pps};
    const size_t sizes[2] = {sps_size, pps_size};
    CMVideoFormatDescriptionRef description = NULL;
    OSStatus status = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, sets, sizes, 4, &description);
    if (status) { printf("format description: %d\n", (int)status); return 0; }
    const int format = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &format);
    CFDictionaryRef attributes = CFDictionaryCreate(NULL, (const void *[]){kCVPixelBufferPixelFormatTypeKey}, (const void *[]){number}, 1,
                                                    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(number);
    VTDecompressionOutputCallbackRecord callback = {output, NULL};
    VTDecompressionSessionRef session = NULL;
    status = VTDecompressionSessionCreate(NULL, description, NULL, attributes, &callback, &session);
    CFRelease(attributes);
    if (status) { printf("session: %d\n", (int)status); CFRelease(description); return 0; }
    outputs = errors = 0;
    current = -1;
    memset(seen, 0, sizeof seen);
    for (int k = 0; k < FRAMES && !status; ++k) {
        const size_t size = unit_size[k];
        uint8_t *unit = malloc(size);
        memcpy(unit, units[k], size);
        CMBlockBufferRef block = NULL;
        status = CMBlockBufferCreateWithMemoryBlock(NULL, unit, size, kCFAllocatorMalloc, NULL, 0, size, 0, &block);
        CMSampleBufferRef buffer = NULL;
        const CMSampleTimingInfo timing = {CMTimeMake(1, 30), CMTimeMake(shown[k], 30), CMTimeMake(k, 30)};
        if (!status) status = CMSampleBufferCreateReady(NULL, block, description, 1, 1, &timing, 1, &size, &buffer);
        if (waits) current = k;
        if (!status) status = VTDecompressionSessionDecodeFrame(session, buffer, waits ? 0 : kVTDecodeFrame_EnableAsynchronousDecompression,
                                                                (void *)(intptr_t)k, NULL);
        if (waits && outputs != k + 1) { printf("%s: %d pictures at the return for picture %d\n", title, outputs, k); ++errors; }
        if (buffer) CFRelease(buffer);
        if (block) CFRelease(block);
        if (status || !(drains >> k & 1 || k == FRAMES - 1)) continue;
        status = VTDecompressionSessionFinishDelayedFrames(session);
        if (!status) status = VTDecompressionSessionWaitForAsynchronousFrames(session);
        if (outputs != k + 1) { printf("%s: %d pictures behind picture %d\n", title, outputs, k); ++errors; }
    }
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CFRelease(description);
    printf("%s: %d pictures, %d errors, status %d\n", title, outputs, errors, (int)status);
    return !status && !errors && outputs == FRAMES;
}

int main(void) {
    int good = 1;
    for (int reordered = 0; reordered < 2; ++reordered) {
        build_stream(reordered, 0);
        good &= decode(reordered ? "reordered" : "in order", 0, 0);
        good &= decode(reordered ? "reordered, asked at the start" : "in order, asked at the start", 0x7, 0);
        good &= decode(reordered ? "reordered, asked in the middle" : "in order, asked in the middle", 1ull << 9 | 1ull << 10 | 1ull << 23 | 1ull << 30, 0);
    }
    for (int reordered = 0; reordered < 2; ++reordered) {
        build_stream(reordered, 0);
        good &= decode(reordered ? "reordered, one at a time" : "in order, one at a time", 0, 1);
    }
    build_stream(0, 1);
    good &= decode("two IDR pictures", 0, 0);
    good &= decode("two IDR pictures, asked behind the second", 1ull << AGAIN | 1ull << (AGAIN + 3), 0);
    if (!good) return 1;
    puts("PASS video drains");
    return 0;
}
