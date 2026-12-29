// The H13 slot of FigCaptureGetCaptureDeviceCreateFunction is unused on D84.
// Virtual capture plug-in for mediaserverd.
#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include "../scenehost/HostCall.h"
#include "camera_bridge.h"

// 21D61 CMCapture: CMIOExtensionFigCaptureDeviceCreate 0x1a7e71838,
// CMIOExtensionFigCaptureStreamCreate 0x1a7ea443c. CMDerivedObjectCreate
// uses the class IDs registered by CMCapture, not new CF types.
typedef struct {
    CFDictionaryRef values, supported;
    CFTypeRef output;
    atomic_bool invalid;
} Storage;

typedef OSStatus (*Action)(CFTypeRef);
typedef struct {
    uintptr_t version, size;
    void *reserved;
    Action invalidate;
    void (*finalize)(CFTypeRef);
    void *debug;
    OSStatus (*copy)(CFTypeRef, CFStringRef, CFAllocatorRef, CFTypeRef *);
    OSStatus (*set)(CFTypeRef, CFStringRef, CFTypeRef);
    void *unused[5];
} Base;
typedef struct {
    uintptr_t version;
    Action first, second;
    OSStatus (*attach)(CFTypeRef, CMSampleBufferRef, CFDictionaryRef);
    void *reserved;
} Derived;
typedef struct {
    uintptr_t reserved;
    const Base *base;
    const void *derived;
} VTable;
_Static_assert(sizeof(Base) == 0x68 && sizeof(Derived) == 0x28, "CMCapture 21D61");

static Storage *(*storage)(CFTypeRef);
static OSStatus (*createObject)(CFAllocatorRef, const VTable *, uintptr_t, CFTypeRef *);
static uintptr_t (*deviceID)(void), (*streamID)(void);

static bool bindClasses(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LOCAL);
        void *capture = dlopen("/System/Library/PrivateFrameworks/CMCapture.framework/CMCapture", RTLD_LOCAL);
        if (!cm || !capture) return;
        storage = dlsym(cm, "CMBaseObjectGetDerivedStorage");
        createObject = dlsym(cm, "CMDerivedObjectCreate");
        deviceID = dlsym(capture, "FigCaptureDeviceGetClassID");
        streamID = dlsym(capture, "FigCaptureStreamGetClassID");
    });
    return storage && createObject && deviceID && streamID;
}

enum {
    Unsupported = -12787, // CMIOExtensionFigCaptureDeviceCopyProperty 0x1a7e72308
    Invalidated = -12785, // CMIOExtensionFigCaptureStreamStart 0x1a7ea9fa8
};

// BWMultiStreamCameraSourceNode 0x1a7fa48a4 expects the per-output
// attachments to describe the same conversion used to fill each buffer.
static NSDictionary *colors(void) {
    return @{(id)kCVImageBufferYCbCrMatrixKey: (id)kCVImageBufferYCbCrMatrix_ITU_R_601_4,
             (id)kCVImageBufferColorPrimariesKey: (id)kCVImageBufferColorPrimaries_ITU_R_709_2,
             (id)kCVImageBufferTransferFunctionKey: (id)kCVImageBufferTransferFunction_ITU_R_709_2};
}

// CMIOExtensionFigCaptureStream 0x1a7ea6cc0..7280. Handlers arrive in
// separate per-output dictionaries. The pool is supplied by CMCapture.
@interface IPAVideoStream : NSObject
@property(nonatomic, copy) NSDictionary *configurations, *handlers, *enabled;
@property(nonatomic, strong) dispatch_source_t timer;
@property(nonatomic) BOOL invalid;
@property(nonatomic) NSUInteger formatIndex;
@property(nonatomic) NSUInteger remaining, sequence;
@property(nonatomic) BOOL bracket;
@property(nonatomic, strong) id latest;
@property(nonatomic) CMTime latestPTS;
@property(nonatomic) uint64_t generation;
@end

@implementation IPAVideoStream
- (int64_t)source:(unsigned)step buffer:(IPACameraBuffer *)buffer {
    return (int64_t)ipa_host(IPACameraSource, step, (uintptr_t)(__bridge void *)self, (uintptr_t)buffer);
}

// 8-bit samples of a 4:2:0 buffer in the other range of values. The preview
// of a session often asks for 420v and its photo output for 420f: the outputs
// of a sensor have formats of their own.
static void rangeTable(uint8_t table[256], BOOL full, BOOL chroma) {
    const double zero = chroma ? 128 : 0, low = chroma ? 128 : 16, scale = chroma ? 224.0 / 255 : 219.0 / 255;
    for (int i = 0; i < 256; ++i) {
        const double v = full ? (i - low) / scale + zero : (i - zero) * scale + low;
        table[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v + 0.5);
    }
}

// The StillImage handler registered at 0x1a7fa08a0 takes its own pixel
// buffer and the sensor PTS. Never alias mutable video attachments.
- (void)deliverPhoto:(CVPixelBufferRef)video at:(CMTime)pts {
    void (^still)(CVPixelBufferRef, CMTime) = _handlers[@"StillImage"][@"PixelBufferHandler"];
    CVPixelBufferPoolRef pool = (__bridge CVPixelBufferPoolRef)_configurations[@"StillImage"][@"BufferPool"];
    CVPixelBufferRef photo = NULL;
    if (!still || !pool || CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &photo)) return;
    const size_t width = CVPixelBufferGetWidth(video);
    const size_t height = CVPixelBufferGetHeight(video);
    const OSType from = CVPixelBufferGetPixelFormatType(video), to = CVPixelBufferGetPixelFormatType(photo);
    BOOL copied = NO;
    if (CVPixelBufferGetPlaneCount(photo) == 2 && (to == '420v' || to == '420f') &&
        CVPixelBufferGetWidth(photo) == width && CVPixelBufferGetHeight(photo) == height &&
        !CVPixelBufferLockBaseAddress(video, kCVPixelBufferLock_ReadOnly)) {
        if (!CVPixelBufferLockBaseAddress(photo, 0)) {
            copied = YES;
            for (unsigned i = 0; i < 2; ++i) {
                const size_t rows = CVPixelBufferGetHeightOfPlane(video, i);
                const size_t inPitch = CVPixelBufferGetBytesPerRowOfPlane(video, i);
                const size_t outPitch = CVPixelBufferGetBytesPerRowOfPlane(photo, i);
                const uint8_t *src = CVPixelBufferGetBaseAddressOfPlane(video, i);
                uint8_t *dst = CVPixelBufferGetBaseAddressOfPlane(photo, i);
                if (!src || !dst || inPitch < width || outPitch < width || CVPixelBufferGetHeightOfPlane(photo, i) != rows) {
                    copied = NO;
                    break;
                }
                if (from == to) {
                    for (size_t y = 0; y < rows; ++y) memcpy(dst + y*outPitch, src + y*inPitch, width);
                } else {
                    uint8_t table[256];
                    rangeTable(table, to == '420f', i == 1);
                    for (size_t y = 0; y < rows; ++y)
                        for (size_t x = 0; x < width; ++x) dst[y*outPitch + x] = table[src[y*inPitch + x]];
                }
            }
            CVPixelBufferUnlockBaseAddress(photo, 0);
        }
        CVPixelBufferUnlockBaseAddress(video, kCVPixelBufferLock_ReadOnly);
    }
    if (copied) {
        --_remaining;
        // BWFigVideoCaptureStream 0x1a7df90f4..9178 uses one-based indices.
        ++_sequence;
        NSDictionary *metadata = _bracket ? @{@"ZoomFactor": @1, @"BracketedCaptureSequenceNumber": @(_sequence)}
                                          : @{@"ZoomFactor": @1};
        CVBufferSetAttachments(photo, (__bridge CFDictionaryRef)colors(), kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(photo, CFSTR("MetadataDictionary"), (__bridge CFDictionaryRef)metadata,
                              kCVAttachmentMode_ShouldPropagate);
        still(photo, pts);
    }
    CVPixelBufferRelease(photo);
}

- (void)produce:(uint64_t)generation {
    @synchronized(self) {
        if (!_timer || generation != _generation || _invalid || ![_enabled[@"PrimaryScaler"] boolValue]) return;
        void (^deliver)(CVPixelBufferRef, CMTime) = _handlers[@"PrimaryScaler"][@"PixelBufferHandler"];
        if (!deliver) return;
        NSDictionary *settings = _configurations[@"PrimaryScaler"];
        CVPixelBufferPoolRef pool = (__bridge CVPixelBufferPoolRef)settings[@"BufferPool"];
        CVPixelBufferRef pixels = NULL;
        if (pool) {
            if (CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pixels)) return;
        } else {
            OSType format = [settings[@"PixelFormat"] unsignedIntValue] ?: '420v';
            NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
            if (CVPixelBufferCreate(NULL, _formatIndex ? 1280 : 640, _formatIndex ? 720 : 480,
                                    format, (__bridge CFDictionaryRef)attrs, &pixels)) return;
        }
        IPACameraBuffer b = {0};
        int64_t result = 0;
        if (CVPixelBufferGetPlaneCount(pixels) == 2 && !CVPixelBufferLockBaseAddress(pixels, 0)) {
            b.width = CVPixelBufferGetWidth(pixels);
            b.height = CVPixelBufferGetHeight(pixels);
            b.format = CVPixelBufferGetPixelFormatType(pixels);
            for (unsigned i = 0; i < 2; i++) {
                b.plane[i] = (uintptr_t)CVPixelBufferGetBaseAddressOfPlane(pixels, i);
                b.stride[i] = CVPixelBufferGetBytesPerRowOfPlane(pixels, i);
            }
            result = [self source:IPACameraRead buffer:&b];
            CVPixelBufferUnlockBaseAddress(pixels, 0);
        }
        if (result == 1) {
            CVBufferSetAttachments(pixels, (__bridge CFDictionaryRef)colors(), kCVAttachmentMode_ShouldPropagate);
            // 0x1a7c8f7cc..8f834 copies the image metadata to the sample
            // on the non-deferred path. The virtual sensor has no digital zoom.
            CVBufferSetAttachment(pixels, CFSTR("MetadataDictionary"),
                                  (__bridge CFDictionaryRef)@{@"ZoomFactor": @1},
                                  kCVAttachmentMode_ShouldPropagate);
            // Same locked callback contract as 0x1a7ea6554..6594. A stop
            // from a different queue waits for the current call to finish.
            CMTime pts = CMTimeMake(b.pts, 10000000);
            deliver(pixels, pts);
            if (_timer && generation == _generation && [_enabled[@"StillImage"] boolValue]) {
                // One rolling frame for a single shutter event. Do not
                // reuse history for brackets or across a gap in the feed.
                if (_remaining) {
                    if (!_bracket && _latest && pts.value > _latestPTS.value && pts.value - _latestPTS.value <= 500000)
                        [self deliverPhoto:(__bridge CVPixelBufferRef)_latest at:_latestPTS];
                    else
                        [self deliverPhoto:pixels at:pts];
                }
                if (_timer && generation == _generation && [_enabled[@"StillImage"] boolValue] &&
                    [_configurations[@"StillImage"][@"StillImage_TimeMachineEnabled"] boolValue]) {
                    _latest = (__bridge id)pixels;
                    _latestPTS = pts;
                }
            }
        }
        CVPixelBufferRelease(pixels);
    }
}

- (OSStatus)start {
    @synchronized(self) {
        if (_invalid) return Invalidated;
        if (_timer) return 0; // already running, 0x1a7ea9e14
        if ([self source:(_formatIndex ? IPACameraStartHD : IPACameraStart) buffer:NULL] != 1) {
            return Unsupported;
        }
        dispatch_queue_t queue = dispatch_queue_create("IPACapture.video", DISPATCH_QUEUE_SERIAL);
        _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
        if (!_timer) {
            [self source:IPACameraStop buffer:NULL];
            return -108;
        }
        const uint64_t g = ++_generation;
        __weak IPAVideoStream *weak = self;
        dispatch_source_set_event_handler(_timer, ^{ @autoreleasepool { [weak produce:g]; } });
        // Poll twice per period so we can catch up after a late wakeup.
        // Only the host clock can make a new 30 Hz frame available.
        dispatch_source_set_timer(_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 60, NSEC_PER_MSEC);
        dispatch_resume(_timer);
        return 0;
    }
}

- (void)stop:(BOOL)invalidate {
    @synchronized(self) {
        if (_timer) {
            _remaining = 0;
            _latest = nil;
            dispatch_source_cancel(_timer);
            _timer = nil;
            [self source:IPACameraStop buffer:NULL];
        }
        if (invalidate) {
            _invalid = YES;
            _handlers = _configurations = _enabled = nil;
        }
    }
}
@end

static IPAVideoStream *output(Storage *s) { return (__bridge IPAVideoStream *)s->output; }

static OSStatus invalidate(CFTypeRef self) {
    Storage *s = storage(self);
    if (atomic_exchange(&s->invalid, true)) return 0;
    if (s->output) [output(s) stop:YES];
    else for (id child in ((__bridge NSDictionary *)s->values)[@"StreamArray"]) invalidate((__bridge CFTypeRef)child);
    return 0;
}

static void finalize(CFTypeRef self) {
    Storage *s = storage(self);
    if (s->output) {
        [output(s) stop:YES];
        CFRelease(s->output);
    }
    if (s->values) CFRelease(s->values);
    if (s->supported) CFRelease(s->supported);
}

// Keep both dictionaries immutable until finalization. A property read may
// retain a stream independently of the device that published the array.
static OSStatus copyProperty(CFTypeRef self, CFStringRef key, CFAllocatorRef allocator, CFTypeRef *out) {
    if (!out || !key) return -50;
    *out = NULL;
    Storage *s = storage(self);
    if (atomic_load(&s->invalid)) return Invalidated;
    CFTypeRef value = CFEqual(key, CFSTR("SupportedPropertiesDictionary")) ? s->supported : CFDictionaryGetValue(s->values, key);
    IPAVideoStream *stream = output(s);
    if (stream && CFEqual(key, CFSTR("FormatIndex"))) @synchronized(stream) {
        *out = (__bridge_retained CFTypeRef)@(stream.formatIndex);
        return 0;
    }
    if (!value && stream) @synchronized(stream) {
        NSDictionary *result = nil;
        if (CFEqual(key, CFSTR("VideoOutputConfigurations"))) result = stream.configurations;
        else if (CFEqual(key, CFSTR("VideoOutputHandlers"))) result = stream.handlers;
        else if (CFEqual(key, CFSTR("VideoOutputsEnabled"))) result = stream.enabled;
        else return Unsupported;
        *out = (__bridge_retained CFTypeRef)(result ?: @{});
        return 0;
    }
    if (!value) return Unsupported;
    *out = CFRetain(value);
    return 0;
}

static OSStatus setProperty(CFTypeRef self, CFStringRef key, CFTypeRef value) {
    if (!key || (!value && !CFEqual(key, CFSTR("StillImageCaptureNow")))) return -50;
    Storage *s = storage(self);
    IPAVideoStream *stream = output(s);
    if (!stream) return Unsupported;
    @synchronized(stream) {
        if (stream.invalid || atomic_load(&s->invalid)) return Invalidated;
        if (CFEqual(key, CFSTR("FormatIndex"))) {
            NSArray *formats = ((__bridge NSDictionary *)s->values)[@"SupportedFormatsArray"];
            NSUInteger index = [formats indexOfObjectPassingTest:^BOOL(NSDictionary *mode, NSUInteger i, BOOL *stop) {
                return CFEqual(value, (__bridge CFTypeRef)@(i));
            }];
            if (index == NSNotFound) return Unsupported;
            if (index != stream.formatIndex) {
                if (stream.timer) return Unsupported;
                stream.formatIndex = index;
                stream.configurations = nil;
            }
            return 0;
        }
        if (CFEqual(key, CFSTR("MinimumFrameRate")) ||
            CFEqual(key, CFSTR("MaximumFrameRate")))
            return CFEqual(value, CFDictionaryGetValue(s->values, key)) ? 0 : Unsupported;
        if (value && CFGetTypeID(value) != CFDictionaryGetTypeID()) return Unsupported;
        NSDictionary *dict = (__bridge NSDictionary *)value;
        // BWFigVideoCaptureDevice 0x1a800cd48..cd64. A fixed-exposure
        // stream can serve successive EV0 frames, not exposure changes.
        if (CFEqual(key, CFSTR("StillImageCaptureNow"))) {
            NSArray *biases = dict[@"AEBracketedCaptureParams"];
            if (dict.count && (![dict[@"ExposureBracketingMode"] isEqual:@"BracketingModeAuto"] ||
                ![biases isKindOfClass:NSArray.class] || !biases.count || biases.count > 4 ||
                [dict[@"ProvidePreBracketedFrame"] boolValue] ||
                dict.count != (dict[@"ProvidePreBracketedFrame"] ? 3 : 2))) return Unsupported;
            if (!stream.timer || stream.remaining || ![stream.enabled[@"PrimaryScaler"] boolValue] ||
                ![stream.enabled[@"StillImage"] boolValue] || !stream.configurations[@"StillImage"][@"BufferPool"] ||
                !stream.handlers[@"StillImage"][@"PixelBufferHandler"] ||
                !stream.configurations[@"PrimaryScaler"][@"BufferPool"]) return Unsupported;
            for (id bias in biases)
                if (![bias isEqual:@0]) return Unsupported;
            stream.sequence = 0;
            stream.bracket = biases.count != 0;
            stream.remaining = biases.count ?: 1;
            return 0;
        }
        if (CFEqual(key, CFSTR("VideoOutputHandlers"))) {
            NSString *outputKey = dict[@"PrimaryScaler"] ? @"PrimaryScaler" : @"StillImage";
            NSDictionary *primary = dict[outputKey];
            if (!primary || dict.count != 1) return Unsupported;
            NSMutableDictionary *handlers = [stream.handlers[outputKey] mutableCopy] ?: [NSMutableDictionary dictionary];
            for (NSString *name in primary) {
                id block = primary[name];
                if (block == NSNull.null) [handlers removeObjectForKey:name];
                else handlers[name] = [block copy];
            }
            NSMutableDictionary *all = [stream.handlers mutableCopy] ?: [NSMutableDictionary dictionary];
            all[outputKey] = [handlers copy];
            if (!handlers[@"PixelBufferHandler"]) {
                stream.remaining = 0;
                stream.latest = nil;
            }
            stream.handlers = all;
            return 0;
        }
        if (CFEqual(key, CFSTR("VideoOutputConfigurations"))) {
            NSMutableDictionary *all = [stream.configurations mutableCopy] ?: [NSMutableDictionary dictionary];
            for (NSString *outputKey in dict) {
                if (![outputKey isEqual:@"PrimaryScaler"] && ![outputKey isEqual:@"StillImage"]) return Unsupported;
                NSDictionary *primary = dict[outputKey];
                OSType format = [primary[@"PixelFormat"] unsignedIntValue];
                if ((format && format != '420v' && format != '420f') ||
                    (primary[@"Width"] && [primary[@"Width"] intValue] != (stream.formatIndex ? 1280 : 640)) ||
                    (primary[@"Height"] && [primary[@"Height"] intValue] != (stream.formatIndex ? 720 : 480))) return Unsupported;
                // 0x1a7ea6eb8..6ee4 updates individual keys. The format
                // and the client buffer pool are separate transactions.
                NSMutableDictionary *config = [stream.configurations[outputKey] mutableCopy] ?: [NSMutableDictionary dictionary];
                for (NSString *name in primary) {
                    if (primary[name] == NSNull.null) [config removeObjectForKey:name];
                    else config[name] = primary[name];
                }
                if ([config[@"VideoScaler_StabilizationEnabled"] boolValue] ||
                    [config[@"StillImage_RedEyeAuxiliaryImageOptionEnabled"] boolValue] ||
                    [config[@"StillImage_TimeMachineRingBufferCapacity"] unsignedIntegerValue] > 1) return Unsupported;
                if (config[@"CropRect"]) {
                    CGRect crop;
                    if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)config[@"CropRect"], &crop) ||
                        !CGRectEqualToRect(crop, CGRectMake(0, 0, stream.formatIndex ? 1280 : 640,
                                                            stream.formatIndex ? 720 : 480))) return Unsupported;
                }
                all[outputKey] = [config copy];
            }
            if (![all[@"StillImage"][@"StillImage_TimeMachineEnabled"] boolValue]) stream.latest = nil;
            stream.configurations = all;
            return 0;
        }
        if (CFEqual(key, CFSTR("VideoOutputsEnabled"))) {
            for (NSString *name in dict)
                if (![name isEqual:@"PrimaryScaler"] && ![name isEqual:@"StillImage"] && [dict[name] boolValue]) return Unsupported;
            stream.enabled = dict;
            if (![dict[@"PrimaryScaler"] boolValue] || ![dict[@"StillImage"] boolValue]) {
                stream.remaining = 0;
                stream.latest = nil;
            }
            // The pool belongs to this activation (0x1a7ea724c).
            NSMutableDictionary *all = [stream.configurations mutableCopy];
            for (NSString *name in stream.configurations) {
                if ([dict[name] boolValue]) continue;
                NSMutableDictionary *config = [all[name] mutableCopy];
                [config removeObjectForKey:@"BufferPool"];
                all[name] = [config copy];
            }
            stream.configurations = all;
            return 0;
        }
    }
    return Unsupported;
}

static OSStatus control(CFTypeRef self) {
    // One owner, no arbitration (CMIOExtensionFigCaptureDevice 0x1a7e732c8).
    return atomic_load(&storage(self)->invalid) ? Invalidated : 0;
}

static OSStatus start(CFTypeRef self) {
    return [output(storage(self)) start];
}

static OSStatus stop(CFTypeRef self) {
    [output(storage(self)) stop:NO];
    return 0;
}

static const Base base = {1, sizeof(Storage), NULL, invalidate, finalize, NULL, copyProperty, setProperty};
// 21D61 stream class 0x1d94786e8, AddAttachmentsToSampleBuffer
// 0x1a7ea9fd4..a1a0. The source node adds port and device information
// to the mutable sample metadata (0x1a7c61070). The image has its own copy.
static OSStatus attach(CFTypeRef self, CMSampleBufferRef sample, CFDictionaryRef options) {
    if (!sample) return -50;
    if (atomic_load(&storage(self)->invalid)) return Invalidated;
    CFStringRef key = CFSTR("MetadataDictionary");
    NSDictionary *old = (__bridge NSDictionary *)CMGetAttachment(sample, key, NULL);
    NSMutableDictionary *metadata = [old mutableCopy] ?: [NSMutableDictionary dictionary];
    metadata[@"ZoomFactor"] = @1;
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (image) CVBufferSetAttachment(image, key, (__bridge CFDictionaryRef)[metadata mutableCopy],
                                     kCVAttachmentMode_ShouldPropagate);
    CMSetAttachment(sample, key, (__bridge CFDictionaryRef)metadata, kCMAttachmentMode_ShouldPropagate);
    return 0;
}

static const struct { uintptr_t version; Action methods[4]; } device = {1, {NULL, control, control, NULL}};
static const Derived stream = {3, start, stop, attach, NULL};
static const VTable deviceTable = {0, &base, &device}, streamTable = {0, &base, &stream};

static OSStatus makeObject(CFAllocatorRef allocator, const VTable *table, uintptr_t classID,
                           NSDictionary *values, CFTypeRef *out) {
    NSMutableDictionary *supported = [NSMutableDictionary dictionary];
    for (NSString *key in values) {
        id value = values[key];
        NSString *type = [key isEqual:@"Clock"] ? @"Clock" : [value isKindOfClass:NSString.class] ? @"String" :
                         [value isKindOfClass:NSNumber.class] ? @"Number" : @"Collection";
        supported[key] = @{@"PropertyType": type, @"ReadWriteStatus": @"ReadOnly"};
    }
    if (table == &streamTable) {
        for (NSString *key in @[@"VideoOutputConfigurations", @"VideoOutputHandlers", @"VideoOutputsEnabled", @"StillImageCaptureNow"])
            supported[key] = @{@"PropertyType": @"Collection", @"ReadWriteStatus": @"ReadWrite"};
        for (NSString *key in @[@"FormatIndex", @"MinimumFrameRate", @"MaximumFrameRate"])
            supported[key] = @{@"PropertyType": @"Number", @"ReadWriteStatus": @"ReadWrite"};
    }
    OSStatus result = createObject(allocator, table, classID, out);
    if (result) return result;
    Storage *s = storage(*out);
    atomic_init(&s->invalid, false);
    s->output = table == &streamTable ? (__bridge_retained CFTypeRef)[IPAVideoStream new] : NULL;
    s->values = (__bridge_retained CFDictionaryRef)values;
    s->supported = (__bridge_retained CFDictionaryRef)[supported copy];
    return 0;
}

// CMIOExtensionFigCaptureStreamCreate 0x1a7ea4724..4c80 builds one format
// dictionary per native mode, with output dimensions in sensor pixels.
static OSStatus makeStream(CFAllocatorRef allocator, NSString *port, CFTypeRef *out) {
    BOOL hd = ipa_host(IPACameraSource, IPACameraSupportsHD, 1, 0) == 1;
    NSMutableArray *formats = [NSMutableArray array];
    for (int index = 0; index <= hd; ++index) {
        int w = index ? 1280 : 640, h = index ? 720 : 480;
        CMVideoFormatDescriptionRef desc = NULL;
        OSStatus result = CMVideoFormatDescriptionCreate(allocator, '420v', w, h, NULL, &desc);
        if (result) return result;
        NSDictionary *primary = @{@"NativeWidth": @(w), @"NativeHeight": @(h),
                                  @"SupportedPixelFormats": @[@((uint32_t)'420v'), @((uint32_t)'420f')],
                                  @"DefaultCropRect": CFBridgingRelease(CGRectCreateDictionaryRepresentation(CGRectMake(0, 0, w, h)))};
        [formats addObject:@{@"FormatDescription": CFBridgingRelease(desc), @"VideoMinFrameRate": @30, @"VideoMaxFrameRate": @30,
                             @"SensorWidth": @(w), @"SensorHeight": @(h), @"SupportedOutputs": @{@"PrimaryScaler": primary, @"StillImage": primary}}];
    }
    return makeObject(allocator, &streamTable, streamID(),
                      @{@"PortType": port, @"UniqueID": [@"IPACapture." stringByAppendingString:port],
                        @"LocalizedName": @"Virtual Camera", @"ModelID": hd ? @"HD" : @"VGA", @"Manufacturer": @"IPAWorkbench",
                        @"SupportedFormatsArray": [formats copy], @"FormatIndex": @0,
                        // Unit pitch for a virtual source, as in CMIOExtension (0x1a7ea6a60).
                        @"PixelSize": @1, @"VideoOutputsColorInfo": @{@"PrimaryScaler": colors(), @"StillImage": colors()},
                        @"MinimumFrameRate": @30, @"MaximumFrameRate": @30}, out);
}

OSStatus H13ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFStringRef client, CFTypeRef *out) {
    if (!out) return -50;
    *out = NULL;
    if (!bindClasses()) return Unsupported;
    @autoreleasepool {
        CFTypeRef back = NULL, front = NULL;
        OSStatus result = makeStream(allocator, @"PortTypeBack", &back);
        if (result) return result;
        result = makeStream(allocator, @"PortTypeFront", &front);
        if (!result) {
            result = makeObject(allocator, &deviceTable, deviceID(),
                @{@"StreamArray": @[(__bridge id)back, (__bridge id)front], @"Clock": (__bridge id)CMClockGetHostTimeClock()}, out);
            CFRelease(front);
        }
        CFRelease(back);
        return result;
    }
}
