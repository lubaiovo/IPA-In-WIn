// Independent image requests. Run on a worker so UIKit can service the main queue.
#import <UIKit/UIKit.h>
#import <Vision/Vision.h>
#import <CoreML/CoreML.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>

static void errors(NSError *error) {
    for (int i = 0; error && i < 10; ++i, error = error.userInfo[NSUnderlyingErrorKey])
        printf("error %s/%ld %s\n", error.domain.UTF8String, (long)error.code, error.description.UTF8String);
}

static void model(NSString *step) {
    NSError *e = nil;
    NSURL *source = [NSBundle.mainBundle URLForResource:@"relu" withExtension:@"mlmodel"];
    NSURL *url = [MLModel compileModelAtURL:source error:&e];
    if (!url) { puts("compile failed"); return errors(e); }
    MLModelConfiguration *config = [MLModelConfiguration new];
    config.computeUnits = [step isEqual:@"cpu"] ? MLComputeUnitsCPUOnly :
                          [step isEqual:@"gpu"] ? MLComputeUnitsCPUAndGPU : MLComputeUnitsAll;
    MLModel *m = [MLModel modelWithContentsOfURL:url configuration:config error:&e];
    if (!m) { puts("load failed"); return errors(e); }
    MLMultiArray *x = [[MLMultiArray alloc] initWithShape:@[@3] dataType:MLMultiArrayDataTypeFloat32 error:&e];
    if (!x) return errors(e);
    x[0] = @(-3); x[1] = @0; x[2] = @7;
    id input = [[MLDictionaryFeatureProvider alloc] initWithDictionary:@{@"x":x} error:&e];
    if (!input) return errors(e);
    id<MLFeatureProvider> result = [m predictionFromFeatures:input error:&e];
    if (!result) { puts("predict failed"); return errors(e); }
    MLMultiArray *y = [result featureValueForName:@"y"].multiArrayValue;
    if (y.count != 3) { puts("unexpected output shape"); return; }
    printf("result %s %ld %g %g %g\n", step.UTF8String, (long)y.count,
           y[0].doubleValue, y[1].doubleValue, y[2].doubleValue);
}

// The two barcode paths in 21D61 Vision (0x1a64ca95c and 0x1a64cb58c)
// request a full-range bi-planar buffer from VNImageBuffer.
@interface VNImageRequestHandler (Diagnostics)
- (id)imageBuffer;
@end
@protocol Crop
- (CVPixelBufferRef)croppedBufferWithWidth:(NSUInteger)w height:(NSUInteger)h format:(OSType)format
                                  cropRect:(CGRect)rect options:(NSDictionary *)opts error:(NSError **)error;
@end

static void rows(const char *name, const uint8_t *p, size_t w, size_t h, size_t stride) {
    for (size_t y = 0; y < h; ) {
        size_t end = y + 1;
        while (end < h && !memcmp(p + y * stride, p + end * stride, w)) ++end;
        NSData *row = [NSData dataWithBytes:p + y * stride length:w];
        printf("row %s %zu %s\n", name, end - y, [row base64EncodedStringWithOptions:0].UTF8String);
        y = end;
    }
}

static void gray(const char *name, CGImageRef image) {
    size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceGray();
    CGContextRef c = CGBitmapContextCreate(NULL, w, h, 8, 0, space, kCGImageAlphaNone);
    CGColorSpaceRelease(space);
    if (!c) return;
    CGContextDrawImage(c, CGRectMake(0, 0, w, h), image);
    rows(name, CGBitmapContextGetData(c), w, h, CGBitmapContextGetBytesPerRow(c));
    CGContextRelease(c);
}

static void inspect(CGImageRef input) {
    gray("canvas", input);
    VNImageRequestHandler *h = [[VNImageRequestHandler alloc] initWithCGImage:input options:@{}];
    id<Crop> source = [h imageBuffer];
    NSError *error = nil;
    CVPixelBufferRef b = [source croppedBufferWithWidth:480 height:480 format:kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                                              cropRect:CGRectMake(0, 0, 480, 480) options:nil error:&error];
    if (!b) return errors(error);
    if (!CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly)) {
        rows("luma", CVPixelBufferGetBaseAddressOfPlane(b, 0), CVPixelBufferGetWidthOfPlane(b, 0),
             CVPixelBufferGetHeightOfPlane(b, 0), CVPixelBufferGetBytesPerRowOfPlane(b, 0));
        CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    }
    CVPixelBufferRelease(b);
}

static UIImage *image(NSString *step) {
    BOOL qr = [@[@"ci", @"qr", @"rotate"] containsObject:step];
    BOOL code = [step isEqual:@"code"];
    UIGraphicsBeginImageContextWithOptions(CGSizeMake(480, 480), YES, 1);
    [UIColor.whiteColor setFill];
    UIRectFill(CGRectMake(0, 0, 480, 480));
    if ([step isEqual:@"rotate"]) {
        CGContextRef ctx = UIGraphicsGetCurrentContext();
        CGContextTranslateCTM(ctx, 480, 0);
        CGContextRotateCTM(ctx, M_PI_2);
    }
    if (qr || code) {
        CIFilter *filter = [CIFilter filterWithName:qr ? @"CIQRCodeGenerator" : @"CICode128BarcodeGenerator"];
        [filter setValue:[@"Offline" dataUsingEncoding:NSUTF8StringEncoding] forKey:@"inputMessage"];
        CIImage *ci = [filter.outputImage imageByApplyingTransform:CGAffineTransformMakeScale(qr ? 10 : 3, qr ? 10 : 5)];
        CGImageRef bits = [[CIContext contextWithOptions:nil] createCGImage:ci fromRect:ci.extent];
        if (!bits) { UIGraphicsEndImageContext(); return nil; }
        if ([step isEqual:@"qr"]) gray("scaled", bits);
        [[UIImage imageWithCGImage:bits] drawAtPoint:CGPointMake(qr ? 60 : 20, 60)];
        CGImageRelease(bits);
    } else if ([step isEqual:@"ean"]) {
        NSString *bars = [NSString stringWithContentsOfURL:[NSBundle.mainBundle URLForResource:@"ean" withExtension:@"txt"]
                                                  encoding:NSASCIIStringEncoding error:nil];
        [UIColor.blackColor setFill];
        for (NSUInteger i = 0; i < bars.length; ++i)
            if ([bars characterAtIndex:i] == '1') UIRectFill(CGRectMake(50 + 4 * i, 140, 4, 180));
    } else {
        BOOL sentence = [step isEqual:@"fastLine"];
        NSString *line = [step isEqual:@"zh"] ? @"中文识别" : sentence ? @"Hello World" : @"Offline";
        UIFont *font = [UIFont systemFontOfSize:sentence ? 56 : 80];
        [line drawAtPoint:CGPointMake(80, 160) withAttributes:@{NSFontAttributeName:font}];
    }
    UIImage *input = UIGraphicsGetImageFromCurrentImageContext();
    UIGraphicsEndImageContext();
    return input;
}

static void probe(NSString *step) {
    if ([@[@"cpu", @"gpu", @"all"] containsObject:step]) return model(step);
    if ([step isEqual:@"library"]) {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        // 21D61 Espresso 0x1979521e8..22c uses URLWithString: for an absolute path.
        NSString *path = @"/System/Library/PrivateFrameworks/Espresso.framework/default.metallib";
        NSURL *plain = [NSURL URLWithString:path];
        NSURL *file = [NSURL fileURLWithPath:path];
        printf("paths %s %s\n", plain.fileSystemRepresentation, file.fileSystemRepresentation);
        NSError *error = nil;
        id<MTLLibrary> a = [device newLibraryWithURL:plain error:&error];
        if (!a) errors(error);
        error = nil;
        id<MTLLibrary> b = [device newLibraryWithURL:file error:&error];
        if (!b) errors(error);
        // Compare the actual guest open error and check that a network-path
        // reference cannot substitute the local file. No scheme or network IO.
        NSString *missing = [path stringByAppendingString:@".missing"];
        NSError *bareError = nil, *fileError = nil;
        if ([device newLibraryWithURL:[NSURL URLWithString:missing] error:&bareError] ||
            [device newLibraryWithURL:[NSURL fileURLWithPath:missing] error:&fileError] ||
            ![bareError.domain isEqual:fileError.domain] || bareError.code != fileError.code ||
            [device newLibraryWithURL:[NSURL URLWithString:[@"//invalid" stringByAppendingString:path]] error:NULL]) {
            puts("error library URL classification");
        }
        printf("missing %s %ld\n", bareError.domain.UTF8String, (long)bareError.code);
        printf("result library %lu %lu %d\n", (unsigned long)a.functionNames.count, (unsigned long)b.functionNames.count,
               [a.functionNames isEqual:b.functionNames]);
        return;
    }
    __attribute__((objc_precise_lifetime)) UIImage *source = image(step);
    CGImageRef input = source.CGImage;
    if (!input) { puts("no image"); return; }
    if ([step isEqual:@"ci"]) {
        CIDetector *d = [CIDetector detectorOfType:CIDetectorTypeQRCode context:nil options:nil];
        NSArray *features = [d featuresInImage:[CIImage imageWithCGImage:input]];
        printf("result ci %d %lu %s\n", d != nil, (unsigned long)features.count,
               [(CIQRCodeFeature *)features.firstObject messageString].UTF8String ?: "-");
        return;
    }
    VNRequest *request;
    if ([@[@"fast", @"fastLine", @"accurate", @"zh"] containsObject:step]) {
        VNRecognizeTextRequest *ocr = [VNRecognizeTextRequest new];
        ocr.recognitionLevel = [step hasPrefix:@"fast"] ? VNRequestTextRecognitionLevelFast : VNRequestTextRecognitionLevelAccurate;
        if ([step isEqual:@"zh"]) ocr.recognitionLanguages = @[@"zh-Hans"];
        request = ocr;
    } else if ([step isEqual:@"face"]) request = [VNDetectFaceRectanglesRequest new];
    else if ([step isEqual:@"person"]) request = [VNGeneratePersonSegmentationRequest new];
    else request = [VNDetectBarcodesRequest new];
    if (getenv("CPU_ONLY")) request.usesCPUOnly = YES;
    VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:input options:@{}];
    NSError *error = nil;
    BOOL ok = [handler performRequests:@[request] error:&error];
    id first = request.results.firstObject;
    NSString *value = nil;
    if ([first isKindOfClass:VNRecognizedTextObservation.class])
        value = [[(VNRecognizedTextObservation *)first topCandidates:1].firstObject string];
    if ([first isKindOfClass:VNBarcodeObservation.class]) {
        VNBarcodeObservation *barcode = first;
        NSString *kind = [barcode.symbology isEqual:VNBarcodeSymbologyQR] ? @"QR" :
                         [barcode.symbology isEqual:VNBarcodeSymbologyEAN13] ? @"EAN13" :
                         [barcode.symbology isEqual:VNBarcodeSymbologyCode128] ? @"Code128" : barcode.symbology;
        value = [NSString stringWithFormat:@"%@ %@", kind, barcode.payloadStringValue];
    }
    if ([first isKindOfClass:VNPixelBufferObservation.class]) {
        CVPixelBufferRef mask = [(VNPixelBufferObservation *)first pixelBuffer];
        if (mask && CVPixelBufferGetPixelFormatType(mask) == kCVPixelFormatType_OneComponent8 &&
            !CVPixelBufferLockBaseAddress(mask, kCVPixelBufferLock_ReadOnly)) {
            size_t w = CVPixelBufferGetWidth(mask), h = CVPixelBufferGetHeight(mask);
            size_t stride = CVPixelBufferGetBytesPerRow(mask), foreground = 0;
            const uint8_t *p = CVPixelBufferGetBaseAddress(mask);
            for (size_t y = 0; y < h; ++y)
                for (size_t x = 0; x < w; ++x) foreground += p[y * stride + x] >= 128;
            CVPixelBufferUnlockBaseAddress(mask, kCVPixelBufferLock_ReadOnly);
            value = [NSString stringWithFormat:@"%zux%zu foreground=%zu", w, h, foreground];
        }
    }
    printf("result %s %d %lu %s\n", step.UTF8String, ok, (unsigned long)request.results.count, value.UTF8String ?: "-");
    errors(error);
    if ([step isEqual:@"qr"]) inspect(input);
}

@interface VisionSample : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation VisionSample
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        for (NSString *step in [@(getenv("STEPS")) componentsSeparatedByString:@","]) @autoreleasepool {
            printf("begin %s\n", step.UTF8String);
            @try { probe(step); }
            @catch (NSException *ex) { printf("exception %s\n", ex.description.UTF8String); }
        }
        puts("vision finished");
        exit(0);
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(VisionSample.class)); }
}
