// Public VTPixelTransferSession and IOSurface pixel buffers. Neutral full-range
// chroma makes the expected RGB independent of the selected YCbCr matrix.
#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <math.h>

static unsigned gray(unsigned x, unsigned y, unsigned round, BOOL detail) {
    if (detail) return (13*x + 47*y + round*71) & 255;
    static const unsigned levels[] = {0, 45, 90, 143, 198, 255};
    return levels[((x / 32) + (y / 24) + round) % 6];
}

static void chroma(unsigned x, unsigned y, unsigned round, BOOL detail, uint8_t *pair) {
    if (detail) {
        // Change Cb at every 2x2 cell, with a different Cr pattern.
        pair[0] = 40 + ((x/2*37 + y/2*23 + round*11) % 176);
        pair[1] = 40 + ((x/2*11 + y/2*79 + round*41) % 176);
        return;
    }
    static const uint8_t colors[][2] = {{128,128},{60,100},{163,85},{90,175},{170,155},{180,70}};
    const unsigned index = ((x/32) + (y/24)*3 + round) % 6;
    memcpy(pair,colors[index],2);
}

static int byte(double v) {
    return v <= 0 ? 0 : v >= 255 ? 255 : (int)lround(v);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        // 21D61 VideoToolbox exports. Create (image +0x346b68)
        // uses x2 for the output, x1 for optional settings.
        // TransferImageSync checks the session, both CVPixelBuffer type IDs
        // and an optional CFDictionary in x3 before calling the transfer.
        const BOOL metal = argc >= 2 && strcmp(argv[1],"metal") == 0;
        const BOOL video = argc >= 3 && strcmp(argv[2],"video") == 0;
        const BOOL color = video || (argc >= 3 && strcmp(argv[2],"color") == 0);
        const BOOL detail = argc >= 4 && strcmp(argv[3],"detail") == 0;
        if (detail) puts("pixel detail 1x1 Y and 2x2 CbCr");
        const unsigned W = color ? 322 : 640, H = color ? 242 : 480;
        typedef OSStatus (*Create)(CFAllocatorRef, CFDictionaryRef, CFTypeRef *);
        typedef OSStatus (*Transfer)(CFTypeRef, CVPixelBufferRef, CVPixelBufferRef, CFDictionaryRef);
        Create create = dlsym(RTLD_DEFAULT,"VTMetalTransferSessionCreate");
        Transfer transfer = dlsym(RTLD_DEFAULT,"VTMetalTransferSessionTransferImageSync");
        if (metal && (!create || !transfer)) return 9;
        VTPixelTransferSessionRef session = NULL;
        CFTypeRef gpu = NULL;
        OSStatus err = metal ? create(NULL,NULL,&gpu) : VTPixelTransferSessionCreate(NULL, &session);
        if (err || (metal ? !gpu : !session)) { printf("create %d\n",(int)err); return 1; }
        NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{},
                                (id)kCVPixelBufferMetalCompatibilityKey:@YES};
        CVPixelBufferRef src = NULL, dst = NULL;
        const OSType input = video ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange :
                                     kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
        if (CVPixelBufferCreate(NULL,W,H,input,
                                (__bridge CFDictionaryRef)attrs,&src) ||
            CVPixelBufferCreate(NULL,W,H,kCVPixelFormatType_32BGRA,(__bridge CFDictionaryRef)attrs,&dst)) return 2;
        if (color)
            CVBufferSetAttachment(src,kCVImageBufferYCbCrMatrixKey,kCVImageBufferYCbCrMatrix_ITU_R_709_2,
                                  kCVAttachmentMode_ShouldPropagate);
        for (unsigned n=0; n<2; ++n) {
            if (CVPixelBufferLockBaseAddress(src,0)) return 3;
            uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(src,0);
            uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(src,1);
            const size_t strideY = CVPixelBufferGetBytesPerRowOfPlane(src,0);
            const size_t strideUV = CVPixelBufferGetBytesPerRowOfPlane(src,1);
            if (!luma || !uv || strideY < W || strideUV < W) return 10;
            printf("input %ux%u rows %zu %zu\n",W,H,strideY,strideUV);
            for (unsigned y=0; y<H; ++y) {
                for (unsigned x=0; x<W; ++x) {
                    unsigned raw = gray(x,y,n,detail);
                    luma[x+y*strideY] = video ? 16+(raw*219+127)/255 : raw;
                }
                if (y<H/2) {
                    if (color) for (unsigned x=0; x<W; x+=2) chroma(x,2*y,n,detail,uv+y*strideUV+x);
                    else memset(uv+y*strideUV,128,W);
                }
            }
            if (CVPixelBufferUnlockBaseAddress(src,0)) return 4;
            err = metal ? transfer(gpu,src,dst,NULL) : VTPixelTransferSessionTransferImage(session,src,dst);
            if (err) { printf("transfer %d\n",(int)err); return 5; }
            if (CVPixelBufferLockBaseAddress(dst,kCVPixelBufferLock_ReadOnly)) return 6;
            const uint8_t *base = CVPixelBufferGetBaseAddress(dst);
            size_t stride = CVPixelBufferGetBytesPerRow(dst);
            int worst = 0;
            unsigned errors = 0;
            for (unsigned y=0; y<H; ++y) for (unsigned x=0; x<W; ++x) {
                const uint8_t *p = base + y*stride + 4*x;
                int level = gray(x,y,n,detail);
                int expected[3] = {level,level,level};
                if (color) {
                    // BT.709 inverse matrix in B,G,R order. Independently
                    // account for the 219 luma and 224 chroma code ranges.
                    uint8_t pair[2];
                    chroma(x,y,n,detail,pair);
                    double cb = pair[0]-128, cr = pair[1]-128, l = level;
                    if (video) {
                        l = round(level*219.0/255.0)*255.0/219.0;
                        cb *= 255.0/224.0;
                        cr *= 255.0/224.0;
                    }
                    expected[0] = byte(l+1.8556*cb);
                    expected[1] = byte(l-0.187324*cb-0.468124*cr);
                    expected[2] = byte(l+1.5748*cr);
                }
                int error = 0;
                for (unsigned c=0; c<3; ++c) {
                    int delta = abs(p[c]-expected[c]);
                    if (delta>error) error = delta;
                    if (delta>worst) worst = delta;
                }
                if (p[3]!=255 || error>2) {
                    if (++errors<=3)
                        printf("pixel %u %u round %u BGRA %u %u %u %u expected %d %d %d\n",x,y,n,
                               p[0],p[1],p[2],p[3],expected[0],expected[1],expected[2]);
                }
            }
            if (CVPixelBufferUnlockBaseAddress(dst,kCVPixelBufferLock_ReadOnly)) return 8;
            printf("round %u max error %d bad pixels %u\n",n,worst,errors);
            if (errors) return 7;
        }
        if (metal) CFRelease(gpu);
        else {
            VTPixelTransferSessionInvalidate(session);
            CFRelease(session);
        }
        CVPixelBufferRelease(src);
        CVPixelBufferRelease(dst);
        printf("pixel transfer %s to BGRA %u pixels verified\n",video ? "420v" : "420f",W*H*2);
        return 0;
    }
}
