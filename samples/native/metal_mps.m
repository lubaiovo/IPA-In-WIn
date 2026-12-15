#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <stdio.h>

int main(void) { @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    MPSImageGaussianBlur *blur = [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:1.25f];
    if (!blur || blur.device != dev || blur.sigma != 1.25f) return 1;
    puts("MPS Gaussian blur device and sigma 1.25 verified");
    return 0;
} }
