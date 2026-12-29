#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <errno.h>
#include <os/lock.h>
#include <CommonCrypto/CommonDigest.h>
#include <time.h>
#include <unistd.h>
#include <math.h>
#include <stdatomic.h>
#include <libkern/OSByteOrder.h>
#import "metal_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
extern unsigned ipa_metal_apple_family(void); // DeviceIdentity.m
extern CFTimeInterval ipa_frame_duration(CFTimeInterval requested); // DisplayLink.m
extern NSData *ipa_metal_frontend_library(NSString *, MTLCompileOptions *, BOOL *, NSError **); // MetalFrontend.m
extern NSData *ipa_metal_gles_library(const void *, id, MTLFunctionType); // MetalFrontend.m
struct IPAImageFilterFunction;
// A Core Image kernel. Not in the public MTLFunctionType; 21D61
// newExternFunctionWithName: (0x187aa64d8) expects it.
static const MTLFunctionType MTLFunctionTypeExtern = (MTLFunctionType)4;
extern NSData *ipa_metal_filter_library(NSArray<NSString *> *, NSArray<NSData *> *, const struct IPAImageFilterFunction *, NSError **); // MetalFrontend.m
static void unsupported(const char *name) __attribute__((noreturn));
static void unsupported(const char *name) {
    ipa_bridge(2, (uintptr_t)name, 0, 0);
    __builtin_trap();
}
static BOOL binaryArchivesMiss(NSArray *archives, MTLPipelineOption options, NSError **error);

// Private descriptor selectors in 21D61. Let dyld bind the names once;
// whether the receiver implements them is still checked per descriptor.
@protocol IPAMetalDescriptorFlags
- (BOOL)pointCoordYFlipEnabled;
- (BOOL)yInvert;
@end

@interface IPAMetalObject : NSObject
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic, copy) NSString *label;
@end
@implementation IPAMetalObject {
    _Atomic uint64_t _traceID;
}
// SPI globalTraceObjectID: a number naming the object in GPU traces. 21D61
// Metal gives some classes their address (0x1879ea008 returns self) and
// others a number made on first use and kept (0x187adb578..0x187adb5b8).
// MPSCore collects those of its encoders in the command buffer's
// userDictionary (0x1f4c1777c..0x1f4c17838). Here each object takes the
// next number of the process on first use: unique while the process runs.
- (uint64_t)globalTraceObjectID {
    static _Atomic uint64_t next = 1;
    uint64_t id = atomic_load(&_traceID);
    if (id) return id;
    uint64_t expected = 0, made = atomic_fetch_add(&next, 1);
    return atomic_compare_exchange_strong(&_traceID, &expected, made) ? made : expected;
}
- (void)doesNotRecognizeSelector:(SEL)sel {
    NSString *name = [NSString stringWithFormat:@"-[%@ %@]", NSStringFromClass(self.class), NSStringFromSelector(sel)];
    unsupported(name.UTF8String);
}
@end

// An immutable ownership snapshot. useResource: on both encoders holds
// the group (and hence all members) until the command buffer completes.
@interface IPAMetalResourceGroup : IPAMetalObject
@property(nonatomic, copy) NSArray *members;
@end
@implementation IPAMetalResourceGroup
@end

@interface IPAMetalResource : IPAMetalObject
@property(nonatomic) uint64_t handle;
@property(nonatomic, strong) id<MTLHeap> heap;
@property(nonatomic, getter=isAliasable) BOOL aliasable;
@property(nonatomic) BOOL placed; // in a placement heap at placedOffset
@property(nonatomic) NSUInteger placedOffset;
@end
@implementation IPAMetalResource
- (void)dealloc { if (_handle) ipa_bridge(IPAMetalRelease, _handle, 0, 0); }
// MTLResource.h heapOffset. The host chooses offsets in an automatic heap
// without reporting them, so only a placed resource answers.
- (NSUInteger)heapOffset {
    if (!_placed) unsupported("MTLResource heapOffset outside a placement heap");
    return _placedOffset;
}
- (void)makeAliasable {
    if (!_heap) unsupported("MTLResource makeAliasable without heap");
    ipa_bridge(IPAMetalMakeAliasable, _handle, 0, 0);
    _aliasable = YES;
}
// SPI: charge the memory to another task (WebKit's GPU process works for a web
// page). Host memory is charged to no task, and this is the answer of Metal's
// own class for a resource that cannot move its charge (21D61 0x187a85df4).
- (kern_return_t)setOwnerWithIdentity:(mach_port_t)identity { return (kern_return_t)0xe00002c7; }
@end

// MTLResource.h: synchronously return the previous state. A volatile
// allocation may remain resident. This backend keeps its D3D12 allocations
// resident; Empty explicitly relinquishes the contents even without pressure.
@interface IPAMetalAllocationObject : IPAMetalResource
@end
@implementation IPAMetalAllocationObject {
    MTLPurgeableState _purgeability;
}
- (instancetype)init {
    if ((self = [super init])) _purgeability = MTLPurgeableStateNonVolatile;
    return self;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    @synchronized (self) {
        MTLPurgeableState previous = _purgeability;
        if (state == MTLPurgeableStateKeepCurrent) return previous;
        if (state != MTLPurgeableStateNonVolatile && state != MTLPurgeableStateVolatile && state != MTLPurgeableStateEmpty)
            unsupported("MTLResource setPurgeableState invalid state");
        if (state == MTLPurgeableStateEmpty)
            ipa_bridge(IPAMetalDiscard, self.handle, 0, 0);
        _purgeability = state;
        return previous;
    }
}
@end

// 21D61 Metal MTLCommandQueueDescriptorInternal getters.
@protocol IPAMetalCommandQueueDescriptorSPI <NSObject>
@property(readonly) NSUInteger maxCommandBufferCount;
@property(readonly) dispatch_queue_t commitQueue;
@property(readonly) dispatch_queue_t completionQueue;
@property(readonly) BOOL commitSynchronously;
@property(readonly) BOOL disableAsyncCompletionDispatch;
@property(readonly) NSUInteger devicePartition;
@end

@interface IPAMetalBuffer : IPAMetalAllocationObject
@property(nonatomic) NSUInteger length;
@property(nonatomic) MTLResourceOptions resourceOptions;
@property(nonatomic) void *contents;
@property(nonatomic) BOOL mapped; // contents belong to the host section behind the handle
// newBufferWithBytesNoCopy: the client's memory, returned through its
// deallocator (or kept by the client when there is none).
@property(nonatomic) BOOL clientMemory;
@property(nonatomic, copy) void (^deallocator)(void *pointer, NSUInteger length);
@end
// MTLIOAccelResource isComplete / waitUntilComplete (SPI, 21D61 0x187a84f90):
// whether the GPU has finished the work submitted with this resource (its own
// event: IOGPUResourceTestEvent and IOGPUResourceFinishEvent, 0x1fe545efc).
// AppleMetalGLRenderer asks before it reuses or frees any GL buffer or
// texture, so work of another thread's queue must not count.
static BOOL ipaResourceRetired(id resource);
// 21D61 -[IOGPUMetalResource hazardTrackingMode] (0x1fe532f7c): the mode of the
// options, else that of the heap, else tracked. A heap without a mode of its
// own does not track (-[_MTLHeap hazardTrackingMode], 0x1879b8ba8).
static MTLHazardTrackingMode ipaHazardTracking(MTLResourceOptions options, id<MTLHeap> heap) {
    const MTLHazardTrackingMode mode = (options & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift;
    return mode ?: heap ? heap.hazardTrackingMode : MTLHazardTrackingModeTracked;
}
static void ipaWaitForResource(id resource);
@implementation IPAMetalBuffer
// MTLResource.h allocatedSize. A shared client range without a D3D
// allocation owns only its bytes; placed and private buffers use the
// same D3D12 allocation layout as the heap allocator.
- (NSUInteger)allocatedSize {
    if (_contents && !_mapped && !self.heap) return _length;
    return [self.device heapBufferSizeAndAlignWithLength:_length options:_resourceOptions].size;
}
- (BOOL)isComplete { return ipaResourceRetired(self); }
- (void)waitUntilComplete { ipaWaitForResource(self); }
- (uint64_t)protectionOptions { return 0; } // no protected (DRM) resources
- (MTLHazardTrackingMode)hazardTrackingMode { return ipaHazardTracking(_resourceOptions, self.heap); }
// SPI: the surface behind a buffer. No buffer of this backend lies in one.
- (IOSurfaceRef)iosurface { return NULL; }
// 21D61 IOGPUMetalBuffer (0x1fe53c7c4, 0x1fe53c7c8) and AGXG16PFamilyBuffer
// (0x2219e2134, 0x2219e2138) return at once: markers are for capture tools.
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range {}
- (void)removeAllDebugMarkers {}
- (MTLStorageMode)storageMode { return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (void)dealloc {
    if (_clientMemory) {
        // The host stops holding the pages before the client may unmap them.
        if (self.handle) { ipa_bridge(IPAMetalRelease, self.handle, 0, 0); self.handle = 0; }
        if (_deallocator) _deallocator(_contents, _length);
    }
    else if (!_mapped) free(_contents);
}
// MTLBuffer.h: the address a shader reaches the buffer through when it is
// written into an argument buffer; byte offsets are added to it.
- (uint64_t)gpuAddress {
    if (self.handle >> (64 - IPAMetalAddressOffsetBits)) unsupported("MTLBuffer gpuAddress handle range");
    return self.handle << IPAMetalAddressOffsetBits;
}
@end

@interface IPAMetalSampler : IPAMetalResource
@property(nonatomic) IPAMetalSamplerInfo descriptor;
- (IPAMetalSampler *)withMinimumLOD:(float)minimum maximum:(float)maximum;
@end
@implementation IPAMetalSampler {
    IPAMetalSampler *_lastOverride;
}
- (MTLResourceID)gpuResourceID API_AVAILABLE(ios(16.0)) { return (MTLResourceID){self.handle}; }
- (IPAMetalSampler *)withMinimumLOD:(float)minimum maximum:(float)maximum {
    if (_descriptor.lod_min == minimum && _descriptor.lod_max == maximum) return self;
    @synchronized (self) {
        if (_lastOverride && _lastOverride.descriptor.lod_min == minimum && _lastOverride.descriptor.lod_max == maximum)
            return _lastOverride;
        IPAMetalSamplerInfo info = _descriptor;
        info.lod_min = minimum;
        info.lod_max = maximum;
        IPAMetalSampler *sampler = [IPAMetalSampler new];
        sampler.handle = ipa_bridge(IPAMetalNewSampler, (uintptr_t)&info, 0, 0);
        sampler.device = self.device;
        sampler.descriptor = info;
        _lastOverride = sampler;
        return sampler;
    }
}
@end
@interface IPAMetalDepthStencil : IPAMetalResource
@end
@implementation IPAMetalDepthStencil
// SPI. 21D61 _MTLDepthStencilState (0x187adc948..0x187adc960) answers YES to
// all four; only a driver subclass narrows them. AppleMetalGLRenderer asks.
- (BOOL)readsDepth { return YES; }
- (BOOL)writesDepth { return YES; }
- (BOOL)readsStencil { return YES; }
- (BOOL)writesStencil { return YES; }
@end
@interface IPAMetalPipeline : IPAMetalResource
@property(nonatomic) BOOL supportIndirectCommandBuffers;
@property(nonatomic, strong) id<MTLFunction> vertexFunction, fragmentFunction;
@property(nonatomic) NSUInteger samples;
@end
@implementation IPAMetalPipeline
// SPI uniqueIdentifier: 21D61 Metal's _MTLComputePipelineState and
// _MTLRenderPipelineState return self (0x187ac37a4 is a bare ret); the AGX
// pipelines a value of their own. CoreImage hashes it into its kernel cache
// keys (0x198337200). The address: unique while the pipeline lives.
- (uint64_t)uniqueIdentifier { return (uint64_t)(uintptr_t)self; }
// Of a pipeline of a vertex and a fragment function; tile, object and mesh
// functions, which give the other values, are not implemented. 21D61
// AGXG16PFamilyRenderPipeline 0x221327374, 0x221327350, 0x22132732c,
// 0x221327054 and 0x22132704c, _MTLRenderPipelineState 0x187acee68 and 0x187acee90.
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 0; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 0; }
- (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return 0; }
- (NSUInteger)objectThreadExecutionWidth { return 32; }
- (NSUInteger)meshThreadExecutionWidth { return 32; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
@end

@interface IPAMetalLibrary : IPAMetalObject
@property(nonatomic, copy) NSArray<NSDictionary *> *entries;
@property(nonatomic, copy) NSString *source;
@property(nonatomic, copy) NSDictionary *compileSettings;
- (id<MTLFunction>)newFunctionWithName:(NSString *)name;
@end
@interface NSObject (IPACompileSource)
- (IPAMetalLibrary *)compileMetalSource:(NSString *)source settings:(NSDictionary *)settings error:(NSError **)error;
@end
// Concrete Metal runtime classes and method encodings from 21D61, independently
// exercised by the named/indexed value probe. Each returned array owns its values.
@interface MTLFunctionConstantValues (IPAConstantValues21D61)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end
@protocol IPAConstantValue21D61
- (NSUInteger)index;
- (NSString *)name;
- (MTLDataType)dataType;
- (const void *)data;
@end
static NSDictionary *scalarConstants(NSArray *array, BOOL byName) {
    NSMutableDictionary *out = [NSMutableDictionary new];
    for (id<IPAConstantValue21D61> v in array) {
        unsigned length;
        switch (v.dataType) {
        case MTLDataTypeFloat: case MTLDataTypeInt: case MTLDataTypeUInt: length = 4; break;
        case MTLDataTypeHalf: case MTLDataTypeShort: case MTLDataTypeUShort: length = 2; break;
        case MTLDataTypeChar: case MTLDataTypeUChar: case MTLDataTypeBool: length = 1; break;
        default: unsupported("MTLFunctionConstantValues non-scalar type");
        }
        uint32_t bits = 0;
        memcpy(&bits,v.data,length);
        out[byName ? v.name : @(v.index).stringValue] = @{@"type":@(v.dataType), @"bits":@(bits)};
    }
    return out;
}
// A precompiled library. Its functions are translated by the host when a
// pipeline needs them, so opening a library with thousands of functions is cheap.
@interface IPAMetalBinaryLibrary : IPAMetalLibrary
@property(nonatomic) uint64_t handle;
@property(nonatomic, strong) NSData *bytes; // read by the host for each translation
// A library opened from a file: the host keeps its own copy and `bytes` is
// nil. bitCodeHash maps the file when it needs the metallib's tags.
@property(nonatomic, strong) NSURL *fileURL;
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, NSArray *> *constantDeclarations; // by function index
- (NSArray<NSDictionary *> *)declaredConstants:(uint32_t)index;
@end
// MTLFunction.h MTLFunctionConstant: a declared constant's name, MTLDataType,
// index and whether the function needs a value for it.
@interface IPAMetalFunctionConstant : MTLFunctionConstant
@property(nonatomic, copy) NSString *constantName;
@property(nonatomic) MTLDataType constantType;
@property(nonatomic) NSUInteger constantIndex;
@property(nonatomic) BOOL constantRequired;
@end
// SPI -[MTLFunction returnType] (21D61 Metal 0x187aac0c4): an MTLType whose
// dataType CoreImage reads (0x19833db5c..0x19833db84). Only the data type is
// known here; the members of a structure are not.
@interface IPAMetalReturnType : MTLType
@property(nonatomic) MTLDataType type;
@end
@implementation IPAMetalReturnType
- (MTLDataType)dataType { return _type; }
@end
@interface IPAMetalReturnStructType : MTLStructType
@end
@implementation IPAMetalReturnStructType
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSArray<MTLStructMember *> *)members { unsupported("MTLFunction returnType structure members"); }
- (MTLStructMember *)memberByName:(NSString *)name { unsupported("MTLFunction returnType structure members"); }
@end
// The metallib of a compiled library: its bytes, or its file mapped, and of
// a universal metallib the CPU_TYPE_AIR64 slice, as the host reads it
// (metallib.cpp read_metal_library, mach-o/fat.h).
static NSData *metallibImage(IPAMetalBinaryLibrary *library, const char *use) {
    NSData *bytes = library.bytes;
    NSURL *file = library.fileURL;
    if (!bytes && file) bytes = [NSData dataWithContentsOfURL:file options:NSDataReadingMappedAlways error:NULL];
    if (bytes.length >= 8) {
        const uint8_t *p = bytes.bytes;
        const uint32_t magic = OSReadBigInt32(p, 0);
        if (magic == 0xcafebabe || magic == 0xcafebabf) {
            const BOOL fat64 = magic == 0xcafebabf;
            const uint32_t slices = OSReadBigInt32(p, 4), entry = fat64 ? 32 : 20;
            NSData *slice = nil;
            for (uint32_t i = 0; i < slices && 8 + (uint64_t)(i + 1) * entry <= bytes.length; ++i) {
                const uint8_t *e = p + 8 + (size_t)i * entry;
                if (OSReadBigInt32(e, 0) != 0x01000017) continue;
                const uint64_t offset = fat64 ? OSReadBigInt64(e, 8) : OSReadBigInt32(e, 8);
                const uint64_t size = fat64 ? OSReadBigInt64(e, 16) : OSReadBigInt32(e, 12);
                if (offset > bytes.length || size > bytes.length - offset) break;
                slice = [bytes subdataWithRange:NSMakeRange((NSUInteger)offset, (NSUInteger)size)];
            }
            if (!slice) unsupported([NSString stringWithFormat:@"MTLFunction %s: universal metallib without an AIR slice", use].UTF8String);
            bytes = slice;
        }
    }
    if (bytes.length < 40) unsupported([NSString stringWithFormat:@"MTLFunction %s: metallib header", use].UTF8String);
    return bytes;
}
@implementation IPAMetalFunctionConstant
- (NSString *)name { return _constantName; }
- (MTLDataType)type { return _constantType; }
- (NSUInteger)index { return _constantIndex; }
- (BOOL)required { return _constantRequired; }
@end
@protocol IPAMetalAttributeInit // 21D61 MTLVertexAttributeInternal (0x1879c1bf0) and MTLAttributeInternal (0x187aa334c)
- (id)initWithName:(NSString *)name attributeIndex:(NSUInteger)index attributeType:(MTLDataType)type flags:(uint8_t)flags;
@end
@interface IPAMetalFunction : IPAMetalObject
@property(nonatomic, strong) IPAMetalLibrary *library;
@property(nonatomic, copy) NSString *name;
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic) uint64_t handle;
@property(nonatomic, copy) NSArray *stageInterface;
@property(nonatomic, copy) NSArray<NSNumber *> *patchInfo;
@property(nonatomic, readonly) MTLPatchType patchType;
@property(nonatomic, readonly) NSInteger patchControlPointCount;
// Declared resources from the translator (msl_to_hlsl.py "arguments"), or
// read from the AIR metadata of a compiled library's function on first use.
// Not named "arguments": that is the SPI -[MTLFunction arguments].
@property(nonatomic, copy) NSArray *visibleBindings;
@property(nonatomic, copy) NSArray<NSDictionary *> *declaredResources;
@property(nonatomic, strong) NSMutableDictionary<NSArray *, IPAMetalFunction *> *linkedFragments;
- (IPAMetalFunction *)linkedTo:(IPAMetalFunction *)vertex samples:(NSUInteger)samples error:(NSError **)error;
// Functions of a binary library have no host function of their own. They keep
// the translations made for each vertex interface or threadgroup size.
@property(nonatomic) uint64_t binaryIndex, linkage;
// A translated vertex function: whether it writes [[point_size]].
@property(nonatomic) BOOL pointSize;
@property(nonatomic) BOOL ownsHandle;
// Serialized MTLFunctionConstantValues (IPAMetalTranslation.constants), nil
// for a function made without values.
@property(nonatomic, strong) NSData *constants;
@property(nonatomic, copy) NSArray *stageAttributes; // attributesOfClass:
// SPI bitCodeHash: 32 bytes, set for a function made from GL IR.
@property(nonatomic, strong) NSData *bitcodeDigest;
- (NSData *)bitcode;
- (NSData *)publicTag:(const char *)name;
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial error:(NSError **)error;
// memory: 32 setThreadgroupMemoryLength:atIndex: lengths of a kernel, or NULL.
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory error:(NSError **)error;
// samples: rasterSampleCount of the pipeline of a fragment function.
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory samples:(NSUInteger)samples error:(NSError **)error;
// samplers: bit n when the kernel's sampler n takes texel coordinates.
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory samples:(NSUInteger)samples samplers:(uint32_t)pixelSamplers
                              error:(NSError **)error;
- (IPAMetalFunction *)translatedForPipeline:(MTLRenderPipelineDescriptor *)d error:(NSError **)error;
@end
// MTLArgumentEncoder.h. The structure is the one the function's AIR declares
// (IPAMetalArgumentLayout); a resource member holds the 64-bit handle that
// gpuAddress and gpuResourceID also give, which the host resolves when a
// command that binds the argument buffer is encoded.
@interface IPAMetalArgumentEncoder : IPAMetalObject
@property(nonatomic) NSUInteger encodedLength, alignment;
- (instancetype)initWithQuery:(IPAMetalArgumentQuery)query device:(id<MTLDevice>)device;
@end
@implementation IPAMetalArgumentEncoder {
    NSData *_members;
    IPAMetalBuffer *_buffer;
    NSUInteger _offset;
}
- (instancetype)initWithQuery:(IPAMetalArgumentQuery)query device:(id<MTLDevice>)device {
    if ((self = [super init])) {
        self.device = device;
        _encodedLength = query.length;
        _alignment = query.alignment;
        _members = [NSData dataWithBytes:(const void *)(uintptr_t)query.members length:query.count * sizeof(IPAMetalArgumentMember)];
    }
    return self;
}
// Size and alignment of a scalar or vector of a structure (Metal Shading
// Language 2.2, 2.3); a vector of three takes the room of four. 0: another type.
static NSUInteger argumentConstantSize(MTLDataType type) {
    static const struct { uint8_t first, bytes; } families[] = {{MTLDataTypeFloat, 4}, {MTLDataTypeHalf, 2}, {MTLDataTypeInt, 4},
        {MTLDataTypeUInt, 4}, {MTLDataTypeShort, 2}, {MTLDataTypeUShort, 2}, {MTLDataTypeChar, 1}, {MTLDataTypeUChar, 1}, {MTLDataTypeBool, 1}};
    for (size_t i = 0; i < sizeof families / sizeof *families; ++i)
        if (type >= families[i].first && type < families[i].first + 4u) {
            const NSUInteger n = type - families[i].first + 1;
            return families[i].bytes * (n == 3 ? 4 : n);
        }
    return 0;
}
// MTLDevice newArgumentEncoderWithArguments: the members the client lists,
// laid out in the order of their indices like the structure a shader declares.
- (instancetype)initWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments device:(id<MTLDevice>)device {
    NSArray<MTLArgumentDescriptor *> *sorted = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
        return a.index < b.index ? NSOrderedAscending : a.index > b.index ? NSOrderedDescending : NSOrderedSame;
    }];
    NSMutableData *list = [NSMutableData new];
    NSUInteger at = 0, most = 1, next = 0;
    for (MTLArgumentDescriptor *d in sorted) {
        const NSUInteger count = MAX(d.arrayLength, 1);
        uint32_t kind = 3;
        NSUInteger size = 8, align = 8;
        if (d.dataType == MTLDataTypePointer) kind = 0;
        else if (d.dataType == MTLDataTypeTexture) kind = 1;
        else if (d.dataType == MTLDataTypeSampler) kind = 2;
        else {
            size = align = argumentConstantSize(d.dataType);
            if (!size) unsupported([NSString stringWithFormat:@"MTLArgumentDescriptor data type %lu", (unsigned long)d.dataType].UTF8String);
        }
        if (d.constantBlockAlignment) {
            if (d.constantBlockAlignment & (d.constantBlockAlignment - 1)) unsupported("MTLArgumentDescriptor constantBlockAlignment");
            align = MAX(align, d.constantBlockAlignment);
        }
        if (d.index < next || count > 1u << 20 || at > 1u << 30) unsupported("MTLArgumentDescriptor index, array length or total size");
        at = (at + align - 1) & ~(align - 1);
        const IPAMetalArgumentMember member = {(uint32_t)d.index, kind, (uint32_t)at, (uint32_t)count, (uint32_t)(size * count)};
        [list appendBytes:&member length:sizeof member];
        at += size * count;
        most = MAX(most, align);
        next = d.index + count;
    }
    if (!list.length) unsupported("MTLDevice newArgumentEncoderWithArguments without arguments");
    const IPAMetalArgumentQuery query = {.length = (uint32_t)((at + most - 1) & ~(most - 1)), .alignment = (uint32_t)most,
        .count = (uint32_t)(list.length / sizeof(IPAMetalArgumentMember)), .members = (uintptr_t)list.bytes};
    return [self initWithQuery:query device:device];
}
- (void)setArgumentBuffer:(IPAMetalBuffer *)buffer offset:(NSUInteger)offset {
    if (buffer && (![buffer isKindOfClass:IPAMetalBuffer.class] || buffer.device != self.device || !buffer.contents ||
        offset > buffer.length || buffer.length - offset < _encodedLength))
        unsupported("MTLArgumentEncoder setArgumentBuffer object, storage mode or range");
    _buffer = buffer;
    _offset = offset;
}
- (void)setArgumentBuffer:(IPAMetalBuffer *)buffer startOffset:(NSUInteger)start arrayElement:(NSUInteger)element {
    if (element > (NSUIntegerMax - start) / MAX(_encodedLength, 1)) unsupported("MTLArgumentEncoder array element");
    [self setArgumentBuffer:buffer offset:start + element * _encodedLength];
}
// Where element `index` of a member of `kind` is stored.
- (void *)slot:(NSUInteger)index kind:(uint32_t)kind {
    if (!_buffer) unsupported("MTLArgumentEncoder without an argument buffer");
    const IPAMetalArgumentMember *m = _members.bytes;
    for (NSUInteger i = 0, n = _members.length / sizeof(*m); i < n; ++i) {
        if (m[i].kind != kind || index < m[i].id || index - m[i].id >= m[i].count) continue;
        NSUInteger at = m[i].offset + (kind == 3 ? 0 : (index - m[i].id) * 8);
        if (kind == 3 && index != m[i].id) break; // constant data is addressed by its first id
        if (at + (kind == 3 ? m[i].size : 8) > _encodedLength) break;
        return (uint8_t *)_buffer.contents + _offset + at;
    }
    unsupported("MTLArgumentEncoder index is not a member of this kind");
}
- (void)setBuffer:(IPAMetalBuffer *)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (buffer && (![buffer isKindOfClass:IPAMetalBuffer.class] || buffer.device != self.device || offset > buffer.length ||
        offset >> IPAMetalAddressOffsetBits)) unsupported("MTLArgumentEncoder buffer or offset");
    uint64_t value = buffer ? buffer.gpuAddress + offset : 0;
    memcpy([self slot:index kind:0], &value, sizeof(value));
}
- (void)setBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    if (range.length && (!buffers || !offsets)) unsupported("MTLArgumentEncoder missing buffers or offsets");
    for (NSUInteger i = 0; i < range.length; ++i) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setResource:(IPAMetalResource *)resource class:(Class)class atIndex:(NSUInteger)index kind:(uint32_t)kind {
    if (resource && (![resource isKindOfClass:class] || resource.device != self.device))
        unsupported("MTLArgumentEncoder texture or sampler object");
    uint64_t value = resource.handle;
    memcpy([self slot:index kind:kind], &value, sizeof(value));
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    [self setResource:(id)texture class:NSClassFromString(@"IPAMetalTexture") atIndex:index kind:1];
}
- (void)setTextures:(const id __unsafe_unretained *)textures withRange:(NSRange)range {
    if (range.length && !textures) unsupported("MTLArgumentEncoder missing textures");
    for (NSUInteger i = 0; i < range.length; ++i) [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    [self setResource:(id)sampler class:IPAMetalSampler.class atIndex:index kind:2];
}
- (void)setSamplerStates:(const id __unsafe_unretained *)samplers withRange:(NSRange)range {
    if (range.length && !samplers) unsupported("MTLArgumentEncoder missing samplers");
    for (NSUInteger i = 0; i < range.length; ++i) [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void *)constantDataAtIndex:(NSUInteger)index { return [self slot:index kind:3]; }
@end

@implementation IPAMetalFunction
- (void)dealloc { if (_ownsHandle) ipa_bridge(IPAMetalRelease, _handle, 0, 0); }
static NSArray<MTLArgument *> *reflectedArguments(id<MTLFunction> function);
static NSArray *stitchingBindings(IPAMetalFunction *function);
static NSArray *externBindings(NSData *reflection);
static MTLType *valueType(MTLDataType type);
// SPI -[MTLFunction arguments] (21D61 Metal 0x187aac17c): the reflection of
// a visible function's arguments (stitchingBindings) or of an extern one's
// (externBindings). Metal reflects the other function types from their
// pipeline reflection, which is not made here.
- (NSArray *)arguments {
    const BOOL external = self.functionType == MTLFunctionTypeExtern;
    if (self.functionType != MTLFunctionTypeVisible && !external) unsupported("MTLFunction arguments of a vertex, fragment or kernel function");
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class]) unsupported("MTLFunction arguments of a function compiled by the MSL translator");
    @synchronized (self) {
        if (!self.visibleBindings) self.visibleBindings = external ? externBindings([self publicTag:"ARGR"]) : stitchingBindings(self);
        return self.visibleBindings;
    }
}
- (MTLType *)returnType {
    if (self.functionType == MTLFunctionTypeExtern) {
        NSData *type = [self publicTag:"RETR"]; // the MTLDataType, a value's (0x1879c11e4)
        const uint8_t value = type.length ? *(const uint8_t *)type.bytes : 0;
        if (value == MTLDataTypeStruct || value == MTLDataTypeArray || value >= MTLDataTypeTexture)
            unsupported("MTLFunction returnType of an extern function that is not a value");
        return valueType(value);
    }
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
        unsupported("MTLFunction returnType of a function compiled by the MSL translator");
    const uint64_t type = ipa_bridge(IPAMetalFunctionReturnType, ((IPAMetalBinaryLibrary *)_library).handle, _binaryIndex, 0);
    if (type == MTLDataTypeStruct) return [IPAMetalReturnStructType new];
    IPAMetalReturnType *result = [IPAMetalReturnType new];
    result.type = (MTLDataType)type;
    return result;
}
// MTLFunction.h functionConstantsDictionary: the constants the function's
// AIR declares (!air.function_constants), by name.
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
        unsupported("MTLFunction functionConstantsDictionary of a function compiled by the MSL translator");
    NSMutableDictionary *result = [NSMutableDictionary new];
    for (NSDictionary *c in [(IPAMetalBinaryLibrary *)_library declaredConstants:(uint32_t)_binaryIndex]) {
        IPAMetalFunctionConstant *constant = [IPAMetalFunctionConstant new];
        constant.constantName = c[@"name"];
        constant.constantType = [c[@"type"] unsignedIntegerValue];
        constant.constantIndex = [c[@"index"] unsignedIntegerValue];
        constant.constantRequired = [c[@"required"] boolValue];
        if (!constant.constantName.length) unsupported("Metal function constant without a name");
        result[constant.constantName] = constant;
    }
    return result;
}
// MTLLibrary.h: "The list of vertex attributes of a vertex function, or nil",
// and the same for the [[stage_in]] of a kernel. 21D61 Metal reads them from
// the library's public metadata (VATT and VATY, 0x1879c12e0..0x1879c164c) for
// the types that _MTLFunctionInternal checks (0x187aac034, 0x187aac274).
// air_constants.cpp stage_attributes makes the same list from the AIR, which
// libraries compiled here from source have too.
- (NSArray *)attributesOfClass:(NSString *)name {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
        unsupported("MTLFunction stage input attributes of a function compiled by the MSL translator");
    @synchronized (self) {
        if (!_stageAttributes) {
            IPAMetalArgumentsRequest request = {.library = ((IPAMetalBinaryLibrary *)_library).handle, .index = _binaryIndex,
                .constants = (uintptr_t)_constants.bytes, .constants_size = _constants.length};
            NSMutableData *text = [NSMutableData dataWithLength:ipa_bridge(IPAMetalStageAttributes, (uintptr_t)&request, 0, 0)];
            request.result = (uintptr_t)text.mutableBytes;
            request.result_capacity = text.length;
            ipa_bridge(IPAMetalStageAttributes, (uintptr_t)&request, 0, 0);
            NSArray *list = [NSJSONSerialization JSONObjectWithData:text options:0 error:NULL];
            if (![list isKindOfClass:NSArray.class]) unsupported("Metal stage input attributes");
            NSMutableArray *result = [NSMutableArray new];
            for (NSDictionary *a in list) {
                id<IPAMetalAttributeInit> attribute = [NSClassFromString(name) alloc];
                // 21D61 -[MTLVertexAttributeInternal isActive/isPatchData/
                // isPatchControlPointData] (0x187aa3084..0x187aa30bc).
                uint8_t flags = [a[@"active"] boolValue] | ([a[@"patch"] boolValue] << 1) | ([a[@"control"] boolValue] << 2);
                [result addObject:[attribute initWithName:a[@"name"] attributeIndex:[a[@"index"] unsignedIntegerValue]
                                            attributeType:[a[@"type"] unsignedIntegerValue] flags:flags]];
            }
            _stageAttributes = result;
        }
        return _stageAttributes.count ? _stageAttributes : nil;
    }
}
- (NSArray<MTLVertexAttribute *> *)vertexAttributes {
    return _functionType == MTLFunctionTypeVertex ? [self attributesOfClass:@"MTLVertexAttributeInternal"] : nil;
}
- (NSArray<MTLAttribute *> *)stageInputAttributes {
    return _functionType == MTLFunctionTypeVertex ? [self attributesOfClass:@"MTLVertexAttributeInternal"] :
           _functionType == MTLFunctionTypeKernel ? [self attributesOfClass:@"MTLAttributeInternal"] : nil;
}
// SPI -[MTLFunction importedLibraries] (21D61 Metal 0x187aabd68): the
// library data's imports, which its parser (0x1879ba600..0x1879ba9c0) reads
// from the ILST tag of the header extension that follows the function list.
// CoreImage looks for CoreImage.metallib among them (0x19843ce70). Without
// the tag there are none (nil); a list is not read here yet. Only a library of
// format 1.2.3 or later has the extension (0x1879ba580..0x1879ba5a0).
- (NSArray<NSString *> *)importedLibraries {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
        unsupported("MTLFunction importedLibraries of a function compiled by the MSL translator");
    NSData *bytes = metallibImage((IPAMetalBinaryLibrary *)_library, "importedLibraries");
    const uint8_t *base = bytes.bytes;
    uint16_t version[3];
    memcpy(version, base + 4, sizeof version);
    if (version[0] != 1 || version[1] != 2 || version[2] < 3) return nil;
    uint64_t list = 0, listSize = 0;
    memcpy(&list, base + 24, 8);
    memcpy(&listSize, base + 32, 8);
    if (list > bytes.length || bytes.length - list < 4 || listSize > bytes.length - list - 4)
        unsupported("MTLFunction importedLibraries: function list");
    for (uint64_t tag = list + 4 + listSize; tag + 4 <= bytes.length;) {
        if (!memcmp(base + tag, "ENDT", 4)) return nil;
        if (tag + 6 > bytes.length) break;
        if (!memcmp(base + tag, "ILST", 4)) unsupported("MTLFunction importedLibraries: metallib import list (ILST)");
        uint16_t size = 0;
        memcpy(&size, base + tag + 4, 2);
        tag += 6 + size;
    }
    unsupported("MTLFunction importedLibraries: metallib header extension");
}
// The data of one tag of the function's metallib entry (metallib.cpp
// read_metal_library), or nil without it.
- (NSData *)entryTag:(const char *)name of:(NSData *)bytes {
    const uint8_t *base = bytes.bytes;
    uint64_t list = 0, listSize = 0;
    uint32_t count = 0;
    if (bytes.length < 88) unsupported("MTLFunction entry: metallib header");
    memcpy(&list, base + 24, 8);
    memcpy(&listSize, base + 32, 8);
    // The list size counts the entries after the 4-byte count.
    if (list > bytes.length || bytes.length - list < 4 || listSize > bytes.length - list - 4)
        unsupported("MTLFunction entry: function list");
    memcpy(&count, base + list, 4);
    uint64_t at = list + 4;
    const uint64_t end = at + listSize;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t length = 0;
        if (end - at < 4) unsupported("MTLFunction entry");
        memcpy(&length, base + at, 4);
        if (length < 4 || length > end - at) unsupported("MTLFunction entry");
        for (uint64_t tag = at + 4; i == _binaryIndex && tag + 6 <= at + length;) {
            uint16_t size = 0;
            memcpy(&size, base + tag + 4, 2);
            if (!memcmp(base + tag, "ENDT", 4)) break;
            if (tag + 6 + size > at + length) unsupported("MTLFunction entry tag");
            if (!memcmp(base + tag, name, 4)) return [NSData dataWithBytes:base + tag + 6 length:size];
            tag += 6 + size;
        }
        at += length;
    }
    return nil;
}
// SPI (AppleMetalGLRenderer shader cache keys): a pointer to the 32-byte
// hash of the function's bitcode, the HASH tag of its metallib entry
// (MTLLibraryData) or the GL IR digest (newFunctionWithGLESIR).
- (const void *)bitCodeHash {
    @synchronized (self) {
        if (!_bitcodeDigest) {
            if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
                unsupported("MTLFunction bitCodeHash of a function compiled by the MSL translator");
            _bitcodeDigest = [self entryTag:"HASH" of:metallibImage((IPAMetalBinaryLibrary *)_library, "bitCodeHash")];
            if (_bitcodeDigest.length != CC_SHA256_DIGEST_LENGTH) unsupported("MTLFunction bitCodeHash: no HASH for the function");
        }
        return _bitcodeDigest.bytes;
    }
}
// The data of one tag of the function's public metadata: a length and tags at
// the first OFFT offset of the section (21D61 readFunctionPublicOrPrivateMetadata,
// 0x1879c0a8c).
- (NSData *)publicTag:(const char *)name {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
        unsupported("MTLFunction public metadata of a function compiled by the MSL translator");
    NSData *bytes = metallibImage((IPAMetalBinaryLibrary *)_library, "public metadata"), *offsets = [self entryTag:"OFFT" of:bytes];
    const uint8_t *base = bytes.bytes;
    uint64_t section, sectionSize, at;
    memcpy(&section, base + 40, 8);
    memcpy(&sectionSize, base + 48, 8);
    if (offsets.length != 24) unsupported("MTLFunction public metadata: OFFT");
    memcpy(&at, offsets.bytes, 8);
    if (section > bytes.length || sectionSize > bytes.length - section || at > sectionSize)
        unsupported("MTLFunction public metadata: section");
    const uint64_t end = section + sectionSize;
    for (uint64_t tag = section + at + 4; tag + 6 <= end;) {
        uint16_t size = 0;
        memcpy(&size, base + tag + 4, 2);
        if (!memcmp(base + tag, "ENDT", 4)) break;
        if (tag + 6 + size > end) unsupported("MTLFunction public metadata: tag");
        if (!memcmp(base + tag, name, 4)) return [NSData dataWithBytes:base + tag + 6 length:size];
        tag += 6 + size;
    }
    return nil;
}
// The function's AIR module as the library stores it: MDSZ bytes at the third
// OFFT offset of the code section.
- (NSData *)bitcode {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
        unsupported("MTLFunction bitcode of a function compiled by the MSL translator");
    NSData *bytes = metallibImage((IPAMetalBinaryLibrary *)_library, "bitcode");
    NSData *size = [self entryTag:"MDSZ" of:bytes], *offsets = [self entryTag:"OFFT" of:bytes];
    if (size.length != 8 || offsets.length != 24) unsupported("MTLFunction bitcode: entry tags");
    uint64_t code, codeSize, at, length;
    memcpy(&code, (const uint8_t *)bytes.bytes + 72, 8);
    memcpy(&codeSize, (const uint8_t *)bytes.bytes + 80, 8);
    memcpy(&length, size.bytes, 8);
    memcpy(&at, (const uint8_t *)offsets.bytes + 16, 8);
    if (code > bytes.length || codeSize > bytes.length - code || at > codeSize || length > codeSize - at)
        unsupported("MTLFunction bitcode: module range");
    return [bytes subdataWithRange:NSMakeRange(code + at, length)];
}
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; } // a descriptor with others is refused
// MTLLibrary.h: an encoder for the argument buffer the function declares at
// a buffer index.
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
        unsupported("MTLFunction newArgumentEncoderWithBufferIndex for a function compiled from source");
    IPAMetalArgumentMember members[256];
    IPAMetalArgumentQuery query = {.library=((IPAMetalBinaryLibrary *)_library).handle,.index=_binaryIndex,
        .buffer_index=(uint32_t)index,.capacity=256,.members=(uintptr_t)members};
    if (index >= 31 || !ipa_bridge(IPAMetalArgumentLayout,(uintptr_t)&query,0,0))
        unsupported("MTLFunction newArgumentEncoderWithBufferIndex: the buffer index is not an argument buffer");
    if (query.count > 256) unsupported("MTLFunction argument buffer with more than 256 members");
    return (id)[[IPAMetalArgumentEncoder alloc] initWithQuery:query device:self.device];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)index reflection:(MTLArgument * __autoreleasing *)reflection {
    id<MTLArgumentEncoder> encoder = [self newArgumentEncoderWithBufferIndex:index];
    if (reflection) {
        *reflection = nil;
        for (MTLArgument *argument in reflectedArguments((id)self))
            if (argument.type == MTLArgumentTypeBuffer && argument.index == index) *reflection = argument;
    }
    return encoder;
}
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial error:(NSError **)error {
    return [self translatedFor:vertex group:size partial:partial memory:NULL samples:1 error:error];
}
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory error:(NSError **)error {
    return [self translatedFor:vertex group:size partial:partial memory:memory samples:1 samplers:0 error:error];
}
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory samples:(NSUInteger)samples error:(NSError **)error {
    return [self translatedFor:vertex group:size partial:partial memory:memory samples:samples samplers:0 error:error];
}
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory samples:(NSUInteger)samples samplers:(uint32_t)pixelSamplers
                              error:(NSError **)error {
    return [self translatedFor:vertex group:size partial:partial memory:memory samples:samples samplers:pixelSamplers fetched:nil patch:NULL error:error];
}
static IPAMetalTessellation patchSettings(MTLRenderPipelineDescriptor *d, IPAMetalFunction *vertex) {
    if (d.maxTessellationFactor > 64) unsupported("Metal maxTessellationFactor");
    return (IPAMetalTessellation){(uint32_t)vertex.patchType,(uint32_t)vertex.patchControlPointCount,
            (uint32_t)d.tessellationPartitionMode,(uint32_t)d.maxTessellationFactor,(uint32_t)d.tessellationOutputWindingOrder,
            (uint32_t)d.tessellationFactorStepFunction,(uint32_t)d.tessellationControlPointIndexType,
            d.tessellationFactorScaleEnabled,(uint32_t)d.tessellationFactorFormat};
}
// The vertex function for a pipeline with this vertex descriptor.
- (IPAMetalFunction *)translatedForPipeline:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class]) return self;
    MTLVertexDescriptor *inputs = d.vertexDescriptor;
    IPAMetalTessellation patch = {};
    if (self.patchType) patch = patchSettings(d, self);
    NSMutableData *fetched = nil;
    uint32_t whole = 0; // attributes with whole numbers; then those of them that the function reads as floating point
    for (NSUInteger i = 0; inputs && i < 31; ++i) if (ipa_whole_vertex_format((uint32_t)inputs.attributes[i].format)) whole |= 1u << i;
    if (whole && !patch.type) {
        uint32_t real = 0;
        for (MTLVertexAttribute *a in self.vertexAttributes) {
            const MTLDataType type = a.attributeType;
            if (a.attributeIndex < 31 && ((type >= MTLDataTypeFloat && type <= MTLDataTypeFloat4) || (type >= MTLDataTypeHalf && type <= MTLDataTypeHalf4)))
                real |= 1u << a.attributeIndex;
        }
        whole &= real;
    }
    for (NSUInteger i = 0; inputs && i < 31; ++i) {
        MTLVertexAttributeDescriptor *a = inputs.attributes[i];
        if (!a.format || (!patch.type && !ipa_fetched_vertex_format((uint32_t)a.format) && !(whole >> i & 1))) continue;
        MTLVertexBufferLayoutDescriptor *l = a.bufferIndex < 31 ? inputs.layouts[a.bufferIndex] : nil;
        const IPAMetalFetchedAttribute one = {.location=(uint32_t)i,.format=(uint32_t)a.format,.slot=(uint32_t)a.bufferIndex,
            .offset=(uint32_t)a.offset,.stride=(uint32_t)l.stride,.step=(uint32_t)l.stepFunction,.rate=(uint32_t)l.stepRate};
        if (!fetched) fetched = [NSMutableData new];
        [fetched appendBytes:&one length:sizeof one];
    }
    return [self translatedFor:nil group:MTLSizeMake(1,1,1) partial:NO memory:NULL samples:1 samplers:0
                       fetched:fetched patch:patch.type ? &patch : NULL error:error];
}
// fetched: IPAMetalFetchedAttribute of a vertex function, or nil.
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory samples:(NSUInteger)samples samplers:(uint32_t)pixelSamplers
                            fetched:(NSData *)fetched patch:(const IPAMetalTessellation *)patch error:(NSError **)error {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class]) return self;
    NSMutableArray *key = [NSMutableArray arrayWithArray:_functionType == MTLFunctionTypeKernel ?
        @[@(size.width),@(size.height),@(size.depth),@(partial)] : @[@(vertex.linkage)]];
    // A fragment function for a multisample pipeline reads its attachment per sample.
    if (samples > 1) [key addObjectsFromArray:@[@"samples",@(samples)]];
    // Each set of threadgroup memory lengths is a translation of its own.
    for (int i = 0; memory && i < 32; ++i) if (memory[i]) [key addObjectsFromArray:@[@(i),@(memory[i])]];
    // ... and each set of samplers that take texel coordinates.
    if (pixelSamplers) [key addObjectsFromArray:@[@"pixelSamplers",@(pixelSamplers)]];
    if (fetched) [key addObject:fetched];
    if (patch) [key addObject:[NSData dataWithBytes:patch length:sizeof *patch]];
    @synchronized (self) {
        IPAMetalFunction *cached = _linkedFragments[key];
        if (cached) return cached;
        char text[512] = "";
        IPAMetalTranslation request = {.library=((IPAMetalBinaryLibrary *)_library).handle,.index=_binaryIndex,.vertex=patch ? (uintptr_t)patch : vertex.handle,
            .threadgroup={(uint32_t)size.width,(uint32_t)size.height,(uint32_t)size.depth},.partial=partial,
            .error=(uintptr_t)text,.error_capacity=sizeof(text),
            .constants=(uintptr_t)_constants.bytes,.constants_length=_constants.length,.samples=(uint32_t)MAX(samples, 1),
            .pixel_samplers=pixelSamplers,.fetched=(uintptr_t)fetched.bytes,
            .fetched_count=fetched.length / sizeof(IPAMetalFetchedAttribute)};
        if (memory) memcpy(request.threadgroup_memory, memory, sizeof(request.threadgroup_memory));
        uint64_t handle = ipa_bridge(IPAMetalTranslateFunction,(uintptr_t)&request,0,0);
        if (!handle) {
            if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:@{NSLocalizedDescriptionKey:@(text)}];
            return nil;
        }
        IPAMetalFunction *function = [IPAMetalFunction new];
        function.handle = handle;
        function.ownsHandle = YES;
        function.functionType = _functionType;
        function.linkage = request.linkage;
        function.pointSize = request.point_size != 0;
        function.device = self.device;
        function.name = _name;
        if (!_linkedFragments) _linkedFragments = [NSMutableDictionary new];
        _linkedFragments[key] = function;
        return function;
    }
}
- (IPAMetalFunction *)linkedTo:(IPAMetalFunction *)vertex samples:(NSUInteger)samples error:(NSError **)error {
    if ([_library isKindOfClass:IPAMetalBinaryLibrary.class]) {
        if (!vertex.ownsHandle) unsupported("MTLRenderPipelineDescriptor functions from source and from a compiled library");
        return [self translatedFor:vertex group:MTLSizeMake(1,1,1) partial:NO memory:NULL samples:samples error:error];
    }
    if (vertex.ownsHandle) unsupported("MTLRenderPipelineDescriptor functions from a compiled library and from source");
    NSArray *outputs = vertex.stageInterface;
    if (!outputs.count || !_stageInterface.count || [_stageInterface isEqual:outputs]) return self;
    @synchronized (self) {
        IPAMetalFunction *cached = _linkedFragments[outputs];
        if (cached) return cached;
        NSMutableDictionary *options = [_library.compileSettings mutableCopy];
        options[@"linkEntry"] = self.name;
        options[@"vertexOutputs"] = outputs;
        IPAMetalLibrary *linked = [(id)self.device compileMetalSource:_library.source settings:options error:error];
        IPAMetalFunction *function = (id)[linked newFunctionWithName:self.name];
        if (function) {
            if (!_linkedFragments) _linkedFragments = [NSMutableDictionary new];
            _linkedFragments[outputs] = function;
        }
        return function;
    }
}
- (MTLPatchType)patchType { return (MTLPatchType)_patchInfo.firstObject.unsignedIntegerValue; }
- (NSInteger)patchControlPointCount { return _patchInfo ? _patchInfo.lastObject.integerValue : -1; }
@end

// Pipeline reflection with MTLPipelineOptionArgumentInfo: each stage's declared
// resources: from the MSL entry for a function compiled from source (single
// buffer, texture and sampler arguments; "active" means the entry body names
// the argument, where Metal would also drop a reference removed as dead code),
// from the AIR metadata for a precompiled one ("active" is the compiler's
// air.arg_unused). Buffer type information (MTLPipelineOptionBufferTypeInfo)
// comes from the AIR metadata; the MSL translator gives none: reading it stops.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wdeprecated-implementations"
// MSL type name of a member or pointee -> MTLDataType (MTLArgument.h order:
// a scalar, then its 2, 3 and 4 vectors; float and half matrices CxR).
static MTLDataType namedDataType(NSString *name) {
    NSString *type = [name hasPrefix:@"packed_"] ? [name substringFromIndex:7] : name;
    static NSDictionary *scalars;
    static NSRegularExpression *pattern; // immutable and thread safe; compiling one costs far more than a match
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        pattern = [NSRegularExpression regularExpressionWithPattern:@"^([a-z]+?)([2-4])?(?:x([2-4]))?$" options:0 error:NULL];
        scalars = @{@"float":@(MTLDataTypeFloat), @"half":@(MTLDataTypeHalf), @"int":@(MTLDataTypeInt), @"uint":@(MTLDataTypeUInt),
                    @"short":@(MTLDataTypeShort), @"ushort":@(MTLDataTypeUShort), @"char":@(MTLDataTypeChar),
                    @"uchar":@(MTLDataTypeUChar), @"bool":@(MTLDataTypeBool), @"long":@(MTLDataTypeLong), @"ulong":@(MTLDataTypeULong)};
    });
    NSTextCheckingResult *match = [pattern firstMatchInString:type options:0 range:NSMakeRange(0, type.length)];
    NSNumber *scalar = match ? scalars[[type substringWithRange:[match rangeAtIndex:1]]] : nil;
    if (!scalar) unsupported([@"MTLArgument buffer data type " stringByAppendingString:name ?: @"(none)"].UTF8String);
    const NSRange first = [match rangeAtIndex:2], second = [match rangeAtIndex:3];
    const NSUInteger columns = first.location == NSNotFound ? 1 : [type substringWithRange:first].integerValue;
    if (second.location == NSNotFound) return (MTLDataType)(scalar.unsignedIntegerValue + columns - 1);
    const NSUInteger rows = [type substringWithRange:second].integerValue;
    const MTLDataType base = scalar.unsignedIntegerValue == MTLDataTypeFloat ? MTLDataTypeFloat2x2 :
                             scalar.unsignedIntegerValue == MTLDataTypeHalf ? MTLDataTypeHalf2x2 : MTLDataTypeNone;
    if (!base) unsupported([@"MTLArgument buffer matrix type " stringByAppendingString:name].UTF8String);
    return (MTLDataType)(base + (columns - 2) * 3 + (rows - 2));
}
// air.struct_type_info (metal_air.cpp struct_json) as Metal's own type
// objects: MTLStructMemberInternal, MTLArrayTypeInternal, MTLStructTypeInternal.
static MTLDataType argumentMemberType(NSDictionary *argument, id __strong *details);
static MTLStructType *structType(NSArray<NSDictionary *> *members) {
    Class memberClass = objc_getClass("MTLStructMemberInternal"), arrayClass = objc_getClass("MTLArrayTypeInternal"),
          structClass = objc_getClass("MTLStructTypeInternal");
    SEL memberInit = sel_registerName("initWithName:offset:dataType:pixelFormat:aluType:indirectArgumentIndex:render_target:raster_order_group:details:");
    SEL arrayInit = sel_registerName("initWithArrayLength:elementType:stride:pixelFormat:aluType:details:");
    SEL structInit = sel_registerName("initWithMembers:count:");
    if (![memberClass instancesRespondToSelector:memberInit] || ![arrayClass instancesRespondToSelector:arrayInit] ||
        ![structClass instancesRespondToSelector:structInit]) unsupported("Metal struct reflection initializers");
    NSMutableArray *made = [NSMutableArray arrayWithCapacity:members.count];
    for (NSDictionary *m in members) {
        id details = m[@"members"] ? structType(m[@"members"]) : nil;
        MTLDataType type = m[@"argument"] ? argumentMemberType(m[@"argument"], &details) :
                           details ? MTLDataTypeStruct : namedDataType(m[@"type"]);
        if ([m[@"count"] unsignedIntegerValue]) {
            details = (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, id))objc_msgSend)(
                (__bridge_retained void *)[arrayClass alloc], arrayInit, [m[@"count"] unsignedIntegerValue], type, [m[@"size"] unsignedIntegerValue], 0, 0, details);
            type = MTLDataTypeArray;
        }
        [made addObject:(__bridge_transfer id)((void *(*)(void *, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, id))objc_msgSend)(
            (__bridge_retained void *)[memberClass alloc], memberInit, m[@"name"], [m[@"offset"] unsignedIntegerValue], type, 0, 0,
            [m[@"id"] unsignedIntegerValue], 0, 0, details)];
    }
    __unsafe_unretained id list[made.count ?: 1];
    for (NSUInteger i = 0; i < made.count; ++i) list[i] = made[i];
    return (__bridge_transfer id)((void *(*)(void *, SEL, __unsafe_unretained id *, NSUInteger))objc_msgSend)(
        (__bridge_retained void *)[structClass alloc], structInit, list, made.count);
}

// Also what the iOS 16 bindings of a reflection return: 21D61 Metal keeps one
// object per argument (MTLBindingInternal) behind both lists.
@interface IPAMetalArgument : MTLArgument
@property(nonatomic, copy) NSDictionary *info;
@property(nonatomic, strong) IPAMetalFunction *function; // of an argument of an entry point
@end
@implementation IPAMetalArgument
// The protocols of iOS 16, as MTLBindingInternal adopts them.
+ (void)load {
    static const char *const names[] = {"MTLBinding", "MTLBufferBinding", "MTLTextureBinding", "MTLThreadgroupBinding"};
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i) {
        Protocol *protocol = objc_getProtocol(names[i]);
        if (protocol) class_addProtocol(self, protocol);
    }
}
- (NSString *)name { return _info[@"name"]; }
- (MTLArgumentType)type {
    NSString *type = _info[@"type"];
    if ([type isEqualToString:@"buffer"]) return MTLArgumentTypeBuffer;
    if ([type isEqualToString:@"texture"]) return MTLArgumentTypeTexture;
    if ([type isEqualToString:@"sampler"]) return MTLArgumentTypeSampler;
    if ([type isEqualToString:@"threadgroup"]) return MTLArgumentTypeThreadgroupMemory;
    unsupported("MTLArgument type");
}
- (MTLArgumentAccess)access {
    NSString *access = _info[@"access"];
    if ([access isEqualToString:@"read_only"]) return MTLArgumentAccessReadOnly;
    if ([access isEqualToString:@"read_write"]) return MTLArgumentAccessReadWrite;
    if ([access isEqualToString:@"write_only"]) return MTLArgumentAccessWriteOnly;
    unsupported("MTLArgument access");
}
- (NSUInteger)index { return [_info[@"index"] unsignedIntegerValue]; }
- (BOOL)isActive { return [_info[@"active"] boolValue]; }
- (BOOL)isUsed { return self.isActive; } // both read _isUsed (0x187ac6b50, 0x187ac6b60)
- (BOOL)isArgument { return YES; } // every one listed is a parameter of the function
- (NSUInteger)arrayLength { return _info[@"count"] ? [_info[@"count"] unsignedIntegerValue] : 1; }
- (MTLTextureType)textureType {
    NSDictionary *types = @{@"1d":@(MTLTextureType1D), @"1d_array":@(MTLTextureType1DArray), @"2d":@(MTLTextureType2D),
                            @"2d_array":@(MTLTextureType2DArray), @"2d_ms":@(MTLTextureType2DMultisample),
                            @"2d_ms_array":@(MTLTextureType2DMultisampleArray), @"cube":@(MTLTextureTypeCube),
                            @"cube_array":@(MTLTextureTypeCubeArray), @"3d":@(MTLTextureType3D),
                            @"_buffer":@(MTLTextureTypeTextureBuffer)};
    NSNumber *type = _info[@"texture"] ? types[_info[@"texture"]] : nil;
    if (!type) unsupported("MTLArgument textureType");
    return type.unsignedIntegerValue;
}
- (MTLDataType)textureDataType {
    NSDictionary *types = @{@"float":@(MTLDataTypeFloat), @"half":@(MTLDataTypeHalf), @"int":@(MTLDataTypeInt),
                            @"uint":@(MTLDataTypeUInt), @"short":@(MTLDataTypeShort), @"ushort":@(MTLDataTypeUShort)};
    NSNumber *type = _info[@"data"] ? types[_info[@"data"]] : nil;
    if (!type) unsupported("MTLArgument textureDataType");
    return type.unsignedIntegerValue;
}
- (BOOL)isDepthTexture {
    if (!_info[@"texture"]) unsupported("MTLArgument isDepthTexture of a non-texture argument");
    return [_info[@"depth"] boolValue];
}
- (NSDictionary *)bufferInfo {
    if (!_info[@"size"]) unsupported("MTLArgument buffer type information of a function compiled by the MSL translator");
    return _info;
}
- (NSUInteger)bufferAlignment { return [self.bufferInfo[@"alignment"] unsignedIntegerValue]; }
- (NSUInteger)bufferDataSize { return [self.bufferInfo[@"size"] unsignedIntegerValue]; }
- (MTLDataType)bufferDataType {
    return self.bufferInfo[@"members"] ? MTLDataTypeStruct : namedDataType(self.bufferInfo[@"type_name"]);
}
- (MTLStructType *)bufferStructType {
    NSArray *members = self.bufferInfo[@"members"];
    return members ? structType(members) : nil;
}
- (MTLPointerType *)bufferPointerType {
    NSDictionary *info = self.bufferInfo;
    Class pointer = objc_getClass("MTLPointerTypeInternal");
    SEL init = sel_registerName("initWithElementType:elementTypeDescription:access:alignment:dataSize:elementIsIndirectArgumentBuffer:isConstantBuffer:");
    if (![pointer instancesRespondToSelector:init]) unsupported("Metal MTLPointerTypeInternal initializer");
    // init consumes the allocated object and returns it retained.
    return (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger, id, NSUInteger, NSUInteger, NSUInteger, BOOL, BOOL))objc_msgSend)(
        (__bridge_retained void *)[pointer alloc], init, self.bufferDataType, self.bufferStructType, self.access, self.bufferAlignment,
        self.bufferDataSize, [info[@"indirect"] boolValue], [info[@"constant"] boolValue]);
}
- (NSUInteger)threadgroupMemoryAlignment {
    if (self.type != MTLArgumentTypeThreadgroupMemory || !_info[@"alignment"]) unsupported("MTLArgument threadgroupMemoryAlignment");
    return [_info[@"alignment"] unsignedIntegerValue];
}
- (NSUInteger)threadgroupMemoryDataSize {
    if (self.type != MTLArgumentTypeThreadgroupMemory || !_info[@"size"]) unsupported("MTLArgument threadgroupMemoryDataSize");
    return [_info[@"size"] unsignedIntegerValue];
}
@end
// A pointer, texture or sampler of an argument buffer, as MTLStructMember has it.
static MTLDataType argumentMemberType(NSDictionary *info, id __strong *details) {
    IPAMetalArgument *argument = [IPAMetalArgument new];
    argument.info = info;
    *details = nil;
    if (argument.type == MTLArgumentTypeSampler) return MTLDataTypeSampler;
    if (argument.type == MTLArgumentTypeBuffer) {
        *details = argument.bufferPointerType;
        return MTLDataTypePointer;
    }
    if (argument.type != MTLArgumentTypeTexture) unsupported("MTLStructMember of an argument buffer");
    SEL init = sel_registerName("initWithDataType:textureType:access:isDepthTexture:");
    Class type = objc_getClass("MTLTextureReferenceTypeInternal");
    if (![type instancesRespondToSelector:init]) unsupported("Metal MTLTextureReferenceTypeInternal initializer");
    *details = (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
        (__bridge_retained void *)[type alloc], init, argument.textureDataType, argument.textureType, argument.access, argument.isDepthTexture);
    return MTLDataTypeTexture;
}

// A function of a precompiled library reads its arguments from its AIR
// metadata (metal_air.cpp metal_function_arguments) the first time.
static NSArray<NSDictionary *> *declaredArguments(IPAMetalFunction *function) {
    @synchronized (function) {
        if (function.declaredResources) return function.declaredResources;
        if (![function.library isKindOfClass:IPAMetalBinaryLibrary.class])
            unsupported("pipeline reflection of a function without declared arguments");
        NSMutableData *text = [NSMutableData dataWithLength:4096];
        IPAMetalArgumentsRequest request = {((IPAMetalBinaryLibrary *)function.library).handle, function.binaryIndex,
                                            (uintptr_t)text.mutableBytes, text.length};
        uint64_t length = ipa_bridge(IPAMetalFunctionArguments, (uintptr_t)&request, 0, 0);
        if (length > text.length) {
            text.length = length;
            request.result = (uintptr_t)text.mutableBytes;
            request.result_capacity = length;
            length = ipa_bridge(IPAMetalFunctionArguments, (uintptr_t)&request, 0, 0);
        }
        text.length = length;
        NSArray *arguments = [NSJSONSerialization JSONObjectWithData:text options:0 error:nil];
        if (![arguments isKindOfClass:NSArray.class]) unsupported("Metal function arguments result");
        function.declaredResources = arguments;
        return arguments;
    }
}
static NSArray<MTLArgument *> *reflectedArguments(id<MTLFunction> function) {
    if (!function) return nil;
    NSArray<NSDictionary *> *declared = declaredArguments((IPAMetalFunction *)function);
    NSMutableArray *arguments = [NSMutableArray arrayWithCapacity:declared.count];
    for (NSDictionary *info in declared) {
        IPAMetalArgument *argument = [IPAMetalArgument new];
        argument.info = info;
        argument.function = (IPAMetalFunction *)function;
        [arguments addObject:argument];
    }
    return arguments;
}
// SPI -[MTLFunction arguments] of a visible (stitchable) function: one of
// Metal's own MTLBinding objects per !air.stitching_info argument, made as
// 21D61 Metal makes them from the stitching reflection (0x187a4a7c0..
// 0x187a4a9e8): a texture is an MTLTextureBindingInternal; a sampler an
// MTLBindingInternal of type 3; any other value one of type 18 with an
// MTLTypeInternal, 29 with an MTLStructTypeInternal (its type name) or 28 with
// an MTLPointerTypeInternal. CoreImage reads them to bind stitchable kernels
// (0x19833dc4c..0x19833e600: type, dataTypeDescription, typeName, members, name).
static NSUInteger stitchingAccess(NSString *access) {
    if (!access.length || [access isEqualToString:@"sample"] || [access isEqualToString:@"read"]) return MTLArgumentAccessReadOnly;
    if ([access isEqualToString:@"write"]) return MTLArgumentAccessWriteOnly;
    if ([access isEqualToString:@"read_write"]) return MTLArgumentAccessReadWrite;
    unsupported([@"stitching texture access " stringByAppendingString:access].UTF8String);
}
static id stitchingTypeDescription(NSDictionary *t);
static MTLDataType stitchingDataType(NSDictionary *t) {
    NSString *kind = t[@"kind"];
    if ([kind isEqualToString:@"struct"]) return MTLDataTypeStruct;
    if ([kind isEqualToString:@"texture"]) return MTLDataTypeTexture;
    if ([kind isEqualToString:@"sampler"]) return MTLDataTypeSampler;
    if ([kind isEqualToString:@"pointer"]) return MTLDataTypePointer;
    if ([kind isEqualToString:@"array"]) return MTLDataTypeArray;
    return (MTLDataType)[t[@"data"] unsignedIntegerValue];
}
static MTLType *valueType(MTLDataType value) {
    SEL init = sel_registerName("initWithDataType:");
    Class type = objc_getClass("MTLTypeInternal");
    if (![type instancesRespondToSelector:init]) unsupported("Metal MTLTypeInternal initializer");
    return (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger))objc_msgSend)((__bridge_retained void *)[type alloc], init, value);
}
static id textureType(NSUInteger data, NSUInteger shape, NSUInteger access, BOOL depth) {
    SEL init = sel_registerName("initWithDataType:textureType:access:isDepthTexture:");
    Class type = objc_getClass("MTLTextureReferenceTypeInternal");
    if (![type instancesRespondToSelector:init]) unsupported("Metal MTLTextureReferenceTypeInternal initializer");
    return (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
        (__bridge_retained void *)[type alloc], init, data, shape, access, depth);
}
static id pointerType(MTLDataType data, id element, NSUInteger access, NSUInteger alignment, NSUInteger size) {
    SEL init = sel_registerName("initWithElementType:elementTypeDescription:access:alignment:dataSize:elementIsIndirectArgumentBuffer:isConstantBuffer:");
    Class type = objc_getClass("MTLPointerTypeInternal");
    if (![type instancesRespondToSelector:init]) unsupported("Metal MTLPointerTypeInternal initializer");
    return (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger, id, NSUInteger, NSUInteger, NSUInteger, BOOL, BOOL))objc_msgSend)(
        (__bridge_retained void *)[type alloc], init, data, element, access, alignment, size, NO, NO);
}
// 21D61 Metal 0x1879a2048: arrayLength, elementType, stride (32 bits),
// pixelFormat, aluType, and details, retained as elementTypeDescription.
static id arrayType(NSUInteger count, MTLDataType data, uint32_t stride, id element) {
    SEL init = sel_registerName("initWithArrayLength:elementType:stride:pixelFormat:aluType:details:");
    Class type = objc_getClass("MTLArrayTypeInternal");
    if (![type instancesRespondToSelector:init]) unsupported("Metal MTLArrayTypeInternal initializer");
    return (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger, NSUInteger, uint32_t, NSUInteger, NSUInteger, id))objc_msgSend)(
        (__bridge_retained void *)[type alloc], init, count, data, stride, 0, 0, element);
}
// ARGR, the arguments of an extern function in the library's public metadata
// (21D61 0x1879c141c..0x1879c1540): a count, and per argument its name, its
// MTLDataType and what typeFromBuffer (0x187aa595c) reads for that type. Each
// becomes a binding of type 18 at index 0. CoreImage reads them to bind Core
// Image kernels (0x19833dc4c), whose arguments are values, textures, samplers
// and references to matrices.
typedef struct { const uint8_t *bytes; NSUInteger length, at; } IPAReflectionReader;
static uint64_t take(IPAReflectionReader *r, NSUInteger size) {
    uint64_t value = 0;
    if (size > r->length - r->at) unsupported("Metal extern function reflection is truncated");
    memcpy(&value, r->bytes + r->at, size);
    r->at += size;
    return value;
}
static id externType(MTLDataType type, IPAReflectionReader *r) {
    switch (type) {
    case MTLDataTypeStruct: unsupported("Metal extern function argument that is a structure");
    case MTLDataTypeArray: {
        const NSUInteger count = take(r, 4);
        const uint32_t stride = (uint32_t)take(r, 4);
        const MTLDataType element = take(r, 1);
        return arrayType(count, element, stride, externType(element, r));
    }
    case MTLDataTypeTexture: {
        const NSUInteger data = take(r, 1), count = take(r, 4), shape = take(r, 1);
        id texture = textureType(data, shape & 31, shape >> 5 & 3, shape >> 7);
        return count < 2 ? texture : arrayType(count, MTLDataTypeTexture, 0, texture);
    }
    case MTLDataTypePointer: {
        const NSUInteger access = take(r, 1), alignment = take(r, 1), size = take(r, 8) & 0xffff;
        const MTLDataType element = take(r, 1);
        return pointerType(element, externType(element, r), access, alignment, size);
    }
    default: return valueType(type);
    }
}
static NSArray *externBindings(NSData *reflection) {
    IPAReflectionReader r = {reflection.bytes, reflection.length, 0};
    const NSUInteger count = reflection.length ? take(&r, 1) : 0;
    NSMutableArray *bindings = [NSMutableArray arrayWithCapacity:count];
    SEL init = sel_registerName("initWithName:type:access:index:active:arrayLength:typeDescription:");
    Class binding = objc_getClass("MTLBindingInternal");
    if (![binding instancesRespondToSelector:init]) unsupported("Metal binding initializers");
    for (NSUInteger i = 0; i < count; ++i) {
        const char *name = (const char *)r.bytes + r.at;
        const NSUInteger length = strnlen(name, r.length - r.at);
        r.at += length;
        take(&r, 1); // its terminator
        NSString *text = [[NSString alloc] initWithBytes:name length:length encoding:NSUTF8StringEncoding];
        id type = externType(take(&r, 1), &r);
        [bindings addObject:(__bridge_transfer id)((void *(*)(void *, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, BOOL, NSUInteger, id))objc_msgSend)(
            (__bridge_retained void *)[binding alloc], init, text, 18, MTLArgumentAccessReadOnly, 0, YES, 1, type)];
    }
    return bindings;
}
static id stitchingTypeDescription(NSDictionary *t) {
    NSString *kind = t[@"kind"];
    if ([kind isEqualToString:@"value"]) return valueType([t[@"data"] unsignedIntegerValue]);
    if ([kind isEqualToString:@"texture"])
        return textureType([t[@"data"] unsignedIntegerValue], [t[@"texture"] unsignedIntegerValue], stitchingAccess(t[@"name"]), [t[@"depth"] boolValue]);
    if ([kind isEqualToString:@"sampler"]) return nil;
    if ([kind isEqualToString:@"pointer"]) {
        NSDictionary *pointee = t[@"pointee"];
        return pointerType(stitchingDataType(pointee), [pointee[@"kind"] isEqualToString:@"value"] ? nil : stitchingTypeDescription(pointee),
                           MTLArgumentAccessReadOnly, [pointee[@"alignment"] unsignedIntegerValue], [pointee[@"size"] unsignedIntegerValue]);
    }
    if ([kind isEqualToString:@"array"]) {
        NSDictionary *element = t[@"pointee"];
        const NSUInteger count = [t[@"count"] unsignedIntegerValue];
        return arrayType(count, stitchingDataType(element), (uint32_t)([t[@"size"] unsignedIntegerValue] / (count ?: 1)),
                         [element[@"kind"] isEqualToString:@"value"] ? nil : stitchingTypeDescription(element));
    }
    if (![kind isEqualToString:@"struct"]) unsupported("stitching argument type kind");
    Class memberClass = objc_getClass("MTLStructMemberInternal"), structClass = objc_getClass("MTLStructTypeInternal");
    SEL memberInit = sel_registerName("initWithName:offset:dataType:pixelFormat:aluType:indirectArgumentIndex:render_target:raster_order_group:details:");
    SEL structInit = sel_registerName("initWithMembers:count:typeName:");
    if (![memberClass instancesRespondToSelector:memberInit] || ![structClass instancesRespondToSelector:structInit])
        unsupported("Metal struct reflection initializers");
    NSArray *fields = t[@"fields"];
    NSMutableArray *made = [NSMutableArray arrayWithCapacity:fields.count];
    for (NSDictionary *f in fields) {
        NSDictionary *type = f[@"type"];
        [made addObject:(__bridge_transfer id)((void *(*)(void *, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, id))objc_msgSend)(
            (__bridge_retained void *)[memberClass alloc], memberInit, f[@"name"], [f[@"offset"] unsignedIntegerValue],
            stitchingDataType(type), 0, 0, 0, 0, 0, [type[@"kind"] isEqualToString:@"value"] ? nil : stitchingTypeDescription(type))];
    }
    __unsafe_unretained id list[made.count ?: 1];
    for (NSUInteger i = 0; i < made.count; ++i) list[i] = made[i];
    return (__bridge_transfer id)((void *(*)(void *, SEL, __unsafe_unretained id *, NSUInteger, NSString *))objc_msgSend)(
        (__bridge_retained void *)[structClass alloc], structInit, list, made.count, t[@"name"] ?: @"");
}
static NSArray *stitchingBindings(IPAMetalFunction *function) {
    NSMutableData *text = [NSMutableData dataWithLength:16384];
    IPAMetalArgumentsRequest request = {((IPAMetalBinaryLibrary *)function.library).handle, function.binaryIndex,
                                        (uintptr_t)text.mutableBytes, text.length};
    uint64_t length = ipa_bridge(IPAMetalFunctionStitchingArguments, (uintptr_t)&request, 0, 0);
    if (length > text.length) {
        text.length = length;
        request.result = (uintptr_t)text.mutableBytes;
        request.result_capacity = length;
        length = ipa_bridge(IPAMetalFunctionStitchingArguments, (uintptr_t)&request, 0, 0);
    }
    text.length = length;
    NSArray *arguments = [NSJSONSerialization JSONObjectWithData:text options:0 error:nil];
    if (![arguments isKindOfClass:NSArray.class]) unsupported("Metal function stitching arguments result");
    Class binding = objc_getClass("MTLBindingInternal"), textureBinding = objc_getClass("MTLTextureBindingInternal");
    SEL plain = sel_registerName("initWithName:type:access:index:active:arrayLength:");
    SEL typed = sel_registerName("initWithName:type:access:index:active:arrayLength:typeDescription:");
    SEL texture = sel_registerName("initWithName:access:isActive:locationIndex:arraySize:dataType:textureType:isDepthTexture:");
    if (![binding instancesRespondToSelector:plain] || ![binding instancesRespondToSelector:typed] ||
        ![textureBinding instancesRespondToSelector:texture]) unsupported("Metal binding initializers");
    NSMutableArray *bindings = [NSMutableArray arrayWithCapacity:arguments.count];
    NSUInteger index = 0;
    for (NSDictionary *a in arguments) {
        NSDictionary *t = a[@"type"];
        NSString *kind = t[@"kind"];
        id made;
        if ([kind isEqualToString:@"texture"]) {
            made = (__bridge_transfer id)((void *(*)(void *, SEL, NSString *, NSUInteger, BOOL, NSUInteger, NSUInteger, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
                (__bridge_retained void *)[textureBinding alloc], texture, a[@"name"], stitchingAccess(t[@"name"]), YES, index, 1,
                [t[@"data"] unsignedIntegerValue], [t[@"texture"] unsignedIntegerValue], [t[@"depth"] boolValue]);
        } else if ([kind isEqualToString:@"sampler"]) {
            made = (__bridge_transfer id)((void *(*)(void *, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, BOOL, NSUInteger))objc_msgSend)(
                (__bridge_retained void *)[binding alloc], plain, a[@"name"], MTLBindingTypeSampler, MTLArgumentAccessReadOnly, index, YES, 1);
        } else {
            const NSUInteger type = [kind isEqualToString:@"struct"] ? 29 : [kind isEqualToString:@"pointer"] ? 28 : 18;
            made = (__bridge_transfer id)((void *(*)(void *, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, BOOL, NSUInteger, id))objc_msgSend)(
                (__bridge_retained void *)[binding alloc], typed, a[@"name"], type, MTLArgumentAccessReadOnly, index, YES, 1,
                stitchingTypeDescription(t));
        }
        [bindings addObject:made];
        ++index;
    }
    return bindings;
}

// Reflection is filled only for the documented argument options.
static BOOL wantsArguments(MTLPipelineOption options, const char *what) {
    const MTLPipelineOption arguments = MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo;
    if (options & ~(arguments | MTLPipelineOptionFailOnBinaryArchiveMiss)) unsupported(what);
    return (options & arguments) != 0;
}

@interface IPAMetalRenderReflection : MTLRenderPipelineReflection
@property(nonatomic, copy) NSArray<MTLArgument *> *vertexList, *fragmentList;
// The translated vertex function; nil for one compiled from source.
@property(nonatomic, strong) IPAMetalFunction *vertex;
@end
@implementation IPAMetalRenderReflection
- (NSArray<MTLArgument *> *)vertexArguments { return _vertexList; }
- (NSArray<MTLArgument *> *)fragmentArguments { return _fragmentList; }
- (NSArray<MTLArgument *> *)tileArguments { return nil; }
// SPI. 21D61 AGX getRenderPipelineFlags (AGXMetalG16P_B0 0x221e290d4) builds
// it from the compiled stages; AppleMetalGLRenderer reads bits 3, 4 and 6 in
// setRenderPipeline (0x21f1810c4) to mark vertex, fragment and context state
// dirty on a pipeline change. The host binds every draw's state whatever the
// pipeline, so re-sent state is always correct: 3, 4 and 6 are set. Bit 7 is
// the vertex stage writing a point size: the renderer's draw paths
// (0x21f1919ec, 0x21f191aec, 0x21f191c94, 0x21f191324) skip a GL_POINTS draw,
// whose primitive mask 1 << mode it keeps at context offset 0x178, without it.
- (NSUInteger)usageFlags {
    if (!_vertex) unsupported("MTLRenderPipelineReflection usageFlags for a vertex function compiled from source");
    return 1u << 3 | 1u << 4 | 1u << 6 | (_vertex.pointSize ? 1u << 7 : 0);
}
// An empty list for a stage without a function (0x187ac9a58..0x187ac9af4).
- (NSArray *)vertexBindings { return _vertexList ?: @[]; }
- (NSArray *)fragmentBindings { return _fragmentList ?: @[]; }
- (NSArray *)tileBindings { return @[]; }
- (NSArray *)objectBindings { return @[]; }
- (NSArray *)meshBindings { return @[]; }
@end

@interface IPAMetalComputeReflection : MTLComputePipelineReflection
@property(nonatomic, copy) NSArray<MTLArgument *> *list;
@end
@implementation IPAMetalComputeReflection
- (NSArray<MTLArgument *> *)arguments { return _list; }
- (NSArray *)bindings { return _list ?: @[]; }
@end
#pragma clang diagnostic pop

@interface IPAMetalComputePipeline : IPAMetalObject
@property(nonatomic) BOOL supportIndirectCommandBuffers;
@property(nonatomic, strong) IPAMetalFunction *kernel;
@property(nonatomic) NSUInteger maxTotalThreadsPerThreadgroup;
@property(nonatomic, strong) NSMutableDictionary<NSArray *, IPAMetalFunction *> *variants;
- (IPAMetalFunction *)variantForGroup:(MTLSize)size partial:(BOOL)partial memory:(const uint32_t *)memory samplers:(uint32_t)pixelSamplers;
@end
// Build with iOS 14 as the deployment target. Query selectors introduced
// in iOS 15 on the actual descriptor without compiler-rt version probing.
@protocol IPAComputeLibraryLists
- (NSArray *)preloadedLibraries;
- (NSArray *)privateFunctions;
@end
@implementation IPAMetalComputePipeline
// SPI uniqueIdentifier: 21D61 Metal's _MTLComputePipelineState and
// _MTLRenderPipelineState return self (0x187ac37a4 is a bare ret); the AGX
// pipelines a value of their own. CoreImage hashes it into its kernel cache
// keys (0x198337200). The address: unique while the pipeline lives.
- (uint64_t)uniqueIdentifier { return (uint64_t)(uintptr_t)self; }
- (NSUInteger)threadExecutionWidth {
    IPAMetalBinaryLibrary *library = [_kernel.library isKindOfClass:IPAMetalBinaryLibrary.class] ? (id)_kernel.library : nil;
    return ipa_bridge(IPAMetalComputeWidth, library.handle, library ? _kernel.binaryIndex : 0, 0);
}
// Apple Feature Set Tables: Apple9 maximum 1024. The translator supports
// kernels without dynamic threadgroup memory; SM6.x limits a group to 1024.
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
// No kernel here has an imageblock: the translator refuses one.
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size { return 0; }
- (IPAMetalFunction *)variantForGroup:(MTLSize)size partial:(BOOL)partial memory:(const uint32_t *)memory samplers:(uint32_t)pixelSamplers {
    if ([_kernel.library isKindOfClass:IPAMetalBinaryLibrary.class]) {
        NSError *error = nil;
        IPAMetalFunction *fn = [_kernel translatedFor:nil group:size partial:partial memory:memory samples:1 samplers:pixelSamplers error:&error];
        if (!fn) unsupported(error.localizedDescription.UTF8String);
        return fn;
    }
    for (int i = 0; i < 32; ++i)
        if (memory[i]) unsupported("threadgroup memory arguments of a kernel compiled from source");
    if (pixelSamplers) unsupported("unnormalized-coordinate samplers for a kernel compiled from source");
    if (!partial && size.width == 1 && size.height == 1 && size.depth == 1) return _kernel;
    NSArray *key = @[@(size.width),@(size.height),@(size.depth),@(partial)];
    @synchronized (self) {
        IPAMetalFunction *fn = _variants[key];
        if (fn) return fn;
        NSMutableDictionary *opts = [_kernel.library.compileSettings mutableCopy];
        opts[@"computeEntry"] = _kernel.name;
        opts[@"threadsPerThreadgroup"] = @[@(size.width),@(size.height),@(size.depth)];
        opts[@"partialGroups"] = @(partial);
        NSError *error = nil;
        IPAMetalLibrary *library = [(id)self.device compileMetalSource:_kernel.library.source settings:opts error:&error];
        fn = (id)[library newFunctionWithName:_kernel.name];
        if (!fn) unsupported(error.localizedDescription.UTF8String ?: "Metal compute group specialization failed");
        ipa_bridge(IPAMetalPrepareCompute,fn.handle,0,0);
        _variants[key] = fn;
        return fn;
    }
}
@end
@implementation IPAMetalLibrary
// 21D61 _MTLLibrary externFunctionNames (@16@0:8, 0x187aa6374) enumerates
// library extern entries. The paired extern lookup checks functionType == 4
// at 0x187aa64d8. Read the actual directory types, never invent an empty list.
- (id<MTLFunction>)newExternFunctionWithName:(NSString *)name {
    id<MTLFunction> function = [self newFunctionWithName:name];
    // 0x187aa64ac: no function is nil, another type a reported misuse.
    if (function && function.functionType != MTLFunctionTypeExtern) unsupported("MTLLibrary newExternFunctionWithName of a function that is not extern");
    return function;
}
- (NSArray<NSString *> *)externFunctionNames {
    NSMutableArray *names = [NSMutableArray new];
    for (NSString *name in self.functionNames) {
        id<MTLFunction> function = [self newFunctionWithName:name];
        if (function.functionType == MTLFunctionTypeExtern) [names addObject:name];
    }
    return names;
}
- (NSArray<NSString *> *)functionNames {
    NSMutableArray *names = [NSMutableArray arrayWithCapacity:_entries.count];
    for (NSDictionary *entry in _entries) [names addObject:entry[@"name"]];
    return [names copy];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
    for (NSDictionary *entry in _entries) {
        if (![entry[@"name"] isEqualToString:name] || (!entry[@"patch"] && ![entry[@"id"] unsignedLongLongValue])) continue;
        IPAMetalFunction *function = [IPAMetalFunction new];
        function.handle = [entry[@"id"] unsignedLongLongValue];
        function.functionType = [entry[@"type"] unsignedIntegerValue];
        function.stageInterface = entry[@"interface"];
        function.patchInfo = entry[@"patch"];
        function.declaredResources = entry[@"arguments"];
        function.device = self.device;
        function.name = name;
        function.library = self;
        return (id)function;
    }
    return nil;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
    if (![[self functionNames] containsObject:name]) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound
            userInfo:@{NSLocalizedDescriptionKey:name ?: @"Missing function name"}];
        return nil;
    }
    NSMutableDictionary *settings = [_compileSettings mutableCopy];
    settings[@"specialize"] = name;
    settings[@"values"] = @{@"indexed":scalarConstants([values newIndexedConstantArray],NO),
                            @"named":scalarConstants([values newNamedConstantArray],YES)};
    IPAMetalLibrary *specialized = [(id)self.device compileMetalSource:_source settings:settings error:error];
    return [specialized newFunctionWithName:name];
}
// MTLLibrary.h, MTLFunctionConstantValues.h (NSCopying). Snapshot both
// inputs before returning. Dynamic dispatch keeps binary AIR and source
// specialization (including compiler errors) on their synchronous paths.
// 21D61 camera plug-ins specialize with an optional pipeline library.
// With no archive, keep the ordinary source/binary specialization and
// error paths (including validation of required constants).
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
                       pipelineLibrary:(id)library error:(NSError **)error {
    if (library) unsupported("MTLLibrary specialization with pipeline archive");
    return [self newFunctionWithName:name constantValues:values error:error];
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values
         completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSString *functionName = [name copy];
    MTLFunctionConstantValues *constants = [values copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool {
        NSError *error = nil;
        id<MTLFunction> function = [self newFunctionWithName:functionName constantValues:constants error:&error];
        handler(function, error);
    } });
}
- (void)dealloc {
    for (NSDictionary *entry in _entries) {
        uint64_t handle = [entry[@"id"] unsignedLongLongValue];
        if (handle) ipa_bridge(IPAMetalRelease, handle, 0, 0);
    }
}
@end

// 21D61 Metal: MTLFunctionConstantValues keeps the values set by index and by
// name; newIndexedConstantArray / newNamedConstantArray return them as
// objects with dataType and data (MTLNamedConstantValue adds name, the
// indexed form index).
@interface MTLFunctionConstantValues (IPAConstantArrays)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end
@protocol IPAConstantValue <NSObject>
- (MTLDataType)dataType;
- (const void *)data;
@optional
- (NSString *)name;
- (NSUInteger)index;
@end
// Packed size of a function constant type (MTLArgument.h MTLDataType: the
// scalar, then its 2, 3 and 4 component vectors); 0 for other types.
static NSUInteger constantSize(MTLDataType type) {
    static const struct { NSUInteger first, size; } scalars[] = {
        {3, 4} /* float */, {16, 2} /* half */, {29, 4} /* int */, {33, 4} /* uint */, {37, 2} /* short */,
        {41, 2} /* ushort */, {45, 1} /* char */, {49, 1} /* uchar */, {53, 1} /* bool */, {81, 8} /* long */,
        {85, 8} /* ulong */, {121, 2} /* bfloat */,
    };
    for (size_t i = 0; i < sizeof scalars / sizeof scalars[0]; ++i)
        if ((NSUInteger)type >= scalars[i].first && (NSUInteger)type < scalars[i].first + 4)
            return scalars[i].size * ((NSUInteger)type - scalars[i].first + 1);
    return 0;
}
// IPAMetalTranslation.constants (air_constants.h read_constant_values).
static NSData *serializedConstants(MTLFunctionConstantValues *values) {
    if (!values) return nil;
    if (![values respondsToSelector:@selector(newIndexedConstantArray)] || ![values respondsToSelector:@selector(newNamedConstantArray)])
        unsupported("MTLFunctionConstantValues without its constant arrays");
    NSArray *indexed = [values newIndexedConstantArray], *named = [values newNamedConstantArray];
    NSMutableData *out = [NSMutableData new];
    void (^word)(uint32_t) = ^(uint32_t v) { [out appendBytes:&v length:sizeof v]; };
    word((uint32_t)(indexed.count + named.count));
    for (NSArray *list in @[indexed, named]) for (id<IPAConstantValue> value in list) {
        const BOOL byName = list == named;
        if (byName ? ![value respondsToSelector:@selector(name)] : ![value respondsToSelector:@selector(index)])
            unsupported("MTLFunctionConstantValues entry without its index or name");
        const NSUInteger size = constantSize(value.dataType);
        if (!size || !value.data) unsupported("MTLFunctionConstantValues type");
        NSData *name = byName ? [value.name dataUsingEncoding:NSUTF8StringEncoding] : nil;
        word(byName ? UINT32_MAX : (uint32_t)value.index);
        word((uint32_t)value.dataType);
        word((uint32_t)name.length);
        if (name.length) [out appendData:name];
        word((uint32_t)size);
        [out appendBytes:value.data length:size];
    }
    return out;
}

@protocol IPAMetalPatchSupport
- (BOOL)supportsTessellation;
@end

@implementation IPAMetalBinaryLibrary
// Dynamic libraries are not supported (supportsDynamicLibraries), so a library
// here is an executable one, which has no install name (MTLLibrary.h).
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
- (NSArray<NSString *> *)functionNames {
    NSMutableArray *names = [NSMutableArray new];
    for (uint64_t i = 0, length; (length = ipa_bridge(IPAMetalFunctionName,_handle,i,0)); ++i) {
        NSMutableData *text = [NSMutableData dataWithLength:length];
        ipa_bridge(IPAMetalFunctionName,_handle,i,(uintptr_t)text.mutableBytes);
        NSString *name = [[NSString alloc] initWithData:text encoding:NSUTF8StringEncoding];
        if (!name) unsupported("MTLLibrary function name encoding");
        [names addObject:name];
    }
    return names;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
    uint32_t patch[2] = {};
    const BOOL patches = [(id<IPAMetalPatchSupport>)self.device supportsTessellation];
    uint64_t found = name ? ipa_bridge(IPAMetalFindFunction,_handle,(uintptr_t)name.UTF8String,patches ? (uintptr_t)patch : 0) : 0;
    if (!found) return nil;
    IPAMetalFunction *function = [IPAMetalFunction new];
    function.binaryIndex = (uint32_t)found - 1;
    function.functionType = found >> 32;
    if (patch[0]) function.patchInfo = @[@(patch[0]), @((int32_t)patch[1])];
    function.device = self.device;
    function.name = name;
    function.library = self;
    return (id)function;
}
// The host specializes the function with these values when it translates it
// (air_constants.h). For a function without constants they are ignored, as
// in Metal.
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)values error:(NSError **)error {
    IPAMetalFunction *function = (IPAMetalFunction *)[self newFunctionWithName:name];
    if (!function) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorFunctionNotFound
            userInfo:@{NSLocalizedDescriptionKey:name ?: @"Missing function name"}];
        return nil;
    }
    // Metal specializes here: a constant the function uses without
    // is_function_constant_defined needs a value of the declared type.
    NSString *problem = [self constantProblem:function.binaryIndex values:values];
    if (problem) {
        // Logged as well: a caller that ignores the error (21D61 Portrait
        // initWithMetalContext:sensorPort:) otherwise leaves no trace of it.
        fprintf(stderr, "[Metal] %s: %s\n", name.UTF8String, problem.UTF8String);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey:problem}];
        return nil;
    }
    function.constants = serializedConstants(values);
    return (id)function;
}
// The function's declared constants (metal_air.cpp metal_function_constants), read once.
- (NSArray<NSDictionary *> *)declaredConstants:(uint32_t)index {
    @synchronized (self) {
        if (!_constantDeclarations) _constantDeclarations = [NSMutableDictionary new];
        NSArray *known = _constantDeclarations[@(index)];
        if (known) return known;
        NSMutableData *text = [NSMutableData dataWithLength:16384];
        IPAMetalArgumentsRequest request = {_handle, index, (uintptr_t)text.mutableBytes, text.length};
        uint64_t length = ipa_bridge(IPAMetalFunctionConstants, (uintptr_t)&request, 0, 0);
        if (length > text.length) {
            text.length = length;
            request.result = (uintptr_t)text.mutableBytes;
            request.result_capacity = length;
            length = ipa_bridge(IPAMetalFunctionConstants, (uintptr_t)&request, 0, 0);
        }
        text.length = length;
        NSArray *list = [NSJSONSerialization JSONObjectWithData:text options:0 error:NULL];
        if (![list isKindOfClass:NSArray.class]) unsupported("Metal function constant declarations");
        _constantDeclarations[@(index)] = list;
        return list;
    }
}
- (NSString *)constantProblem:(uint32_t)index values:(MTLFunctionConstantValues *)values {
    NSArray<NSDictionary *> *declared = [self declaredConstants:index];
    if (!declared.count) return nil;
    NSArray *indexed = [values newIndexedConstantArray] ?: @[], *named = [values newNamedConstantArray] ?: @[];
    for (NSDictionary *constant in declared) {
        id<IPAConstantValue> value = nil;
        for (id<IPAConstantValue> v in indexed) if (v.index == [constant[@"index"] unsignedIntegerValue]) { value = v; break; }
        if (!value) for (id<IPAConstantValue> v in named) if ([v.name isEqualToString:constant[@"name"]]) { value = v; break; }
        if (!value && [constant[@"required"] boolValue])
            return [NSString stringWithFormat:@"Function constant '%@' (index %@) requires a value", constant[@"name"], constant[@"index"]];
        if (value && value.dataType != [constant[@"type"] unsignedIntegerValue])
            return [NSString stringWithFormat:@"Function constant '%@' (index %@) has MTLDataType %@, the value %lu",
                    constant[@"name"], constant[@"index"], constant[@"type"], (unsigned long)value.dataType];
    }
    return nil;
}
// MTLFunctionDescriptor.h: name, constant values, binary archives to look a
// binary up in (this GPU has none, see IPAMetalBinaryArchive) and options
// (compile to binary, store in a pipeline script), which are not implemented.
// specializedName names the specialization inside binary archives only.
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor error:(NSError **)error {
    if (descriptor.options != MTLFunctionOptionNone) unsupported("MTLFunctionDescriptor options");
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
    if (!binaryArchivesMiss(descriptor.binaryArchives, 0, error)) return nil; // the runtime is iOS 17
#pragma clang diagnostic pop
    return [self newFunctionWithName:descriptor.name constantValues:descriptor.constantValues error:error];
}
- (void)dealloc { if (_handle) ipa_bridge(IPAMetalRelease,_handle,0,0); }
@end

// Public graph nodes retain object identity: two calls with the same name are
// still distinct nodes. The SPI inputs are supplied by the original Metal
// framework (21D61); their getters are read without changing those objects.
static NSArray *stitchGraphs(id descriptor) {
    NSArray *graphs = [descriptor valueForKey:@"functionGraphs"];
    NSArray *functions = [descriptor valueForKey:@"functions"];
    if ([[descriptor valueForKey:@"options"] unsignedIntegerValue]) unsupported("Metal stitching options");
    NSMutableDictionary *byName = [NSMutableDictionary new];
    for (IPAMetalFunction *f in functions) {
        if (![f isKindOfClass:IPAMetalFunction.class] || ![f.library isKindOfClass:IPAMetalBinaryLibrary.class])
            unsupported("Metal stitching requires AIR functions");
        if (byName[f.name] && byName[f.name] != f) unsupported("Metal stitching ambiguous function name");
        byName[f.name] = f;
    }
    NSMutableArray *result = [NSMutableArray new];
    for (id graph in graphs) {
        if ([graph valueForKey:@"outputNode"] || [[graph valueForKey:@"attributes"] count])
            unsupported("Metal stitching non-kernel graph or attributes");
        NSArray *nodes = [graph valueForKey:@"nodes"];
        NSMutableArray *encoded = [NSMutableArray new];
        for (id node in nodes) {
            NSString *name = [node valueForKey:@"name"];
            IPAMetalFunction *function = byName[name];
            if (!function) unsupported("Metal stitching function is absent from descriptor");
            NSMutableArray *args = [NSMutableArray new], *deps = [NSMutableArray new];
            for (id dep in [node valueForKey:@"controlDependencies"]) {
                NSUInteger index = [nodes indexOfObjectIdenticalTo:dep];
                if (index == NSNotFound) unsupported("Metal stitching external dependency");
                [deps addObject:@(index)];
            }
            for (id input in [node valueForKey:@"arguments"]) {
                NSUInteger index = [nodes indexOfObjectIdenticalTo:input], kind = 0, offset = 0;
                BOOL dereference = NO;
                if (index == NSNotFound) {
                    NSString *cls = NSStringFromClass([input class]);
                    if ([cls isEqualToString:@"MTLFunctionStitchingBuiltinThreadPositionInGrid"]) { kind = 1; index = 0; }
                    else if ([cls isEqualToString:@"MTLFunctionStitchingInputBufferAddress"]) {
                        kind = 2; index = [[input valueForKey:@"bindIndex"] unsignedIntegerValue];
                        offset = [[input valueForKey:@"byteOffset"] unsignedIntegerValue];
                        dereference = [[input valueForKey:@"dereference"] boolValue];
                    } else if ([cls isEqualToString:@"MTLFunctionStitchingInputTexture"]) {
                        kind = 3; index = [[input valueForKey:@"bindIndex"] unsignedIntegerValue];
                    } else if ([cls isEqualToString:@"MTLFunctionStitchingInputSampler"]) {
                        kind = 4; index = [[input valueForKey:@"bindIndex"] unsignedIntegerValue];
                    } else unsupported([[NSString stringWithFormat:@"Metal stitching input %@",cls] UTF8String]);
                }
                [args addObject:@{@"kind":@(kind),@"index":@(index),@"offset":@(offset),@"dereference":@(dereference)}];
            }
            BOOL early = [node respondsToSelector:NSSelectorFromString(@"isEarlyReturn")] && [[node valueForKey:@"isEarlyReturn"] boolValue];
            [encoded addObject:@{@"name":name,@"library":@(((IPAMetalBinaryLibrary *)function.library).handle),
                @"function":@(function.binaryIndex),@"arguments":args,@"dependencies":deps,@"early":@(early)}];
        }
        [result addObject:@{@"name":[graph valueForKey:@"functionName"],@"nodes":encoded}];
    }
    return result;
}

static IPAMetalStencilFace stencilFace(MTLStencilDescriptor *d) {
    if (!d) d = [MTLStencilDescriptor new];
    return (IPAMetalStencilFace){(uint32_t)d.stencilFailureOperation, (uint32_t)d.depthFailureOperation,
        (uint32_t)d.depthStencilPassOperation, (uint32_t)d.stencilCompareFunction, d.readMask, d.writeMask};
}

extern uint64_t IPAShimCapabilities;
static char drawableSpaceKey;

static BOOL wideFormat(NSUInteger format) {
    return format == MTLPixelFormatBGR10A2Unorm || (format >= 550 && format <= 555);
}

@interface IPAMetalTexture : IPAMetalAllocationObject {
@public
    atomic_int _reads; // command buffers under way that use a `composed` texture
    atomic_bool _composed; // published by ipa_queue_drawable, read on command buffer commit
}
@property(nonatomic) NSUInteger width, height, depth, mipmapLevelCount, arrayLength, sampleCount;
@property(nonatomic) MTLTextureType textureType;
@property(nonatomic) MTLPixelFormat pixelFormat;
@property(nonatomic) MTLStorageMode storageMode;
@property(nonatomic) MTLTextureUsage usage;
@property(nonatomic) MTLResourceOptions resourceOptions;
@property(nonatomic) MTLTextureSwizzleChannels swizzle;
// SPI writeSwizzleEnabled of the descriptor; views keep it.
@property(nonatomic) BOOL writeSwizzleEnabled;
@property(nonatomic, readonly) BOOL writeSwizzled; // enabled with a non-identity swizzle
@property(nonatomic, getter=isFramebufferOnly) BOOL framebufferOnly;
// 21D61 MTLIOAccelTexture::isDrawable (0x187a7f27c) returns its
// drawable bit; ordinary textures remain false, CAMetalLayer sets it.
@property(nonatomic, getter=isDrawable) BOOL drawable;

// newTextureWithDescriptor:offset:bytesPerRow: of a buffer: its bytes are the texels.
@property(nonatomic, strong) IPAMetalBuffer *linearBuffer;
@property(nonatomic) NSUInteger linearOffset, linearRow;
@property(nonatomic, strong) IPAMetalTexture *parentTexture;
@property(nonatomic) NSUInteger parentRelativeLevel, parentRelativeSlice;
@property(nonatomic, strong) id surfaceOwner;
@property(nonatomic, copy) void (^goneAway)(void); // the deallocator of newTextureWithBytesNoCopy:
@property(atomic) BOOL discarded; // by the pool of its CAMetalLayer
// A whole memoryless texture: the next one of its description takes its host texture over, see ipaKeepMemoryless.
@property(nonatomic) BOOL memorylessWhole;
@property(nonatomic) IPAMetalTextureDescriptor memorylessInfo;
- (IPAMetalTexture *)attachmentAtLevel:(NSUInteger)level slice:(NSUInteger)slice depthPlane:(NSUInteger)plane layers:(NSUInteger)layers;
@end
static uint32_t packedSwizzle(MTLTextureSwizzleChannels s) {
    return (s.red | s.green << 8 | s.blue << 16 | (uint32_t)s.alpha << 24) ^ 0x05040302;
}
// MTLResource.h MTLStorageModeMemoryless: the contents exist only during a render pass, and a device gives such a texture
// no memory, so that making one costs nothing there. QuartzCore makes new ones each time its destination changes (21D61
// CA::OGL::MetalContext::add_memoryless_textures from set_destination_textures), which is every frame of the composed
// windows. Here each has a texture of the host, which takes the main thread about half a millisecond to make: the last
// few that were released serve the next ones of the same description. Nothing can tell, as no pass may load from them.
enum { kMemorylessKept = 4 };
static const CFTimeInterval kMemorylessKeptFor = 2;
static struct { IPAMetalTextureDescriptor info; uintptr_t handle; CFTimeInterval at; } memorylessKept[kMemorylessKept];
static os_unfair_lock memorylessLock = OS_UNFAIR_LOCK_INIT;
// The handles to release: those kept for too long, and with `info` the oldest one when all places are taken.
static void memorylessOld(CFTimeInterval now, BOOL place, uintptr_t gone[kMemorylessKept]) {
    int oldest = -1, free = 0;
    for (int i = 0; i < kMemorylessKept; ++i) {
        gone[i] = 0;
        if (memorylessKept[i].handle && now - memorylessKept[i].at > kMemorylessKeptFor) {
            gone[i] = memorylessKept[i].handle;
            memorylessKept[i].handle = 0;
        }
        if (!memorylessKept[i].handle) ++free;
        else if (oldest < 0 || memorylessKept[i].at < memorylessKept[oldest].at) oldest = i;
    }
    if (place && !free) {
        gone[oldest] = memorylessKept[oldest].handle;
        memorylessKept[oldest].handle = 0;
    }
}
static uintptr_t ipaTakeMemoryless(const IPAMetalTextureDescriptor *info) {
    uintptr_t handle = 0, gone[kMemorylessKept];
    os_unfair_lock_lock(&memorylessLock);
    memorylessOld(CACurrentMediaTime(),NO,gone);
    for (int i = 0; i < kMemorylessKept && !handle; ++i)
        if (memorylessKept[i].handle && !memcmp(&memorylessKept[i].info,info,sizeof *info)) {
            handle = memorylessKept[i].handle;
            memorylessKept[i].handle = 0;
        }
    os_unfair_lock_unlock(&memorylessLock);
    for (int i = 0; i < kMemorylessKept; ++i) if (gone[i]) ipa_bridge(IPAMetalRelease,gone[i],0,0);
    return handle;
}
static void ipaKeepMemoryless(IPAMetalTextureDescriptor info, uintptr_t handle) {
    uintptr_t gone[kMemorylessKept];
    const CFTimeInterval now = CACurrentMediaTime();
    os_unfair_lock_lock(&memorylessLock);
    memorylessOld(now,YES,gone);
    for (int i = 0; i < kMemorylessKept; ++i)
        if (!memorylessKept[i].handle) {
            memorylessKept[i].info = info;
            memorylessKept[i].handle = handle;
            memorylessKept[i].at = now;
            break;
        }
    os_unfair_lock_unlock(&memorylessLock);
    for (int i = 0; i < kMemorylessKept; ++i) if (gone[i]) ipa_bridge(IPAMetalRelease,gone[i],0,0);
}

@implementation IPAMetalTexture {
    NSMutableDictionary<NSNumber *, IPAMetalTexture *> *_attachments;
}
// MTLResource.h: storage occupied, not a tightly packed pixel count.
// A mip or format view references the original D3D12 resource.
- (NSUInteger)allocatedSize {
    if (_parentTexture) return _parentTexture.allocatedSize;
    IPAMetalTextureDescriptor info = {(uint32_t)_textureType, (uint32_t)_pixelFormat,
        (uint32_t)_width, (uint32_t)_height, (uint32_t)_depth, (uint32_t)_mipmapLevelCount,
        (uint32_t)_arrayLength, (uint32_t)_sampleCount, (uint32_t)_usage, packedSwizzle(_swizzle)};
    IPAMetalAllocation layout;
    ipa_bridge(IPAMetalTextureLayout, (uintptr_t)&info, (uintptr_t)&layout, 0);
    return layout.size;
}
- (void)dealloc {
    if (_goneAway) _goneAway();
    if (_memorylessWhole && self.handle) {
        ipaKeepMemoryless(_memorylessInfo,self.handle);
        self.handle = 0;
    }
}
- (BOOL)isComplete { return ipaResourceRetired(self); }
- (void)waitUntilComplete { ipaWaitForResource(self); }
// The memory of a surface is charged to a task (21D61 0x187a7f100).
- (kern_return_t)setOwnerWithIdentity:(mach_port_t)identity {
    extern kern_return_t IOSurfaceSetOwnershipIdentity(IOSurfaceRef, mach_port_t, int, uint32_t);
    IOSurfaceRef surface = (__bridge IOSurfaceRef)(_parentTexture ?: self).surfaceOwner;
    return surface ? IOSurfaceSetOwnershipIdentity(surface, identity, 4, 0) : [super setOwnerWithIdentity:identity];
}
// SPI: 21D61 -[AGXTexture canGenerateMipmapLevels] (0x221e71e40) and the
// AGXG16PFamilyTexture override (0x221b1e728) both return NO.
- (BOOL)canGenerateMipmapLevels { return NO; }
- (BOOL)writeSwizzled {
    const MTLTextureSwizzleChannels identity = MTLTextureSwizzleChannelsDefault;
    return _writeSwizzleEnabled && memcmp(&_swizzle, &identity, sizeof identity);
}
- (id<MTLBuffer>)buffer { return (id)_linearBuffer; }
- (NSUInteger)bufferOffset { return _linearOffset; }
- (NSUInteger)bufferBytesPerRow { return _linearRow; }
- (IOSurfaceRef)iosurface { return (__bridge IOSurfaceRef)(_surfaceOwner ?: (__bridge id)_parentTexture.iosurface); }
- (NSUInteger)iosurfacePlane { return 0; }
- (BOOL)isShareable { return NO; }
- (BOOL)isSparse { return NO; }
// _MTLResource protectionOptions: the protected-content (DRM) options of the
// resource. The virtual GPU makes no protected resources.
- (uint64_t)protectionOptions { return 0; }
- (BOOL)allowGPUOptimizedContents { return YES; }
// SPI: whether the driver keeps the texture lossless-compressed (21D61 Metal
// MTLIOAccelTexture 0x187a7f1b4 reads the flag the driver set). The virtual
// GPU's textures are plain D3D12 resources, never compressed.
- (BOOL)isCompressed { return NO; }
// MTLTexture.h: what an argument buffer stores for the texture.
- (MTLResourceID)gpuResourceID API_AVAILABLE(ios(16.0)) { return (MTLResourceID){self.handle}; }
- (id<MTLResource>)rootResource { return nil; }
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (MTLHazardTrackingMode)hazardTrackingMode { return ipaHazardTracking(_resourceOptions, self.heap); }
// 21D61 -[_MTLResource compressionType] (0x187ad2774): lossy only for a texture
// with a compression footprint, which is one made for lossy compression.
- (MTLTextureCompressionType)compressionType API_AVAILABLE(ios(15.0)) { return MTLTextureCompressionTypeLossless; }
// MTLTexture.h: a texture that shares the storage of this one.
- (IPAMetalTexture *)viewWithFormat:(MTLPixelFormat)format type:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
                              plane:(NSUInteger)plane depth:(NSUInteger)depth swizzle:(MTLTextureSwizzleChannels)swizzle {
    BOOL cube = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    NSUInteger all = _arrayLength * (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray ? 6 : 1);
    if (!levels.length || levels.location >= _mipmapLevelCount || levels.length > _mipmapLevelCount - levels.location ||
        !slices.length || slices.location >= all || slices.length > all - slices.location || (cube && slices.length % 6))
        unsupported("MTLTexture newTextureView levels or slices");
    IPAMetalTexture *view = [IPAMetalTexture new];
    NSUInteger level = levels.location;
    view.width = MAX(1, _width >> level);
    view.height = MAX(1, _height >> level);
    view.depth = depth ? depth : (type == MTLTextureType3D ? MAX(1, _depth >> level) : 1);
    view.arrayLength = cube ? slices.length / 6 : slices.length;
    view.mipmapLevelCount = levels.length;
    view.sampleCount = _sampleCount;
    view.textureType = type;
    view.pixelFormat = format;
    view.storageMode = _storageMode;
    view.usage = _usage;
    view.resourceOptions = _resourceOptions;
    view.swizzle = swizzle;
    view.writeSwizzleEnabled = _writeSwizzleEnabled;
    view.device = self.device;
    view.heap = self.heap;
    view.linearBuffer = _linearBuffer; // the same texels: the host keeps the link in the shared state
    view.linearOffset = _linearOffset;
    view.linearRow = _linearRow;
    IPAMetalTextureView info = {{(uint32_t)type, (uint32_t)format, (uint32_t)view.width, (uint32_t)view.height, (uint32_t)view.depth,
        (uint32_t)levels.length, (uint32_t)view.arrayLength, (uint32_t)_sampleCount, (uint32_t)_usage, packedSwizzle(swizzle)},
        (uint32_t)level, (uint32_t)slices.location, (uint32_t)plane};
    view.handle = ipa_bridge(IPAMetalNewTextureView, self.handle, (uintptr_t)&info, 0);
    return view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels
                                         slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle {
    IPAMetalTexture *view = [self viewWithFormat:format type:type levels:levels slices:slices plane:0 depth:0 swizzle:swizzle];
    view.parentTexture = self;
    view.parentRelativeLevel = levels.location;
    view.parentRelativeSlice = slices.location;
    return (id)view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices {
    return [self newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices swizzle:_swizzle];
}
// SPI the GL renderer compares before making a sample view
// (GLRTextureResource::updateSampleViewIfNeeded 0x21f184f4c): 21D61
// MTLTextureDescriptor keeps swizzle and swizzleKey in one word (+0x54,
// 0x187a7a9b4..0x187a7a9f0), so the key is the swizzle's four bytes.
- (uint32_t)swizzleKey {
    uint32_t key;
    memcpy(&key, &_swizzle, sizeof key);
    return key;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format {
    BOOL cube = _textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray;
    return [self newTextureViewWithPixelFormat:format textureType:_textureType levels:NSMakeRange(0, _mipmapLevelCount)
                                        slices:NSMakeRange(0, _arrayLength * (cube ? 6 : 1))];
}
// One mip of one slice as a render target, made once. It shares the storage,
// so it does not have to keep this object; commands may then use the storage
// longer than this object lives, and ipaKeepMemoryless must not have it.
- (IPAMetalTexture *)attachmentAtLevel:(NSUInteger)level slice:(NSUInteger)slice depthPlane:(NSUInteger)plane layers:(NSUInteger)layers {
    if (layers == 1 && !level && !slice && !plane && (_textureType == MTLTextureType2D || _textureType == MTLTextureType2DMultisample)) return self;
    if (level > 31 || slice > UINT16_MAX || plane > UINT16_MAX || (plane && _textureType != MTLTextureType3D) ||
        !layers || layers > UINT16_MAX ||
        (_textureType == MTLTextureType3D && plane + layers > MAX(1, _depth >> level)))
        unsupported("MTLRenderPassAttachmentDescriptor level, slice or depthPlane");
    NSNumber *key = @(level | slice << 8 | plane << 32 | layers << 48);
    @synchronized (self) {
        IPAMetalTexture *view = _attachments[key];
        if (view) return view;
        for (IPAMetalTexture *whole = self; whole; whole = whole.parentTexture) whole.memorylessWhole = NO;
        // MTLRenderPass.h: renderTargetArrayLength begins at the selected
        // slice (cube faces count separately) or depth plane of this mip.
        const BOOL volume = _textureType == MTLTextureType3D;
        MTLTextureType type = _sampleCount > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
        if (layers > 1) type = volume ? MTLTextureType3D :
            (_sampleCount > 1 ? MTLTextureType2DMultisampleArray : MTLTextureType2DArray);
        view = [self viewWithFormat:_pixelFormat type:type levels:NSMakeRange(level, 1)
                             slices:NSMakeRange(slice, volume ? 1 : layers) plane:plane
                             depth:volume ? layers : 1 swizzle:MTLTextureSwizzleChannelsDefault];
        if (!_attachments) _attachments = [NSMutableDictionary new];
        _attachments[key] = view;
        return view;
    }
}
- (void)transfer:(uint64_t)op bytes:(uintptr_t)bytes region:(MTLRegion)r level:(NSUInteger)level
           slice:(NSUInteger)slice row:(NSUInteger)row image:(NSUInteger)image {
    // AppleMetalGLRenderer reads its private texture over a buffer this way
    // (glReadPixels, 21D61 0x21f190414): the CPU sees private storage too.
    const BOOL linear = op == IPAMetalReadRegionBytes && _linearBuffer;
    if ((self.storageMode != MTLStorageModeShared && !linear) || self.framebufferOnly || self.sampleCount != 1)
        unsupported("MTLTexture CPU transfer storageMode, framebufferOnly or sampleCount");
    if (r.origin.x > UINT32_MAX || r.origin.y > UINT32_MAX || r.origin.z > UINT32_MAX ||
        r.size.width > UINT32_MAX || r.size.height > UINT32_MAX || r.size.depth > UINT32_MAX ||
        level >= self.mipmapLevelCount || slice > UINT32_MAX)
        unsupported("MTLTexture CPU transfer coordinates or subresource");
    IPAMetalTransfer transfer = {(uint32_t)r.origin.x, (uint32_t)r.origin.y, (uint32_t)r.origin.z,
        (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)r.size.depth, (uint32_t)level,
        (uint32_t)slice, bytes, row, image};
    ipa_bridge(op, self.handle, (uintptr_t)&transfer, 0);
}
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image
      fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    [self transfer:IPAMetalReadRegionBytes bytes:(uintptr_t)bytes region:r level:level slice:slice row:row image:image];
}
- (void)getBytes:(void *)out bytesPerRow:(NSUInteger)stride fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level {
    [self getBytes:out bytesPerRow:stride bytesPerImage:0 fromRegion:r mipmapLevel:level slice:0];
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {
    [self transfer:IPAMetalWriteRegion bytes:(uintptr_t)bytes region:r level:level slice:slice row:row image:image];
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)row {
    [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:row bytesPerImage:0];
}
@end

// SPI MTLTextureLayout (21D61 AGXTextureLayout, 0x221e09cf8 to 0x221e0a790): how the texels of a texture lie in memory that the
// client fills itself. ImageIO and QuartzCore arrange compressed images that way, such as the ASTC thumbnails of the photo
// library, and QuartzCore then gives the memory to newTextureWithBytesNoCopy:length:descriptor:deallocator:. The arrangement
// belongs to the driver. This one is linear: slice after slice, in each the levels from the largest, rows without a gap.
//
// The mark tells arrangements apart. It ends the memory, and ImageIO writes it to the image files that hold arranged texels
// and refuses a file with another one ("created on a different hardware", 0x18daae8c4), so it must not be that of AGX.
typedef struct {
    NSUInteger width, height, depth, across, down, deep, alignedWidth, alignedHeight, alignedDepth, blockBytes, rowBytes, imageBytes, bytes;
} IPAMetalLevelInfo;
extern IPAMetalLevelInfo MTLGetTextureLevelInfoForDevice(id<MTLDevice> device, MTLPixelFormat format, NSUInteger width, NSUInteger height,
                                                         NSUInteger depth, NSUInteger samples, NSUInteger level); // 0x1879cbe04
static const char layoutMark[17] = "IPALinearTexture";
@interface IPAMetalMemoryLayout : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLTextureDescriptor *)desc;
@property(nonatomic, readonly) id<MTLDevice> device;
@property(nonatomic, readonly) MTLTextureDescriptor *descriptor;
@property(nonatomic, readonly) NSUInteger size, alignment, texelBytes;
- (void)uploadMemory:(const void *)memory to:(IPAMetalTexture *)texture;
@end
@implementation IPAMetalMemoryLayout {
    NSUInteger _slices, _sliceBytes;
    IPAMetalLevelInfo _levels[16];
    NSUInteger _offsets[16];
}
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLTextureDescriptor *)desc {
    if (!(self = [super init])) return nil;
    _device = device;
    _descriptor = [desc copy];
    const BOOL cube = desc.textureType == MTLTextureTypeCube || desc.textureType == MTLTextureTypeCubeArray;
    _slices = desc.arrayLength * (cube ? 6 : 1);
    if (desc.mipmapLevelCount > sizeof _levels / sizeof *_levels) return nil;
    for (NSUInteger i = 0; i < desc.mipmapLevelCount; ++i) {
        _levels[i] = MTLGetTextureLevelInfoForDevice(nil, desc.pixelFormat, desc.width, desc.height, desc.depth, desc.sampleCount, i);
        _offsets[i] = _sliceBytes;
        _sliceBytes += _levels[i].bytes;
    }
    return _sliceBytes ? self : nil;
}
- (NSUInteger)texelBytes { return _sliceBytes * _slices; }
- (NSUInteger)size { return self.texelBytes + 16; } // 0x221e0a534: the mark
- (NSUInteger)alignment { return _levels[0].bytes < 0x4000 ? 0x80 : 0x4000; } // 0x221e0a458, 0x221e0a4e4
- (MTLSize)copyGranularity {
    return MTLSizeMake(_levels[0].alignedWidth / _levels[0].across, _levels[0].alignedHeight / _levels[0].down, 1);
}
typedef struct { uint64_t words[2]; } IPAMetalLayoutMark;
- (IPAMetalLayoutMark)watermark {
    IPAMetalLayoutMark mark;
    memcpy(&mark, layoutMark, sizeof mark);
    return mark;
}
- (void)initializeTextureMemory:(void *)memory {} // the header of AGX's lossless compression, 0x221e0a140
- (void)finalizeTextureMemory:(void *)memory { memcpy((char *)memory + self.texelBytes, layoutMark, 16); }
- (void)eachRow:(MTLRegion)r slice:(NSUInteger)slice level:(NSUInteger)level linearRow:(NSUInteger)row image:(NSUInteger)image
             do:(void (NS_NOESCAPE ^)(NSUInteger place, NSUInteger linear, NSUInteger bytes))copy {
    if (slice >= _slices || level >= _descriptor.mipmapLevelCount) unsupported("MTLTextureLayout slice or level");
    const IPAMetalLevelInfo l = _levels[level];
    const NSUInteger width = l.alignedWidth / l.across, height = l.alignedHeight / l.down;
    const NSUInteger x = r.origin.x / width, y = r.origin.y / height;
    const NSUInteger across = (r.size.width + width - 1) / width, down = (r.size.height + height - 1) / height;
    if (r.origin.x % width || r.origin.y % height || x + across > l.across || y + down > l.down || r.origin.z + r.size.depth > l.depth)
        unsupported("MTLTextureLayout region");
    const NSUInteger start = slice * _sliceBytes + _offsets[level];
    for (NSUInteger z = 0; z < r.size.depth; ++z)
        for (NSUInteger i = 0; i < down; ++i)
            copy(start + (r.origin.z + z) * l.imageBytes + (y + i) * l.rowBytes + x * l.blockBytes, z * image + i * row, across * l.blockBytes);
}
- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(NSUInteger)offset linearBytesPerRow:(NSUInteger)row
        linearBytesPerImage:(NSUInteger)image toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
               textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region {
    [self eachRow:region slice:slice level:level linearRow:row image:image do:^(NSUInteger place, NSUInteger linear, NSUInteger count) {
        memcpy((char *)memory + place, (const char *)bytes + offset + linear, count);
    }];
}
- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level
                textureRegion:(MTLRegion)region toLinearBytes:(void *)bytes linearOffset:(NSUInteger)offset
            linearBytesPerRow:(NSUInteger)row linearBytesPerImage:(NSUInteger)image {
    [self eachRow:region slice:slice level:level linearRow:row image:image do:^(NSUInteger place, NSUInteger linear, NSUInteger count) {
        memcpy((char *)bytes + offset + linear, (const char *)memory + place, count);
    }];
}
- (void)uploadMemory:(const void *)memory to:(IPAMetalTexture *)texture {
    for (NSUInteger slice = 0; slice < _slices; ++slice)
        for (NSUInteger i = 0; i < _descriptor.mipmapLevelCount; ++i) {
            const IPAMetalLevelInfo l = _levels[i];
            [texture replaceRegion:MTLRegionMake3D(0, 0, 0, l.width, l.height, l.depth) mipmapLevel:i slice:slice
                         withBytes:(const char *)memory + slice * _sliceBytes + _offsets[i] bytesPerRow:l.rowBytes bytesPerImage:l.imageBytes];
        }
}
@end

@interface IPAMetalLayerState : IPAMetalResource {
@public
    _Atomic(BOOL) _collectNamed; // pool discards can come from any thread
    NSUInteger _poolWidth, _poolHeight; // last acquisition, guarded by available
    void (*_onAvailable)(void); // one-shot wake of the window renderer, guarded by available
}
@property(nonatomic, strong) NSCondition *available;
@property(nonatomic) NSUInteger outstanding, nextID;
@property(nonatomic) CFTimeInterval lastPresentation, lastTarget;
@property(nonatomic) uint64_t presentation, queuedPresentation;
@property(nonatomic) NSUInteger waitingPresents; // on the presenter, guarded by the state itself
@property(nonatomic) BOOL ahead; // ipa_present_ahead
@property(nonatomic, strong) dispatch_queue_t presenter;
@property(nonatomic, strong) NSMutableArray<IPAMetalTexture *> *idleTextures;
@property(atomic, strong) IPAMetalTexture *lastTexture, *composing;
@property(nonatomic, strong) id snapshot;
@property(nonatomic) BOOL redrawQueued;
@property(nonatomic, strong) IPAMetalTexture *queued; // the newest picture in the layer's image queue
@property(nonatomic, strong) NSHashTable<IPAMetalTexture *> *named; // weak, serialized by ipa_windows_settle
@property(nonatomic, weak) CAMetalLayer *layer; // read on the main thread, see IPAMetalDrawable
@end
static void leaveImageQueue(IPAMetalTexture *texture);
@implementation IPAMetalLayerState
- (void)discardTexture:(IPAMetalTexture *)texture {
    texture.discarded = YES;
    atomic_store(&_collectNamed,YES);
}
// QuartzCore's renderer keeps the texture it was given for a surface as long as
// the surface is in an image queue, and the texture owns that registration
// (ipa_queue_drawable). Nothing else ends it when the layer goes away.
// The last owner can be a drawable that the GPU has just finished, on another
// thread: a buffer that leaves the queue while the main thread draws a frame
// from it stays with the renderer for good.
- (void)dealloc {
    NSArray<IPAMetalTexture *> *textures = _named.allObjects;
    if (!textures.count) return;
    if (NSThread.isMainThread) for (IPAMetalTexture *texture in textures) leaveImageQueue(texture);
    else dispatch_async(dispatch_get_main_queue(), ^{ for (IPAMetalTexture *texture in textures) leaveImageQueue(texture); });
}
// MTLCommandBuffer.h: minimum duration is measured from this layer's preceding
// presentation, not from encode or commit. A screen changes its picture at its
// refreshes, so the intervals of a device do not add up the time a thread takes
// to wake. Here they are counted from the time the preceding picture was due, if
// it had one. Counted from the time it appeared, each interval would be a little longer than
// a refresh, and an app that draws at every refresh would fill the queue.
- (CFTimeInterval)due:(CFTimeInterval)time relativeToPrevious:(BOOL)relative {
    return !relative ? time : _lastPresentation ? _lastTarget + time : 0;
}
- (void)retire {
    [_available lock];
    --_outstanding;
    void (*wake)(void) = _onAvailable;
    _onAvailable = NULL;
    [_available signal];
    [_available unlock];
    if (wake) wake();
}
@end

static char layerKey;
static BOOL managedPresentation;
static __weak CAMetalLayer *baseLayer;        // main thread
static __weak IPAMetalLayerState *baseState; // the same layer's, for the threads that present
extern void ipa_overlay_frame_changed(CALayer *layer);
extern void ipa_windows_metal_presented(void);

// The host waits for the GPU in some of the calls below. They are made outside
// the lock, so that one layer does not hold up the others, and the texture that
// is read is kept out of the layer's pool until then.
static void presentBase(IPAMetalLayerState *state) {
    IPAMetalTexture *texture;
    @synchronized (CAMetalLayer.class) { state.composing = texture = state.lastTexture; }
    if (!texture) return;
    ipa_bridge(IPAMetalPresent, state.handle, texture.handle, 0);
    @synchronized (CAMetalLayer.class) { if (state.composing == texture) state.composing = nil; }
}

static IPAMetalLayerState *stateOf(CAMetalLayer *layer) {
    @synchronized (layer) {
        IPAMetalLayerState *state = objc_getAssociatedObject(layer, &layerKey);
        if (!state) {
            state = [IPAMetalLayerState new];
            state.handle = ipa_bridge(IPAMetalNewLayer, 0, 0, 0);
            state.available = [NSCondition new];
            state.layer = layer;
            objc_setAssociatedObject(layer, &layerKey, state, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return state;
    }
}

// Window selection runs on the main thread, while other threads present.
BOOL ipa_select_metal_base(CAMetalLayer *layer) {
    IPAMetalLayerState *state = layer ? stateOf(layer) : nil;
    @synchronized (CAMetalLayer.class) {
        managedPresentation = YES;
        if (baseLayer == layer) return NO;
        baseLayer = layer;
        baseState = state;
    }
    presentBase(state);
    return YES;
}
// The next drawable of the layer is the window's picture. Its last one is not.
void ipa_replace_metal_base(CAMetalLayer *layer) {
    IPAMetalLayerState *state = layer ? stateOf(layer) : nil;
    @synchronized (CAMetalLayer.class) { managedPresentation = YES; baseLayer = layer; baseState = state; }
}

// The display behind every window: an opaque black picture of the screen's
// pixels. CAContext.m selects it as the base when no drawable covers the
// window, so that each drawable is one plane at its own place.
CAMetalLayer *ipa_screen_base(void) {
    static CAMetalLayer *layer;
    if (!layer) {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return nil;
        layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.opaque = YES;
    }
    return layer;
}

// Draws the selected screen base once for each size. Synchronous: the
// overlay planes that follow are composed over it.
void ipa_fill_screen_base(CAMetalLayer *layer, CGSize pixels) {
    static CGSize filled;
    IPAMetalLayerState *state = objc_getAssociatedObject(layer, &layerKey);
    if (state.lastTexture && CGSizeEqualToSize(filled, pixels)) return;
    layer.drawableSize = pixels;
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    if (!drawable) unsupported("screen base drawable");
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    static id<MTLCommandQueue> queue;
    if (!queue) queue = [layer.device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    [drawable present];
    filled = pixels;
}

// Match the primaries and transfer used for direct presentation, including
// when the layer changes its color space while a drawable is outstanding.
static CGColorSpaceRef copyDrawableSpace(NSUInteger flags) {
    if (flags & IPAMetalPresentP3)
        return CGColorSpaceCreateWithName(flags & IPAMetalPresentLinear ?
            kCGColorSpaceExtendedLinearDisplayP3 : kCGColorSpaceExtendedDisplayP3);
    return CGColorSpaceCreateWithName(flags & IPAMetalPresentLinear ?
        kCGColorSpaceExtendedLinearSRGB : kCGColorSpaceExtendedSRGB);
}

id ipa_drawable_image(CAMetalLayer *layer) {
    @synchronized (CAMetalLayer.class) {
        IPAMetalLayerState *state = objc_getAssociatedObject(layer, &layerKey);
        IPAMetalTexture *texture = state.lastTexture;
        if (!texture || state.snapshot) return state.snapshot;
        const MTLPixelFormat f = texture.pixelFormat;
        BOOL bgra = f == MTLPixelFormatBGRA8Unorm || f == MTLPixelFormatBGRA8Unorm_sRGB;
        BOOL srgb = f == MTLPixelFormatBGRA8Unorm_sRGB || f == MTLPixelFormatRGBA8Unorm_sRGB;
        NSNumber *spaceFlags = wideFormat(f) ? objc_getAssociatedObject(texture, &drawableSpaceKey) : nil;
        if (!spaceFlags && !bgra && f != MTLPixelFormatRGBA8Unorm && f != MTLPixelFormatRGBA8Unorm_sRGB)
            unsupported("upper CAMetalLayer drawable pixel format");
        NSUInteger row = texture.width * 4;
        NSMutableData *data = [NSMutableData dataWithLength:row * texture.height];
        IPAMetalReadRegion region = {0,0,(uint32_t)texture.width,(uint32_t)texture.height,(uintptr_t)data.mutableBytes,row};
        ipa_bridge(IPAMetalReadPixels, texture.handle, (uintptr_t)&region, 0);
        CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
        CGColorSpaceRef space = spaceFlags ? copyDrawableSpace(spaceFlags.unsignedIntegerValue) :
                                srgb ? CGColorSpaceCreateWithName(kCGColorSpaceSRGB) : CGColorSpaceCreateDeviceRGB();
        CGBitmapInfo format = bgra ? kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst :
                                     kCGBitmapByteOrder32Big | kCGImageAlphaPremultipliedLast;
        CGImageRef image = CGImageCreate(texture.width,texture.height,8,32,row,space,format,provider,NULL,true,kCGRenderingIntentDefault);
        CGColorSpaceRelease(space);
        CGDataProviderRelease(provider);
        if (!image) unsupported("CAMetalLayer drawable CGImage");
        state.snapshot = CFBridgingRelease(image);
        return state.snapshot;
    }
}

BOOL ipa_can_present_overlay_texture(CAMetalLayer *layer, BOOL *empty) {
    @synchronized (CAMetalLayer.class) {
        IPAMetalLayerState *state = objc_getAssociatedObject(layer,&layerKey);
        IPAMetalTexture *texture = state.lastTexture;
        // Match ipa_drawable_image above. An acquired but unpresented
        // drawable is not an image. A later upper present queues a redraw
        // on the main thread under this same lock.
        if (empty) *empty = !texture && !state.snapshot;
        return texture && (texture.pixelFormat == MTLPixelFormatBGRA8Unorm ||
                           texture.pixelFormat == MTLPixelFormatRGBA8Unorm);
    }
}

BOOL ipa_present_overlay_texture(CAMetalLayer *layer, const IPAMetalOverlayBitmap *bitmap) {
    IPAMetalLayerState *state = objc_getAssociatedObject(layer,&layerKey);
    IPAMetalTexture *texture;
    @synchronized (CAMetalLayer.class) {
        texture = state.lastTexture;
        if (!texture || (texture.pixelFormat != MTLPixelFormatBGRA8Unorm &&
                         texture.pixelFormat != MTLPixelFormatRGBA8Unorm)) return NO;
        state.composing = texture;
    }
    ipa_bridge(IPAMetalOverlayTexture,texture.handle,(uintptr_t)bitmap,0);
    state.composing = nil;
    return YES;
}

BOOL ipa_present_overlay_layers(NSArray *layers, IPAFilteredOverlayLayer *planes) {
    NSMutableArray<IPAMetalLayerState *> *states = [NSMutableArray array];
    BOOL complete = YES;
    @synchronized (CAMetalLayer.class) {
        for (NSUInteger i = 0; i < layers.count; ++i) {
            if (layers[i] == NSNull.null) continue;
            IPAMetalLayerState *state = objc_getAssociatedObject(layers[i],&layerKey);
            IPAMetalTexture *texture = state.lastTexture;
            if (!texture || (texture.pixelFormat != MTLPixelFormatBGRA8Unorm &&
                             texture.pixelFormat != MTLPixelFormatRGBA8Unorm)) { complete = NO; break; }
            planes[i].plane.texture = texture.handle;
            state.composing = texture;
            [states addObject:state];
        }
    }
    if (complete) ipa_bridge(IPAMetalFilteredOverlayLayers,(uintptr_t)planes,layers.count,0);
    for (IPAMetalLayerState *state in states) state.composing = nil;
    return complete;
}

// The layer's picture for QuartzCore's own renderer (WindowRenderer.m). A
// device presents a drawable by putting its IOSurface into the CAImageQueue
// that CAMetalLayer keeps as its contents (21D61 layer_private_present_impl
// 0x1894d77d8: CAImageQueueInsertImage_ with type 3, flag bit 0 for an opaque
// layer, bit 1 to replace the images before it). CA::OGL then asks the device
// for a texture over that surface. Here the surface only names the drawable's
// texture, which newTextureWithDescriptor:iosurface:plane: gives back: the
// pixels never leave the GPU.
static char surfaceTextureKey, textureSurfaceKey;
@interface IPAQueuedSurface : NSObject
@property(nonatomic, strong) id queue, surface, space;
@property(nonatomic) uint64_t buffer;
@end
extern BOOL ipa_image_queue(id contents);
static struct {
    uint64_t (*add)(CFTypeRef, IOSurfaceRef, uint32_t);
    void (*remove)(CFTypeRef, uint64_t);
    BOOL (*insert)(CFTypeRef, double, uint32_t, uint64_t, uint32_t, void *, void *);
    uint64_t (*consume)(CFTypeRef, double, double, uint32_t);
    void (*collect)(CFTypeRef);
} imageQueue;
@implementation IPAQueuedSurface
- (void)dealloc { if (_buffer) imageQueue.remove((__bridge CFTypeRef)_queue,_buffer); }
@end
@interface IPASurfaceTexture : NSObject
@property(nonatomic, weak) IPAMetalTexture *texture;
@end
@implementation IPASurfaceTexture
@end
static IPAMetalTexture *textureOfSurface(IOSurfaceRef surface) {
    return [objc_getAssociatedObject((__bridge id)surface,&surfaceTextureKey) texture];
}

// Not while it is the newest picture: CAImageQueueDeleteBuffer (0x18964a3c4)
// takes the buffer out of the queue's table at once, and images name buffers.
static void leaveImageQueue(IPAMetalTexture *texture) {
    objc_setAssociatedObject(texture,&textureSurfaceKey,nil,OBJC_ASSOCIATION_RETAIN);
}

static BOOL cannotQueue(const char *reason) { // IPA_TRACE_GPU_WINDOWS
    static int trace = -1;
    if (trace < 0) trace = getenv("IPA_TRACE_GPU_WINDOWS") != NULL;
    if (trace) fprintf(stderr,"[gpu-windows] a drawable cannot be queued: %s\n",reason);
    return NO;
}

// A drawable can leave the pool after the last insertion. Even when
// that picture stays on screen, older registrations can now go away.
static void collectDiscarded(IPAMetalLayerState *state, IPAMetalTexture *texture) {
    // Claim the work before walking the weak table so a concurrent
    // discard stays pending for the next frame.
    if (!atomic_exchange(&state->_collectNamed,NO)) return;
    for (IPAMetalTexture *old in state.named.allObjects) if (old.discarded) {
        if (old == texture) { atomic_store(&state->_collectNamed,YES); continue; }
        leaveImageQueue(old);
        [state.named removeObject:old];
    }
}

static BOOL loadImageQueue(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        imageQueue.add = dlsym(RTLD_DEFAULT,"CAImageQueueRegisterIOSurfaceBuffer");
        imageQueue.remove = dlsym(RTLD_DEFAULT,"CAImageQueueDeleteBuffer");
        imageQueue.insert = dlsym(RTLD_DEFAULT,"CAImageQueueInsertImage");
        imageQueue.consume = dlsym(RTLD_DEFAULT,"CAImageQueueConsumeUnconsumedInRange");
        imageQueue.collect = dlsym(RTLD_DEFAULT,"CAImageQueueCollect");
    });
    return imageQueue.add && imageQueue.remove && imageQueue.insert && imageQueue.consume && imageQueue.collect;
}

// As for a drawable, keep the buffer registration until its replacement
// has entered the queue. The caller serializes this with CARenderer.
BOOL ipa_queue_surface(CFTypeRef queue, IOSurfaceRef surface, uint64_t *buffer) {
    if (!loadImageQueue()) return NO;
    const uint64_t next = imageQueue.add(queue,surface,0);
    if (!next) return NO;
    imageQueue.consume(queue,-INFINITY,INFINITY,0);
    imageQueue.collect(queue);
    const BOOL inserted = imageQueue.insert(queue,0,3,next,2,NULL,NULL);
    if (!inserted) imageQueue.remove(queue,next);
    else {
        if (*buffer && *buffer != next) imageQueue.remove(queue,*buffer);
        *buffer = next;
    }
    return inserted;
}

// Only read layer properties on the main thread. A later present can
// update the same committed queue while the app lays out its next tree.
static BOOL queuePicture(IPAMetalLayerState *state, id queue, id space, BOOL opaque, BOOL *changed) {
    if (!loadImageQueue()) return cannotQueue("no CAImageQueue functions");
    IPAMetalTexture *texture;
    // Take the picture and its serial together. A present can complete
    // during insertion, and lastPresentation belongs to the presenter.
    uint64_t presentation;
    @synchronized (CAMetalLayer.class) {
        state.composing = texture = state.lastTexture;
        presentation = state.presentation;
    }
    if (!texture) return YES; // nothing was presented
    if (texture == state.queued && presentation == state.queuedPresentation) {
        if (atomic_load(&state->_collectNamed)) collectDiscarded(state,texture);
        return YES;
    }
    if (!ipa_image_queue(queue)) return cannotQueue("no CAImageQueue in the layer");
    // What four_cc_to_mtl_format (21D61 0x18942d944) reads as the same format.
    OSType format;
    int element = 4;
    const MTLPixelFormat f = texture.pixelFormat;
    if (wideFormat(f)) {
        NSNumber *flags = objc_getAssociatedObject(texture, &drawableSpaceKey);
        if (!flags) return cannotQueue("wide drawable without negotiation");
        // The GPU backing of a curved view holds decoded light. A linear
        // layer needs the stored codes instead. Use the tagged CPU snapshot.
        if ((f & 1) && (flags.unsignedIntegerValue & IPAMetalPresentLinear))
            return cannotQueue("encoded XR in linear layer");
        space = CFBridgingRelease(copyDrawableSpace(flags.unsignedIntegerValue));
    }
    switch (f) {
    case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB: format = 'BGRA'; break;
    case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: format = 'RGBA'; break;
    case MTLPixelFormatRGB10A2Unorm: format = 'R10k'; break;
    // 21D61 -[CAMetalLayer setPixelFormat:] 0x1894d5660..0x1894d5738.
    case MTLPixelFormatBGR10A2Unorm: format = 'l10r'; break;
    case MTLPixelFormatBGRA10_XR: format = 'w40a'; element = 8; break;
    case MTLPixelFormatBGR10_XR: format = 'w30r'; break;
    case 550: format = 'b3a8'; break;
    case 551:
    case MTLPixelFormatBGRA10_XR_sRGB:
    case MTLPixelFormatBGR10_XR_sRGB: {
        // This named surface refers to a GPU image (textureOfSurface).
        // Its samples already are linear. Describe them to QuartzCore as
        // such instead of requesting an incompatible raw XR view.
        CGColorSpaceRef linear = space ? CGColorSpaceCreateExtendedLinearized((__bridge CGColorSpaceRef)space) :
                                         CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB);
        if (!linear) return cannotQueue("XR layer color space");
        space = CFBridgingRelease(linear);
        format = 'RGhA'; element = 8;
        break;
    }
    case MTLPixelFormatRGBA16Float: format = 'RGhA'; element = 8; break;
    default: return cannotQueue("pixel format");
    }
    // The values of the picture are in the layer's space; the renderer converts
    // them to the display's. RGBA16Float layers are linear without being told
    // (-[CAMetalLayer setPixelFormat:] 0x1894d577c); XR defaults to extended sRGB.
    IPAQueuedSurface *entry = objc_getAssociatedObject(texture,&textureSurfaceKey);
    if (entry.queue != queue || (entry.space != space && ![entry.space isEqual:space])) {
        IOSurfaceRef surface = entry ? (__bridge IOSurfaceRef)entry.surface : NULL;
        if (surface) CFRetain(surface);
        else {
            surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(texture.width),(id)kIOSurfaceHeight:@(texture.height),
                                      (id)kIOSurfaceBytesPerElement:@(element),(id)kIOSurfacePixelFormat:@(format)});
            if (!surface) return cannotQueue("IOSurface");
            IPASurfaceTexture *named = [IPASurfaceTexture new];
            named.texture = texture;
            objc_setAssociatedObject((__bridge id)surface,&surfaceTextureKey,named,OBJC_ASSOCIATION_RETAIN);
        }
        CFStringRef name = space ? CGColorSpaceCopyName((__bridge CGColorSpaceRef)space) : NULL;
        CFPropertyListRef value = !space || (name && CFEqual(name,kCGColorSpaceSRGB)) ? NULL : CGColorSpaceCopyPropertyList((__bridge CGColorSpaceRef)space);
        if (value) IOSurfaceSetValue(surface,kIOSurfaceColorSpace,value);
        else IOSurfaceRemoveValue(surface,kIOSurfaceColorSpace);
        if (value) CFRelease(value);
        if (name) CFRelease(name);
        entry = [IPAQueuedSurface new];
        entry.queue = queue;
        entry.space = space;
        entry.surface = CFBridgingRelease(surface);
        entry.buffer = imageQueue.add((__bridge CFTypeRef)queue,(__bridge IOSurfaceRef)entry.surface,0);
        if (!entry.buffer) return cannotQueue("buffer registration");
        objc_setAssociatedObject(texture,&textureSurfaceKey,entry,OBJC_ASSOCIATION_RETAIN);
        atomic_store(&texture->_composed, true);
        if (!state.named) state.named = [NSHashTable weakObjectsHashTable];
        [state.named addObject:texture];
        // A drawable may already have left the pool before registration.
        if (texture.discarded) atomic_store(&state->_collectNamed,YES);
    }
    // Images of frames that were never drawn: all but one (0x189648ab8).
    imageQueue.consume((__bridge CFTypeRef)queue,-INFINITY,INFINITY,0);
    imageQueue.collect((__bridge CFTypeRef)queue);
    if (!imageQueue.insert((__bridge CFTypeRef)queue,0,3,entry.buffer,2 | (opaque ? 1 : 0),NULL,NULL)) return cannotQueue("full image queue");
    if (changed) *changed = YES;
    state.queued = texture;
    state.queuedPresentation = presentation;
    collectDiscarded(state,texture);
    return YES;
}

BOOL ipa_queue_drawable(CAMetalLayer *layer, NSMutableArray *updates) {
    IPAMetalLayerState *state = objc_getAssociatedObject(layer,&layerKey);
    if (!state) return YES;
    id queue = layer.contents, space = (__bridge id)layer.colorspace;
    const BOOL opaque = layer.opaque;
    if (!queuePicture(state,queue,space,opaque,NULL)) return NO;
    if (queue) [updates addObject:^BOOL(BOOL *changed){
        return queuePicture(state,queue,space,opaque,changed);
    }];
    return YES;
}

// The layer is weak (21D61 -[CAMetalDrawable initWithDrawablePrivate:layer:]
// 0x1894c7db4). The GPU's thread is often the last to let go of a drawable. A
// layer that went away there, out of the main thread's transactions, stayed in
// the renderer's tree with its pictures. So that thread never holds the layer.
@interface IPAMetalDrawable : IPAMetalObject
@property(nonatomic, weak) CAMetalLayer *layer;
@property(nonatomic, strong) IPAMetalTexture *texture;
@property(nonatomic, strong) IPAMetalLayerState *state, *pool;
@property(nonatomic) NSUInteger drawableID;
@property(atomic) CFTimeInterval presentedTime;
@end
@implementation IPAMetalDrawable {
    NSMutableArray<MTLDrawablePresentedHandler> *_presentedHandlers;
    BOOL _presenting;
}
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)handler {
    @synchronized (self) {
        if (!_state || !handler) unsupported("MTLDrawable addPresentedHandler after present or nil callback");
        if (!_presentedHandlers) _presentedHandlers = [NSMutableArray new];
        [_presentedHandlers addObject:[handler copy]];
    }
}
// A present returns at once, and the picture changes when it is due: on a
// device the time goes with the surface into the layer's image queue (21D61
// layer_private_present_impl 0x1894d77d8), and neither the thread nor the
// command buffer waits for it. Apps count on that. A renderer that starts a
// frame when an earlier buffer has completed would otherwise stand still until
// the earlier picture is on the screen, often on the main thread. The drawable
// stays taken until then, which is what -nextDrawable waits for. The pictures
// of a layer appear in the order of their presents.
- (void)presentAt:(CFTimeInterval)time relativeToPrevious:(BOOL)relative {
    if (!isfinite(time) || time < 0) unsupported("MTLDrawable presentation time or duration");
    IPAMetalLayerState *state;
    dispatch_queue_t presenter = nil;
    @synchronized (self) {
        if (!_state || _presenting) unsupported("CAMetalDrawable present twice");
        _presenting = YES;
        state = _state;
    }
    @synchronized (state) {
        if (state.waitingPresents || [state due:time relativeToPrevious:relative] > CACurrentMediaTime()) {
            if (!state.presenter) state.presenter = dispatch_queue_create("dev.ipaworkbench.metal.present",
                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,QOS_CLASS_USER_INTERACTIVE,0));
            presenter = state.presenter;
            ++state.waitingPresents;
        } else [self showAt:time relativeToPrevious:relative];
    }
    if (!presenter) { [self shown]; return; }
    dispatch_async(presenter, ^{ @autoreleasepool {
        CFTimeInterval deadline, remaining;
        @synchronized (state) { deadline = [state due:time relativeToPrevious:relative]; }
        if (state.ahead) {
            // Only this queue presents while waitingPresents counts, and the lock is not needed for the order. The
            // thread that schedules the next picture must not wait for the host here.
            [self showAt:deadline relativeToPrevious:NO];
            @synchronized (state) { --state.waitingPresents; }
            [self shown];
            return;
        }
        while ((remaining = deadline - CACurrentMediaTime()) > 0) {
            double seconds = fmin(remaining, 3600.0);
            time_t whole = (time_t)seconds;
            struct timespec duration = {whole, (long)((seconds - whole) * 1e9)};
            if (nanosleep(&duration, NULL) && errno != EINTR) unsupported("MTLDrawable timed presentation sleep");
        }
        @synchronized (state) {
            [self showAt:time relativeToPrevious:relative];
            --state.waitingPresents;
        }
        [self shown];
    } });
}
// With the state locked.
- (void)showAt:(CFTimeInterval)time relativeToPrevious:(BOOL)relative {
    const CFTimeInterval deadline = [_state due:time relativeToPrevious:relative];
    const BOOL timed = deadline > CACurrentMediaTime() - 0.002;
    BOOL upper;
    IPAMetalLayerState *selected = nil;
    @synchronized (CAMetalLayer.class) { upper = managedPresentation && baseState != _state; }
    // The host copies the picture first and then waits for the time.
    const uint64_t due = !upper && _state.ahead && deadline > CACurrentMediaTime() ? (uint64_t)(deadline*24e6) << 1 : 0;
    const uint64_t bits = ipa_bridge(IPAMetalPresent, _state.handle, _texture.handle, upper | due);
    @synchronized (CAMetalLayer.class) {
        // The main thread selected another layer during the call.
        if (managedPresentation && (baseState == _state) == upper) selected = baseState;
        // The layer shows its last drawable until the next one, also when
        // it was presented before the windows were first composed.
        _state.lastTexture = _texture;
        ++_state.presentation;
        _state.snapshot = nil;
        // A former base can now be a tile in the windows. The main thread
        // may have queued its previous texture while the host was presenting.
        // Redrawing the new base alone would leave that tile one frame behind.
        if (managedPresentation && baseState != _state && !_state.redrawQueued) {
            IPAMetalLayerState *state = _state;
            state.redrawQueued = YES;
            dispatch_async(dispatch_get_main_queue(), ^{
                @synchronized (CAMetalLayer.class) { state.redrawQueued = NO; }
                CAMetalLayer *layer = state.layer;
                if (layer) ipa_overlay_frame_changed(layer);
            });
        }
    }
    if (upper || selected) ipa_windows_metal_presented();
    if (selected) presentBase(selected);
    CFTimeInterval presented;
    memcpy(&presented, &bits, sizeof(presented));
    self.presentedTime = _state.lastPresentation = presented;
    _state.lastTarget = timed ? deadline : presented;
}
- (void)shown {
    NSArray *handlers;
    @synchronized (self) {
        [_state retire];
        _state = nil;
        handlers = _presentedHandlers;
        _presentedHandlers = nil;
    }
    if (handlers.count) dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        for (MTLDrawablePresentedHandler handler in handlers) handler((id)self);
    });
}
- (void)present { [self presentAt:0 relativeToPrevious:NO]; }
- (void)presentAtTime:(CFTimeInterval)time { [self presentAt:time relativeToPrevious:NO]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration {
    [self presentAt:ipa_frame_duration(duration) relativeToPrevious:YES];
}
- (void)dealloc {
    if (_state) [_state retire];
    // CAMetalLayer hands the same few textures out again. The drawable is the
    // last owner once the frame has been presented and its buffer completed.
    IPAMetalLayerState *pool = _pool;
    IPAMetalTexture *texture = _texture;
    if (!pool || !texture) return;
    [pool.available lock];
    if (!pool.idleTextures) pool.idleTextures = [NSMutableArray new];
    // A drawable can outlive the nextDrawable call that purged its size.
    // The layer may never draw again after that resize.
    if (texture.width != pool->_poolWidth || texture.height != pool->_poolHeight) {
        [pool discardTexture:texture];
    } else {
        // Readers keep their own references. Count those entries too, as
        // they become ready without another return. Keep the displayed
        // picture in the budget even when its drawable comes back last.
        NSMutableArray<IPAMetalTexture *> *idle = pool.idleTextures;
        [idle addObject:texture];
        if (idle.count > 3) {
            IPAMetalTexture *displayed = pool.lastTexture;
            NSUInteger victim = texture == displayed ? 0 : idle.count - 1;
            for (NSUInteger i = 0; i < idle.count; ++i) {
                IPAMetalTexture *item = idle[i];
                if (item != displayed && atomic_load(&item->_reads)) { victim = i; break; }
            }
            [pool discardTexture:idle[victim]];
            [idle removeObjectAtIndex:victim];
        }
    }
    [pool.available unlock];
}
@end

@class IPAMetalQueue, IPAMetalCommandBuffer;
// CPU-encoded MTLIndirectCommandBuffer. Each slot owns the arguments it
// records, independently of the caller's descriptor and of other slots.
// A reset leaves existing references to the slot usable.
typedef void (^IPAIndirectOperation)(id encoder);
typedef void (^IPAIndirectExecution)(IPAMetalCommandBuffer *owner);

@interface IPAIndirectCommand : IPAMetalObject
@property(nonatomic, strong) MTLIndirectCommandBufferDescriptor *descriptor;
- (void)reset;
- (void)encodeInto:(id)encoder inheritedPipeline:(id)pipeline;
@end
@implementation IPAIndirectCommand {
    id _pipeline;
    NSMutableDictionary<NSNumber *, IPAIndirectOperation> *_bindings;
    IPAIndirectOperation _operation;
}
- (void)reset {
    _pipeline = nil;
    _bindings = nil;
    _operation = nil;
}
- (void)bind:(IPAIndirectOperation)operation key:(NSUInteger)key {
    if (!_bindings) _bindings = [NSMutableDictionary new];
    _bindings[@(key)] = operation;
}
- (void)bindBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset index:(NSUInteger)i stage:(unsigned)stage {
    NSUInteger limit = stage == 0 ? _descriptor.maxVertexBufferBindCount :
                       stage == 1 ? _descriptor.maxFragmentBufferBindCount : _descriptor.maxKernelBufferBindCount;
    if (_descriptor.inheritBuffers || i >= limit || i >= 31 || ![(id)buffer isKindOfClass:IPAMetalBuffer.class] ||
        buffer.device != self.device || offset > buffer.length)
        unsupported("MTLIndirectCommand buffer binding");
    [self bind:^(id encoder) {
        if (stage == 0) [(id<MTLRenderCommandEncoder>)encoder setVertexBuffer:buffer offset:offset atIndex:i];
        else if (stage == 1) [(id<MTLRenderCommandEncoder>)encoder setFragmentBuffer:buffer offset:offset atIndex:i];
        else [(id<MTLComputeCommandEncoder>)encoder setBuffer:buffer offset:offset atIndex:i];
    } key:32 * stage + i];
}
- (void)bindPipeline:(id)pipeline type:(Class)type {
    if (_descriptor.inheritPipelineState || ![pipeline isKindOfClass:type] || [pipeline device] != self.device ||
        ![pipeline supportIndirectCommandBuffers]) unsupported("MTLIndirectCommand pipeline");
    _pipeline = pipeline;
}
- (void)record:(MTLIndirectCommandType)type operation:(IPAIndirectOperation)operation {
    if (!(_descriptor.commandTypes & type) || _operation) unsupported("MTLIndirectCommand type or missing reset");
    _operation = [operation copy];
}
- (void)encodeInto:(id)encoder inheritedPipeline:(id)pipeline {
    if (!_operation) return;
    if (!_descriptor.inheritPipelineState) pipeline = _pipeline;
    if (![pipeline supportIndirectCommandBuffers]) unsupported("MTLIndirectCommand missing or incompatible pipeline");
    if ([pipeline isKindOfClass:IPAMetalPipeline.class])
        [(id<MTLRenderCommandEncoder>)encoder setRenderPipelineState:pipeline];
    else [(id<MTLComputeCommandEncoder>)encoder setComputePipelineState:pipeline];
    for (IPAIndirectOperation bind in _bindings.allValues) bind(encoder);
    _operation(encoder);
}
@end

@interface IPAIndirectRender : IPAIndirectCommand
@end
@implementation IPAIndirectRender
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state { [self bindPipeline:state type:IPAMetalPipeline.class]; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:0]; }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:1]; }
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n
         instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
    [self record:MTLIndirectCommandTypeDraw operation:^(id e) {
        [(id<MTLRenderCommandEncoder>)e drawPrimitives:p vertexStart:s vertexCount:n instanceCount:i baseInstance:b];
    }];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t
                 indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i
                  baseVertex:(NSInteger)v baseInstance:(NSUInteger)b {
    [self record:MTLIndirectCommandTypeDrawIndexed operation:^(id e) {
        [(id<MTLRenderCommandEncoder>)e drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:ib
            indexBufferOffset:o instanceCount:i baseVertex:v baseInstance:b];
    }];
}
@end

@interface IPAIndirectCompute : IPAIndirectCommand
@end
@implementation IPAIndirectCompute
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state { [self bindPipeline:state type:IPAMetalComputePipeline.class]; }
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:2]; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)i {
    if (i >= 31) unsupported("MTLIndirectComputeCommand threadgroup memory index");
    [self bind:^(id e) { [(id<MTLComputeCommandEncoder>)e setThreadgroupMemoryLength:length atIndex:i]; } key:96+i];
}
- (void)concurrentDispatchThreadgroups:(MTLSize)n threadsPerThreadgroup:(MTLSize)g {
    [self record:MTLIndirectCommandTypeConcurrentDispatch operation:^(id e) {
        [(id<MTLComputeCommandEncoder>)e dispatchThreadgroups:n threadsPerThreadgroup:g];
    }];
}
- (void)concurrentDispatchThreads:(MTLSize)n threadsPerThreadgroup:(MTLSize)g {
    [self record:MTLIndirectCommandTypeConcurrentDispatchThreads operation:^(id e) {
        [(id<MTLComputeCommandEncoder>)e dispatchThreads:n threadsPerThreadgroup:g];
    }];
}
// The direct dispatch path orders every UAV write before the next dispatch.
- (void)setBarrier {}
- (void)clearBarrier {}
@end

@interface IPAIndirectBuffer : IPAMetalResource
@property(nonatomic) NSUInteger size;
@property(nonatomic) MTLResourceOptions resourceOptions;
@property(nonatomic, strong) MTLIndirectCommandBufferDescriptor *descriptor;
- (void)validate:(NSRange)range device:(id<MTLDevice>)device compute:(BOOL)compute;
- (void)enumerate:(NSRange)range using:(void (^)(IPAIndirectCommand *))body;
@end
static const NSUInteger ipaComputeCommands = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
@implementation IPAIndirectBuffer {
    NSMutableDictionary<NSNumber *,IPAIndirectCommand *> *_slots;
    NSMutableIndexSet *_allocated;
}
- (MTLStorageMode)storageMode { return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (MTLHazardTrackingMode)hazardTrackingMode { return ipaHazardTracking(_resourceOptions, nil); }
- (void)checkRange:(NSRange)range {
    if (range.location > _size || range.length > _size - range.location) unsupported("MTLIndirectCommandBuffer range");
}
- (void)validate:(NSRange)range device:(id<MTLDevice>)device compute:(BOOL)compute {
    [self checkRange:range];
    if (device != self.device || compute != !!(_descriptor.commandTypes & ipaComputeCommands))
        unsupported("MTLIndirectCommandBuffer device or encoder type");
}
- (id)slot:(NSUInteger)i compute:(BOOL)compute {
    [self validate:NSMakeRange(i,1) device:self.device compute:compute];
    @synchronized (self) {
        if (!_slots) {
            _slots = [NSMutableDictionary new];
            _allocated = [NSMutableIndexSet new];
        }
        IPAIndirectCommand *slot = _slots[@(i)];
        if (!slot) {
            slot = compute ? (IPAIndirectCommand *)[IPAIndirectCompute new] : [IPAIndirectRender new];
            slot.device = self.device;
            slot.descriptor = _descriptor;
            _slots[@(i)] = slot;
            [_allocated addIndex:i];
        }
        return slot;
    }
}
- (id)indirectRenderCommandAtIndex:(NSUInteger)i { return [self slot:i compute:NO]; }
- (id)indirectComputeCommandAtIndex:(NSUInteger)i { return [self slot:i compute:YES]; }
- (void)enumerate:(NSRange)range using:(void (^)(IPAIndirectCommand *))body {
    [self checkRange:range];
    // Concurrent encoders may populate disjoint slots. Never hold the table
    // lock across translation, driver calls or resource release.
    for (NSUInteger i = range.location; i < NSMaxRange(range); ++i) {
        IPAIndirectCommand *slot;
        @synchronized (self) {
            if (!_allocated) break;
            i = [_allocated indexGreaterThanOrEqualToIndex:i];
            if (i >= NSMaxRange(range)) break;
            slot = _slots[@(i)];
        }
        body(slot);
    }
}
- (void)resetWithRange:(NSRange)range {
    [self enumerate:range using:^(IPAIndirectCommand *slot) { [slot reset]; }];
}
@end

@interface IPAMetalCommandBuffer : IPAMetalObject
- (void)recordExecution:(IPAIndirectExecution)execution;
@property(nonatomic, strong) IPAMetalQueue *commandQueue;
@property(atomic) MTLCommandBufferStatus status;
@property(nonatomic) BOOL encoding;
@property(nonatomic, strong) NSMutableArray<NSString *> *encoderGroups;
@property(nonatomic) BOOL retainedReferences, hasQueueSlot;
@property(nonatomic) MTLCommandBufferErrorOption errorOptions;
@property(nonatomic, readonly) CFTimeInterval kernelStartTime, kernelEndTime, GPUStartTime, GPUEndTime;
- (void)record:(IPAMetalCommand)command first:(id)first second:(id)second;
- (NSUInteger)commandLength;
- (void)keepContentsOf:(IPAMetalTexture *)texture under:(IPAMetalTexture *)attachment pass:(uint32_t)pass at:(NSUInteger)start;
- (void)keepEncodingData:(id)data;
- (void)drawsInto:(IPAMetalTexture *)texture;
- (void)recordDraw:(const IPAMetalDraw *)draw;
- (IPAMetalBuffer *)storeBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
- (void)recordMarker:(enum IPAMetalCommandKind)kind label:(NSString *)label;
- (IPAMetalCommandBuffer *)newList;
- (void)appendList:(IPAMetalCommandBuffer *)list toPassAt:(NSUInteger)start;
- (void)executeCommittedBuffer;
@end

@interface IPAMetalFence : IPAMetalObject
@end
@implementation IPAMetalFence
@end

@interface IPAMetalEncoder : IPAMetalObject
@property(nonatomic, strong) IPAMetalCommandBuffer *owner;
@end
@implementation IPAMetalEncoder
// MTLCommandEncoder.h specifies nested debug groups and in-stream signposts.
- (void)pushDebugGroup:(NSString *)label {
    if (!_owner || !label) unsupported("MTLCommandEncoder pushDebugGroup state or label");
    [_owner recordMarker:IPAMetalBeginGroup label:label];
    if (!_owner.encoderGroups) _owner.encoderGroups = [NSMutableArray new];
    [_owner.encoderGroups addObject:[label copy]];
}
- (void)popDebugGroup {
    if (!_owner.encoderGroups.count) unsupported("MTLCommandEncoder popDebugGroup empty stack");
    [_owner recordMarker:IPAMetalEndGroup label:nil];
    [_owner.encoderGroups removeLastObject];
}
- (void)insertDebugSignpost:(NSString *)label {
    if (!_owner || !label) unsupported("MTLCommandEncoder insertDebugSignpost state or label");
    [_owner recordMarker:IPAMetalSignpost label:label];
}
- (void)endEncoding {
    if (!_owner || !_owner.encoding) unsupported("MTLRenderCommandEncoder endEncoding without active encoder");
    while (_owner.encoderGroups.count) [self popDebugGroup];
    _owner.encoding = NO;
    _owner = nil;
}
// MTLFence.h: a fence orders passes of one command queue. The host runs a
// queue's command buffers in enqueue order and records every command behind
// the ones before it (as for memoryBarrier), so the passes a fence would
// order already run in that order; updating and waiting add nothing.
- (void)checkFence:(id<MTLFence>)fence {
    if (!_owner || ![(id)fence isKindOfClass:IPAMetalFence.class] || fence.device != self.device)
        unsupported("MTLFence of another device or outside an active encoder");
}
- (void)updateFence:(id<MTLFence>)fence { [self checkFence:fence]; }
- (void)waitForFence:(id<MTLFence>)fence { [self checkFence:fence]; }
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages { [self checkFence:fence]; }
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages { [self checkFence:fence]; }
@end

@interface IPAMetalRenderEncoder : IPAMetalEncoder
@property(nonatomic, strong) IPAMetalBuffer *visibilityBuffer;
- (void)configureStore:(MTLRenderPassAttachmentDescriptor *)attachment at:(NSUInteger)index;
- (void)attachColor:(IPAMetalTexture *)texture of:(IPAMetalTexture *)whole at:(NSUInteger)index;
- (NSUInteger)start;
- (void)flipPointCoordinates:(BOOL)flip;
- (void)invertY;
- (void)attachDepth:(IPAMetalTexture *)texture;
- (void)splitDepth:(IPAMetalTexture *)depth into:(IPAMetalTexture *)stencil;
- (IPAMetalRenderEncoder *)encoderRecordingInto:(IPAMetalCommandBuffer *)list;
@end
@implementation IPAMetalRenderEncoder {
    // A Depth32Float attachment drawn through a separate Stencil8 one (below).
    IPAMetalTexture *_splitDepth, *_splitStencil;
    IPAMetalDraw _draw;
    NSData *_viewports, *_scissors; // nil for the single value in _draw
    // Bound objects: per stage 31 buffers, 128 textures and 16 samplers (180
    // slots apart), then attachments from 400 and the depth state at 409.
    __strong id _objects[410];
    IPAMetalPipeline *_pipeline;
    BOOL _hasTarget;
    NSUInteger _defaultSamples;
    uint32_t _targetWidth, _targetHeight;
    MTLStoreAction _stores[10];
    IPAMetalTexture *_resolveTextures[10];
    uint32_t _resolveLevels[10], _resolveSlices[10], _depthFilter, _stencilFilter;
    BOOL _counting;
    // Where the pass begins in the owner's commands, and the textures below
    // the colour attachments (attachColor:of:at:).
    NSUInteger _start, _attachedCount;
    __unsafe_unretained IPAMetalTexture *_attached[8];
    NSMutableSet *_keptTextures;
}
static IPAMetalTexture *textureBelow(IPAMetalTexture *texture) {
    for (IPAMetalTexture *under; (under = (id)texture.parentTexture); texture = under) {}
    return texture;
}
// MTLRenderCommandEncoder.h: the samples that pass until the next change of mode.
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    if (!self.owner || mode > MTLVisibilityResultModeCounting) unsupported("MTLRenderCommandEncoder visibility result mode");
    if (_counting) [self.owner record:(IPAMetalCommand){.kind=IPAMetalEndVisibility} first:self.device second:nil];
    _counting = mode != MTLVisibilityResultModeDisabled;
    if (!_counting) return;
    IPAMetalBuffer *buffer = _visibilityBuffer;
    if (!buffer || offset % 8 || offset > buffer.length || buffer.length - offset < 8)
        unsupported("MTLRenderCommandEncoder visibility result buffer or offset");
    [self.owner record:(IPAMetalCommand){.kind=IPAMetalBeginVisibility,.visibility={buffer.handle,offset,mode == MTLVisibilityResultModeCounting}}
                 first:buffer second:nil];
}
- (void)configureStore:(MTLRenderPassAttachmentDescriptor *)attachment at:(NSUInteger)i {
    if (attachment.storeActionOptions != MTLStoreActionOptionNone)
        unsupported("MTLRenderPassAttachmentDescriptor custom sample positions");
    if (attachment.storeAction > MTLStoreActionUnknown)
        unsupported("MTLRenderPassAttachmentDescriptor custom depth store");
    _stores[i] = attachment.storeAction;
    if (attachment.resolveTexture) {
        if (![(id)attachment.resolveTexture isKindOfClass:IPAMetalTexture.class] ||
            attachment.resolveTexture.device != attachment.texture.device || attachment.resolveDepthPlane ||
            attachment.resolveLevel > UINT32_MAX || attachment.resolveSlice > UINT32_MAX)
            unsupported("MTLRenderPassAttachmentDescriptor resolve target or coordinates");
        _resolveTextures[i] = (id)attachment.resolveTexture;
        _resolveLevels[i] = (uint32_t)attachment.resolveLevel;
        _resolveSlices[i] = (uint32_t)attachment.resolveSlice;
        if (i == 8) _depthFilter = (uint32_t)((MTLRenderPassDepthAttachmentDescriptor *)attachment).depthResolveFilter;
        if (i == 9) _stencilFilter = (uint32_t)((MTLRenderPassStencilAttachmentDescriptor *)attachment).stencilResolveFilter;
    }
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)i {
    if (!self.owner || i >= 8 || action > MTLStoreActionStoreAndMultisampleResolve)
        unsupported("MTLRenderCommandEncoder color store action or attachment index");
    _stores[i] = action;
}
- (void)setDepthStoreAction:(MTLStoreAction)action {
    if (!self.owner || action > MTLStoreActionStoreAndMultisampleResolve)
        unsupported("MTLRenderCommandEncoder depth store action");
    _stores[8] = action;
}
- (void)setStencilStoreAction:(MTLStoreAction)action {
    if (!self.owner || action > MTLStoreActionStoreAndMultisampleResolve)
        unsupported("MTLRenderCommandEncoder stencil store action");
    _stores[9] = action;
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)i {
    if (!self.owner || i >= 8 || options != MTLStoreActionOptionNone)
        unsupported("MTLRenderCommandEncoder color store options or index");
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options {
    if (!self.owner || options != MTLStoreActionOptionNone) unsupported("MTLRenderCommandEncoder depth store options");
}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options {
    if (!self.owner || options != MTLStoreActionOptionNone) unsupported("MTLRenderCommandEncoder stencil store options");
}
- (void)endEncoding {
    if (_counting) [self setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    // MTLRenderCommandEncoder.h requires Unknown to be finalized before
    // endEncoding. DontCare leaves the resource contents unspecified.
    for (NSUInteger i = 0; i < 10; ++i) {
        if (_stores[i] == MTLStoreActionUnknown) unsupported("MTLRenderCommandEncoder unresolved store action");
        if (_stores[i] != MTLStoreActionMultisampleResolve && _stores[i] != MTLStoreActionStoreAndMultisampleResolve) continue;
        // The depth and stencil attachments are one texture (attachDepth:), or
        // the depth was drawn into the one of the stencil (splitDepth:into:).
        IPAMetalTexture *source = i < 8 ? _objects[400+i] : _objects[408], *target = _resolveTextures[i];
        if (!source || !target) unsupported("MTLRenderCommandEncoder missing multisample resolve attachment");
        IPAMetalCommand cmd = {.kind=IPAMetalResolveColor,
            .resolve={source.handle,target.handle,_resolveLevels[i],_resolveSlices[i]}};
        if (i >= 8) {
            if (source.sampleCount < 2 || target.sampleCount != 1 || _depthFilter > MTLMultisampleDepthResolveFilterMax ||
                _stencilFilter > MTLMultisampleStencilResolveFilterDepthResolvedSample)
                unsupported("MTLRenderCommandEncoder multisample depth or stencil resolve textures or filter");
            cmd = (IPAMetalCommand){.kind=IPAMetalResolveDepth,.image_copy={.source=source.handle,.destination=target.handle,
                .destination_level=_resolveLevels[i],.destination_slice=_resolveSlices[i],.from={_depthFilter,_stencilFilter,i == 9}}};
        }
        [self.owner record:cmd first:source second:target];
        [self.owner drawsInto:target];
    }
    if (_splitDepth && _splitDepth.sampleCount != 1 && (_stores[8] == MTLStoreActionStore || _stores[8] == MTLStoreActionStoreAndMultisampleResolve))
        unsupported("MTLRenderCommandEncoder stores the depth of a multisample pass with a separate Stencil8 texture");
    if (_splitDepth && _stores[8] == MTLStoreActionStore)
        [self.owner record:(IPAMetalCommand){.kind=IPAMetalCopyDepthPlane,.image_copy={_splitStencil.handle,_splitDepth.handle}}
                     first:_splitStencil second:_splitDepth];
    [super endEncoding];
}
// SPI hints of 21D61 that AppleMetalGLRenderer sends from
// GLDContextRec::clearBuffers when a clear covers the whole framebuffer. It
// then draws its clear quad, which writes the clear depth and stencil
// itself, so the attachments hold the same values without the hint.
- (void)setDepthCleared {
    if (!self.owner) unsupported("MTLRenderCommandEncoder setDepthCleared after endEncoding");
}
- (void)setStencilCleared {
    if (!self.owner) unsupported("MTLRenderCommandEncoder setStencilCleared after endEncoding");
}
- (void)splitDepth:(IPAMetalTexture *)depth into:(IPAMetalTexture *)stencil {
    _splitDepth = depth;
    _splitStencil = stencil;
}
// The host orders a draw that writes buffers or textures before the next one
// (d3d12_draw.cpp, the UAV barrier after it), so a barrier adds nothing.
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {}
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {}
// One encoder of a parallel pass: the attachments and the state the pass
// starts with. It has no store actions, those are the pass's.
- (IPAMetalRenderEncoder *)encoderRecordingInto:(IPAMetalCommandBuffer *)list {
    IPAMetalRenderEncoder *encoder = [IPAMetalRenderEncoder new];
    encoder.device = self.device;
    encoder.owner = list;
    encoder.visibilityBuffer = _visibilityBuffer;
    encoder->_draw = _draw;
    encoder->_viewports = _viewports;
    encoder->_scissors = _scissors;
    for (NSUInteger i = 400; i < 409; ++i) encoder->_objects[i] = _objects[i];
    encoder->_hasTarget = _hasTarget;
    encoder->_defaultSamples = _defaultSamples;
    encoder->_targetWidth = _targetWidth;
    encoder->_targetHeight = _targetHeight;
    encoder->_attachedCount = _attachedCount;
    memcpy(encoder->_attached, _attached, sizeof _attached);
    return encoder;
}
- (instancetype)init {
    if ((self = [super init])) {
        static _Atomic uint32_t passes;
        _draw.viewport[5] = 1;
        _draw.factor_scale = 1;
        while (!(_draw.pass = atomic_fetch_add(&passes, 1) + 1)) {}
    }
    return self;
}
- (void)bindObject:(id)object at:(NSUInteger)slot {
    if (_objects[slot] == object) return;
    _objects[slot] = object;
    if (object) [self.owner keepEncodingData:object];
}
- (void)setTargetSize:(IPAMetalTexture *)texture {
    // Keep the common extent of the selected mip levels, not the size
    // of the first attachment or of its parent texture.
    _targetWidth = _hasTarget ? MIN(_targetWidth, texture.width) : (uint32_t)texture.width;
    _targetHeight = _hasTarget ? MIN(_targetHeight, texture.height) : (uint32_t)texture.height;
    _hasTarget = YES;
}
- (void)configureExtent:(MTLRenderPassDescriptor *)pass {
    // Metal.framework MTLRenderPass.h: nonzero dimensions constrain the
    // render target. With no attachments the descriptor supplies both
    // dimensions and the raster sample count. D3D12 can execute such draws
    // with zero RTVs, including vertex and fragment UAV writes.
    const NSUInteger w = pass.renderTargetWidth, h = pass.renderTargetHeight;
    const BOOL attached = _hasTarget;
    if (!attached) {
        if (!w || !h) return; // an empty encoder can still be ended without a draw
        if (w > 16384 || h > 16384) unsupported("MTLRenderPassDescriptor dimensions exceed device limit");
        _defaultSamples = pass.defaultRasterSampleCount;
        if (_defaultSamples != 1 && _defaultSamples != 2 && _defaultSamples != 4)
            unsupported("MTLRenderPassDescriptor defaultRasterSampleCount");
        _hasTarget = YES;
    }
    // An attachment has no pixels outside its own size.
    if (w && (!attached || w < _targetWidth)) _targetWidth = (uint32_t)w;
    if (h && (!attached || h < _targetHeight)) _targetHeight = (uint32_t)h;
    _draw.viewport[2] = _draw.scissor[2] = _targetWidth;
    _draw.viewport[3] = _draw.scissor[3] = _targetHeight;
}
- (void)flipPointCoordinates:(BOOL)flip { _draw.point_coord_flip = flip; }
// Attachments stored upside down: row r of the pass is row H - 1 - r. The
// same memory results from flipping the viewport and the scissor in y.
- (void)invertY {
    const uint32_t height = _draw.scissor[3];
    if (!_hasTarget || !height) unsupported("MTLRenderPassDescriptor yInvert without a target size");
    _draw.y_invert = height;
    _draw.viewport[1] = height - _draw.viewport[1];
    _draw.viewport[3] = -_draw.viewport[3];
}
- (NSUInteger)start { return _start; }
// `texture` is the level and slice of `whole` (attachmentAtLevel:), and does
// not know it.
- (void)attachColor:(IPAMetalTexture *)texture of:(IPAMetalTexture *)whole at:(NSUInteger)index {
    if (!_attachedCount) _start = [self.owner commandLength];
    _attached[_attachedCount++] = textureBelow(whole);
    [self.owner drawsInto:whole];
    _draw.color[index] = texture.handle;
    [self bindObject:texture at:400+index];
    [self setTargetSize:texture];
}
- (void)attachDepth:(IPAMetalTexture *)texture {
    _draw.depth_texture = texture.handle;
    [self bindObject:texture at:408];
    [self setTargetSize:texture];
}
// Resources reached through argument buffers. The host finds them, and their
// states, from the handles in the buffer when it encodes the draw.
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    if (resource) [self.owner keepEncodingData:resource];
}
- (void)useResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; ++i) [self useResource:resources[i] usage:usage];
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    [self useResource:resource usage:usage];
}
- (void)useResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    [self useResources:resources count:count usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap { if (heap) [self.owner keepEncodingData:heap]; }
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages { [self useHeap:heap]; }
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages {
    [self useHeaps:heaps count:count];
}
- (void)setRenderPipelineState:(IPAMetalPipeline *)pipeline {
    if (![pipeline isKindOfClass:IPAMetalPipeline.class] || pipeline.device != self.device)
        unsupported("MTLRenderCommandEncoder setRenderPipelineState object");
    if (_pipeline == pipeline) return;
    _pipeline = pipeline;
    [self.owner keepEncodingData:pipeline];
    _draw.pipeline = pipeline.handle;
}
- (void)bindBuffer:(IPAMetalBuffer *)buffer offset:(NSUInteger)offset index:(NSUInteger)i stage:(unsigned)s {
    if (!self.owner || i >= 31 || (buffer && (![buffer isKindOfClass:IPAMetalBuffer.class] ||
        buffer.device != self.device))) unsupported("MTLRenderCommandEncoder buffer binding");
    [self bindObject:buffer at:s*180 + i];
    _draw.stages[s].buffers[i] = (IPAMetalBufferBinding){buffer.handle,offset};
}
- (void)setVertexBuffer:(IPAMetalBuffer *)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:0]; }
- (void)setFragmentBuffer:(IPAMetalBuffer *)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:1]; }
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:_objects[i] offset:o index:i stage:0]; }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:_objects[180+i] offset:o index:i stage:1]; }
- (void)bindBytes:(const void *)bytes length:(NSUInteger)n index:(NSUInteger)i stage:(unsigned)s {
    // No bytes at all bind some place without any (AGXMetalG16P_B0 0x221ae55d4).
    static const uint32_t none[4];
    if (!n) bytes = none, n = sizeof none;
    if (!bytes) unsupported("MTLRenderCommandEncoder setBytes address");
    NSUInteger offset = 0;
    IPAMetalBuffer *b = [self.owner storeBytes:bytes length:n offset:&offset];
    if (!b) {
        b = (id)[self.device newBufferWithBytes:bytes length:n options:MTLResourceStorageModeShared];
        if (!b) unsupported("MTLRenderCommandEncoder setBytes allocation");
        [self.owner keepEncodingData:b];
    }
    [self bindBuffer:b offset:offset index:i stage:s];
}
- (void)setVertexBytes:(const void *)b length:(NSUInteger)n atIndex:(NSUInteger)i { [self bindBytes:b length:n index:i stage:0]; }
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)n atIndex:(NSUInteger)i { [self bindBytes:b length:n index:i stage:1]; }
- (void)bindTexture:(IPAMetalTexture *)t index:(NSUInteger)i stage:(unsigned)s {
    if (!self.owner || i >= 128 || (t && (![t isKindOfClass:IPAMetalTexture.class] || t.device != self.device)))
        unsupported("MTLRenderCommandEncoder texture binding");
    [self bindObject:t at:s*180 + 31 + i];
    _draw.stages[s].textures[i] = t.handle;
    if (!t || !_attachedCount) return;
    IPAMetalTexture *below = textureBelow(t);
    for (NSUInteger k = 0, slot = 0; k < _attachedCount; ++k, ++slot) {
        while (!_objects[400+slot]) ++slot;
        if (_attached[k] != below || [_keptTextures containsObject:t]) continue;
        if (!_keptTextures) _keptTextures = [NSMutableSet new];
        [_keptTextures addObject:t];
        [self.owner keepContentsOf:t under:_objects[400+slot] pass:_draw.pass at:_start];
    }
}
- (void)setVertexTexture:(IPAMetalTexture *)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:0]; }
- (void)setFragmentTexture:(IPAMetalTexture *)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:1]; }
- (void)bindSampler:(IPAMetalSampler *)v index:(NSUInteger)i stage:(unsigned)s {
    if (!self.owner || i >= 16 || (v && (![v isKindOfClass:IPAMetalSampler.class] || v.device != self.device)))
        unsupported("MTLRenderCommandEncoder sampler binding");
    // Kernels are translated for the coordinates of their samplers
    // (IPAMetalTranslation.pixel_samplers); render pipelines are not.
    if (v.descriptor.pixel_coordinates) unsupported("MTLRenderCommandEncoder sampler with unnormalized coordinates");
    [self bindObject:v at:s*180 + 159 + i];
    _draw.stages[s].samplers[i] = v.handle;
}
- (void)setVertexSamplerState:(IPAMetalSampler *)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:0]; }
- (void)setFragmentSamplerState:(IPAMetalSampler *)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:1]; }
// SPI (21D61 MTLIOAccelRenderCommandEncoder 0x187b35581): QuartzCore binds the
// contents of a layer with both at once.
- (void)setFragmentTexture:(IPAMetalTexture *)t atTextureIndex:(NSUInteger)i samplerState:(IPAMetalSampler *)s atSamplerIndex:(NSUInteger)j {
    [self bindTexture:t index:i stage:1];
    [self bindSampler:s index:j stage:1];
}
// MTLRenderCommandEncoder.h uses array[0] for range.location. Nil entries
// clear previous bindings; a range update preserves slots outside the range.
static void bindingRange(NSRange range, NSUInteger limit, const void *array) {
    if (range.location > limit || range.length > limit - range.location || (range.length && !array))
        unsupported("Metal command encoder binding array or range");
}
- (void)bindBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets range:(NSRange)range stage:(unsigned)stage {
    bindingRange(range, 31, buffers);
    if (range.length && !offsets) unsupported("MTLRenderCommandEncoder missing buffer offsets");
    for (NSUInteger i=0; i<range.length; ++i) [self bindBuffer:buffers[i] offset:offsets[i] index:range.location+i stage:stage];
}
- (void)setVertexBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    [self bindBuffers:buffers offsets:offsets range:range stage:0];
}
- (void)setFragmentBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    [self bindBuffers:buffers offsets:offsets range:range stage:1];
}
- (void)bindTextures:(const id __unsafe_unretained *)textures range:(NSRange)range stage:(unsigned)stage {
    bindingRange(range, 128, textures);
    for (NSUInteger i=0; i<range.length; ++i) [self bindTexture:textures[i] index:range.location+i stage:stage];
}
- (void)setVertexTextures:(const id __unsafe_unretained *)textures withRange:(NSRange)range {
    [self bindTextures:textures range:range stage:0];
}
- (void)setFragmentTextures:(const id __unsafe_unretained *)textures withRange:(NSRange)range {
    [self bindTextures:textures range:range stage:1];
}
- (void)bindSampler:(IPAMetalSampler *)sampler minLOD:(float)minimum maxLOD:(float)maximum index:(NSUInteger)i stage:(unsigned)stage {
    if (sampler && (![sampler isKindOfClass:IPAMetalSampler.class] || sampler.device != self.device))
        unsupported("MTLRenderCommandEncoder sampler LOD override object");
    IPAMetalSampler *view = [sampler withMinimumLOD:minimum maximum:maximum];
    if (view && view != sampler) [self.owner keepEncodingData:view];
    [self bindSampler:view index:i stage:stage];
}
- (void)setVertexSamplerState:(IPAMetalSampler *)sampler lodMinClamp:(float)minimum lodMaxClamp:(float)maximum atIndex:(NSUInteger)i {
    [self bindSampler:sampler minLOD:minimum maxLOD:maximum index:i stage:0];
}
- (void)setFragmentSamplerState:(IPAMetalSampler *)sampler lodMinClamp:(float)minimum lodMaxClamp:(float)maximum atIndex:(NSUInteger)i {
    [self bindSampler:sampler minLOD:minimum maxLOD:maximum index:i stage:1];
}
- (void)bindSamplers:(const id __unsafe_unretained *)samplers minimum:(const float *)minimum maximum:(const float *)maximum
               range:(NSRange)range stage:(unsigned)stage {
    bindingRange(range, 16, samplers);
    if (!!minimum != !!maximum) unsupported("MTLRenderCommandEncoder missing LOD clamp array");
    for (NSUInteger i=0; i<range.length; ++i) {
        if (minimum) [self bindSampler:samplers[i] minLOD:minimum[i] maxLOD:maximum[i] index:range.location+i stage:stage];
        else [self bindSampler:samplers[i] index:range.location+i stage:stage];
    }
}
- (void)setVertexSamplerStates:(const id __unsafe_unretained *)s withRange:(NSRange)r {
    [self bindSamplers:s minimum:NULL maximum:NULL range:r stage:0];
}
- (void)setFragmentSamplerStates:(const id __unsafe_unretained *)s withRange:(NSRange)r {
    [self bindSamplers:s minimum:NULL maximum:NULL range:r stage:1];
}
- (void)setVertexSamplerStates:(const id __unsafe_unretained *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r {
    if (r.length && (!lo || !hi)) unsupported("MTLRenderCommandEncoder missing vertex sampler LOD clamps");
    [self bindSamplers:s minimum:lo maximum:hi range:r stage:0];
}
- (void)setFragmentSamplerStates:(const id __unsafe_unretained *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r {
    if (r.length && (!lo || !hi)) unsupported("MTLRenderCommandEncoder missing fragment sampler LOD clamps");
    [self bindSamplers:s minimum:lo maximum:hi range:r stage:1];
}
- (void)setViewport:(MTLViewport)v {
    _viewports = nil;
    _draw.raster_array = 0;
    double values[] = {v.originX,v.originY,v.width,v.height,v.znear,v.zfar};
    if (_draw.y_invert) values[1] = _draw.y_invert - v.originY, values[3] = -v.height;
    memcpy(_draw.viewport, values, sizeof(values));
}
// One amplification is every draw without the feature, which the device says
// it lacks (supportsVertexAmplificationCount:).
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)mappings {
    if (count != 1 || (mappings && (mappings->viewportArrayIndexOffset || mappings->renderTargetArrayIndexOffset)))
        unsupported("MTLRenderCommandEncoder setVertexAmplificationCount");
}
// Use the scalar setters for each entry, including clipping and yInvert.
// Keep slot zero in the draw for diagnostics and scalar state changes.
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (!viewports || !count || count > IPAMetalMaxViewports) unsupported("MTLRenderCommandEncoder viewport count");
    double values[IPAMetalMaxViewports][6];
    for (NSUInteger i = count; i--;) {
        [self setViewport:viewports[i]];
        memcpy(values[i], _draw.viewport, sizeof values[i]);
    }
    if (count > 1) _viewports = [NSData dataWithBytes:values length:count * sizeof values[0]];
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (!rects || !count || count > IPAMetalMaxViewports) unsupported("MTLRenderCommandEncoder scissor count");
    uint32_t values[IPAMetalMaxViewports][4];
    for (NSUInteger i = count; i--;) {
        [self setScissorRect:rects[i]];
        memcpy(values[i], _draw.scissor, sizeof values[i]);
    }
    if (count > 1) _scissors = [NSData dataWithBytes:values length:count * sizeof values[0]];
}
- (void)setScissorRect:(MTLScissorRect)r {
    _scissors = nil;
    _draw.raster_array = 0;
    // AGXMetalG16P_B0 (0x221adf7e0, ClipRectContext 0x2219e2e80) checks nothing: it keeps the corners as 32-bit
    // numbers, and a part outside the render target has no pixels.
    const uint32_t width = _hasTarget ? _targetWidth : INT32_MAX, height = _hasTarget ? _targetHeight : INT32_MAX;
    const uint32_t left = MIN((uint32_t)r.x, width), top = MIN((uint32_t)r.y, height);
    const uint32_t right = MIN((uint32_t)(r.x + r.width), width), bottom = MIN((uint32_t)(r.y + r.height), height);
    _draw.scissor[0] = left;
    _draw.scissor[1] = _draw.y_invert ? _draw.y_invert - MIN(MAX(bottom, top), _draw.y_invert) : top;
    _draw.scissor[2] = right > left ? right - left : 0;
    _draw.scissor[3] = bottom > top ? bottom - top : 0;
}
- (void)setDepthStencilState:(IPAMetalDepthStencil *)state {
    if (state && (![state isKindOfClass:IPAMetalDepthStencil.class] || state.device != self.device))
        unsupported("MTLRenderCommandEncoder depth stencil state");
    [self bindObject:state at:409];
    _draw.depth_state = state.handle;
}
- (void)setStencilReferenceValue:(uint32_t)value { _draw.stencil_ref = _draw.stencil_back = value; }
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back {
    _draw.stencil_ref = front;
    _draw.stencil_back = back;
}
- (void)setCullMode:(MTLCullMode)mode { _draw.cull = (uint32_t)mode; }
- (void)setFrontFacingWinding:(MTLWinding)winding { _draw.winding = (uint32_t)winding; }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp {
    _draw.depth_bias = bias;
    _draw.slope_scale = slope;
    _draw.bias_clamp = clamp;
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { _draw.fill_mode = (uint32_t)mode; }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { _draw.clip_mode = (uint32_t)mode; }
// SPI: AppleMetalGLRenderer sets 1 (GL's last-vertex convention) on each
// encoder (0x21f17ea18). The host checks it against flat fragment inputs.
- (void)setProvokingVertexMode:(NSUInteger)mode { _draw.provoking_vertex = (uint32_t)mode; }
// SPI: AppleMetalGLRenderer turns the viewport transform off for its own clear
// and blit draws (0x21f18faf4, 0x21f18fde4) and per framebuffer (0x21f17dc4c).
// Enabled is Metal's fixed function; positions in window space are not.
// SPI (GL_PRIMITIVE_RESTART_FIXED_INDEX). Metal restarts indexed strips at
// the all-ones index; disabled, that index is a vertex like any other.
- (void)setPrimitiveRestartEnabled:(BOOL)enabled { _draw.no_restart = !enabled; }
// SPI. The reference of the pipeline alpha test; a pipeline with the test
// enabled stops at creation (checkPipelineSPI), so no draw reads it.
- (void)setAlphaTestReferenceValue:(float)value { (void)value; }
// SPI (glLineWidth). D3D12 rasterizes lines one pixel wide.
- (void)setLineWidth:(float)width {
    if (width != 1.0f) unsupported([NSString stringWithFormat:@"MTLRenderCommandEncoder setLineWidth:%g", width].UTF8String);
}
- (void)setViewportTransformEnabled:(BOOL)enabled {
    if (!enabled) unsupported("MTLRenderCommandEncoder setViewportTransformEnabled:NO");
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    float color[] = {r,g,b,a};
    memcpy(_draw.blend_color, color, sizeof(color));
}
// Snapshot once per change. A lone scissor (including the default) or
// viewport applies across the array. The host never sees the caller's memory.
- (void)snapshotRasterArray {
    if ((_viewports || _scissors) && !_draw.raster_array) {
        IPAMetalRasterArray a = {0};
        NSUInteger v = _viewports.length / sizeof a.viewport[0], s = _scissors.length / sizeof a.scissor[0];
        if (v && s && v != s) unsupported("MTLRenderCommandEncoder different viewport and scissor counts");
        a.count = (uint32_t)MAX(v, s);
        if (v) memcpy(a.viewport, _viewports.bytes, _viewports.length);
        if (s) memcpy(a.scissor, _scissors.bytes, _scissors.length);
        for (unsigned i = 0; i < a.count; i++) {
            if (!v) memcpy(a.viewport[i], _draw.viewport, sizeof _draw.viewport);
            if (!s) memcpy(a.scissor[i], _draw.scissor, sizeof _draw.scissor);
        }
        NSData *data = [NSData dataWithBytes:&a length:sizeof a];
        [self.owner keepEncodingData:data];
        _draw.raster_array = (uintptr_t)data.bytes;
    }
}
- (void)storeRasterDraw {
    [self snapshotRasterArray];
    [self.owner recordDraw:&_draw];
}
// Encoder state is fixed here. ICB contents are CPU-writable until
// commit. Replay each slot into a private encoder so neither the next slot
// nor a direct draw can observe pipeline or binding changes from this one.
- (void)executeCommandsInBuffer:(IPAIndirectBuffer *)buffer withRange:(NSRange)range {
    if (!self.owner || ![buffer isKindOfClass:IPAIndirectBuffer.class]) unsupported("render ICB object or encoder state");
    [buffer validate:range device:self.device compute:NO];
    IPAMetalRenderEncoder *state = [self encoderRecordingInto:nil];
    IPAMetalPipeline *pipeline = _pipeline;
    if (!buffer.descriptor.inheritBuffers)
        for (unsigned i = 0; i < 2; ++i) memset(state->_draw.stages[i].buffers, 0, sizeof state->_draw.stages[i].buffers);
    [self.owner recordExecution:^(IPAMetalCommandBuffer *owner) {
        [buffer enumerate:range using:^(IPAIndirectCommand *slot) {
            IPAMetalRenderEncoder *encoder = [state encoderRecordingInto:owner];
            [slot encodeInto:encoder inheritedPipeline:pipeline];
        }];
    }];
}
- (void)setTessellationFactorBuffer:(IPAMetalBuffer *)buffer offset:(NSUInteger)offset instanceStride:(NSUInteger)stride {
    if (!self.owner || stride > UINT32_MAX || (buffer && (![buffer isKindOfClass:IPAMetalBuffer.class] ||
        buffer.device != self.device || offset > buffer.length || offset % 4 || stride % 4)))
        unsupported("MTLRenderCommandEncoder tessellation factor buffer");
    if (buffer) [self.owner keepEncodingData:buffer];
    _draw.factors = (IPAMetalBufferBinding){buffer.handle,offset};
    _draw.factor_stride = (uint32_t)stride;
}
- (void)setTessellationFactorScale:(float)scale { _draw.factor_scale = scale; }
- (void)recordPatches:(NSUInteger)n first:(NSUInteger)first count:(NSUInteger)count
              patches:(IPAMetalBuffer *)patches offset:(NSUInteger)offset
             controls:(IPAMetalBuffer *)controls at:(NSUInteger)at instances:(NSUInteger)instances base:(NSUInteger)base
            arguments:(IPAMetalBuffer *)arguments indirectOffset:(NSUInteger)indirect {
    IPAMetalCommandBuffer *owner = self.owner;
    if (!owner || !_pipeline || !_hasTarget || !_draw.factors.handle ||
        (_defaultSamples && _pipeline.samples != _defaultSamples) || n > 32 || first > UINT32_MAX ||
        count > UINT32_MAX || instances > UINT32_MAX || base > UINT32_MAX)
        unsupported("MTLRenderCommandEncoder patch draw state");
    if (!_pipeline.vertexFunction.patchType)
        unsupported("MTLRenderCommandEncoder drawPatches requires a patch pipeline");
    if ((patches && (![patches isKindOfClass:IPAMetalBuffer.class] || patches.device != self.device ||
                      offset % 4 || offset > patches.length)) ||
        (controls && (![controls isKindOfClass:IPAMetalBuffer.class] || controls.device != self.device || at > controls.length)) ||
        (arguments && (![arguments isKindOfClass:IPAMetalBuffer.class] || arguments.device != self.device ||
                       indirect % 4 || indirect > arguments.length || sizeof(MTLDrawPatchIndirectArguments) > arguments.length - indirect)))
        unsupported("MTLRenderCommandEncoder patch index or argument buffer");
    if (patches) [owner keepEncodingData:patches];
    if (controls) [owner keepEncodingData:controls];
    if (arguments) [owner keepEncodingData:arguments];
    // Keep the encoder's factor state across pipeline changes. Patch indices
    // and the draw kind are local to this packet.
    [self snapshotRasterArray];
    IPAMetalDraw draw = _draw;
    draw.patch_draw = 1;
    draw.primitive = MTLPrimitiveTypeTriangle;
    draw.points = (uint32_t)n;
    draw.first = (uint32_t)first;
    draw.count = (uint32_t)count;
    draw.instances = (uint32_t)instances;
    draw.base_instance = (uint32_t)base;
    draw.base_vertex = draw.index_type = 0;
    draw.patch_indices = (IPAMetalBufferBinding){patches.handle,offset};
    draw.index_buffer = controls.handle;
    draw.index_offset = at;
    draw.indirect_buffer = arguments.handle;
    draw.indirect_offset = indirect;
    [owner recordDraw:&draw];
}
- (void)drawPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c
    patchIndexBuffer:(IPAMetalBuffer *)p patchIndexBufferOffset:(NSUInteger)o
    instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
    [self recordPatches:n first:s count:c patches:p offset:o controls:nil at:0 instances:i base:b arguments:nil indirectOffset:0];
}
- (void)drawIndexedPatches:(NSUInteger)n patchStart:(NSUInteger)s patchCount:(NSUInteger)c
    patchIndexBuffer:(IPAMetalBuffer *)p patchIndexBufferOffset:(NSUInteger)o
    controlPointIndexBuffer:(IPAMetalBuffer *)cp controlPointIndexBufferOffset:(NSUInteger)at
    instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
    if (!cp) unsupported("MTLRenderCommandEncoder missing control point indices");
    [self recordPatches:n first:s count:c patches:p offset:o controls:cp at:at instances:i base:b arguments:nil indirectOffset:0];
}
- (void)drawPatches:(NSUInteger)n patchIndexBuffer:(IPAMetalBuffer *)p patchIndexBufferOffset:(NSUInteger)o
    indirectBuffer:(IPAMetalBuffer *)args indirectBufferOffset:(NSUInteger)a {
    if (!args) unsupported("MTLRenderCommandEncoder missing patch arguments");
    [self recordPatches:n first:0 count:0 patches:p offset:o controls:nil at:0 instances:0 base:0 arguments:args indirectOffset:a];
}
- (void)drawIndexedPatches:(NSUInteger)n patchIndexBuffer:(IPAMetalBuffer *)p patchIndexBufferOffset:(NSUInteger)o
    controlPointIndexBuffer:(IPAMetalBuffer *)cp controlPointIndexBufferOffset:(NSUInteger)at
    indirectBuffer:(IPAMetalBuffer *)args indirectBufferOffset:(NSUInteger)a {
    if (!cp || !args) unsupported("MTLRenderCommandEncoder missing patch arguments or control point indices");
    [self recordPatches:n first:0 count:0 patches:p offset:o controls:cp at:at instances:0 base:0 arguments:args indirectOffset:a];
}
// MTLPrimitiveType past the public ones: AppleMetalGLRenderer maps GL_LINE_LOOP
// to 5 and GL_TRIANGLE_FAN to 6 (21D61 0x21f196898, the table that
// gldRenderVertexArray indexes with the GL mode).
- (void)recordPrimitive:(MTLPrimitiveType)p first:(NSUInteger)first count:(NSUInteger)count instances:(NSUInteger)instances
          baseInstance:(NSUInteger)base index:(IPAMetalBuffer *)indices type:(MTLIndexType)type
                offset:(NSUInteger)offset baseVertex:(NSInteger)vertex {
    _draw.indirect_buffer = _draw.indirect_offset = 0;
    if (!self.owner) unsupported("MTLRenderCommandEncoder draw without command buffer");
    if (!_pipeline) unsupported("MTLRenderCommandEncoder draw without render pipeline");
    if (!_hasTarget) {
        fprintf(stderr, "[Metal] missing draw target viewport=%gx%g scissor=%ux%u count=%lu\n",
                _draw.viewport[2], _draw.viewport[3], _draw.scissor[2], _draw.scissor[3], (unsigned long)count);
        unsupported("MTLRenderCommandEncoder draw without target dimensions");
    }
    if (_defaultSamples && _pipeline.samples != _defaultSamples)
        unsupported("MTLRenderCommandEncoder pipeline and default raster sample counts differ");
    if (first > UINT32_MAX || count > UINT32_MAX || instances > UINT32_MAX || base > UINT32_MAX ||
        vertex < INT32_MIN || vertex > INT32_MAX || p > 6)
        unsupported([NSString stringWithFormat:@"MTLRenderCommandEncoder draw of primitive type %lu, first %lu, count %lu, instances %lu, base %lu, base vertex %ld",
            (unsigned long)p, (unsigned long)first, (unsigned long)count, (unsigned long)instances, (unsigned long)base, (long)vertex].UTF8String);
    if (indices && (![indices isKindOfClass:IPAMetalBuffer.class] || indices.device != self.device ||
        type > MTLIndexTypeUInt32)) unsupported("MTLRenderCommandEncoder invalid index buffer or type");
    // A count past the end of the buffer is drawn: AGXMetalG16P_B0 (0x221adb868) gives the GPU the size of the rest of
    // the buffer, which bounds what it reads. Indices from there are 0, like those of a D3D12 index buffer view.
    if (indices && offset > indices.length) unsupported("MTLRenderCommandEncoder index buffer offset");
    _draw.primitive = (uint32_t)p; _draw.first = (uint32_t)first; _draw.count = (uint32_t)count;
    _draw.instances = (uint32_t)instances; _draw.base_instance = (uint32_t)base;
    _draw.index_buffer = indices.handle; _draw.index_offset = offset;
    _draw.index_type = (uint32_t)type; _draw.base_vertex = (int32_t)vertex;
    IPAMetalCommandBuffer *owner = self.owner;
    if (indices) [owner keepEncodingData:indices];
    [self storeRasterDraw];
}
- (void)recordIndirect:(MTLPrimitiveType)p index:(IPAMetalBuffer *)indices type:(MTLIndexType)type offset:(NSUInteger)offset
             arguments:(IPAMetalBuffer *)arguments at:(NSUInteger)at {
    NSUInteger size = indices ? sizeof(MTLDrawIndexedPrimitivesIndirectArguments) : sizeof(MTLDrawPrimitivesIndirectArguments);
    if (_defaultSamples && _pipeline && _pipeline.samples != _defaultSamples)
        unsupported("MTLRenderCommandEncoder pipeline and default raster sample counts differ");
    if (!self.owner || !_pipeline || !_hasTarget || p > MTLPrimitiveTypeTriangleStrip || ![arguments isKindOfClass:IPAMetalBuffer.class] ||
        arguments.device != self.device || at % 4 || at > arguments.length || size > arguments.length - at ||
        (indices && (![indices isKindOfClass:IPAMetalBuffer.class] || indices.device != self.device || type > MTLIndexTypeUInt32 || offset > indices.length)))
        unsupported("MTLRenderCommandEncoder indirect draw state or range");
    _draw.primitive = (uint32_t)p;
    _draw.first = _draw.count = _draw.instances = _draw.base_instance = 0;
    _draw.base_vertex = 0;
    _draw.index_buffer = indices.handle; _draw.index_offset = offset; _draw.index_type = (uint32_t)type;
    _draw.indirect_buffer = arguments.handle; _draw.indirect_offset = at;
    IPAMetalCommandBuffer *owner = self.owner;
    [owner keepEncodingData:arguments];
    if (indices) [owner keepEncodingData:indices];
    [self storeRasterDraw];
}
- (void)drawPrimitives:(MTLPrimitiveType)p indirectBuffer:(IPAMetalBuffer *)arguments indirectBufferOffset:(NSUInteger)at {
    [self recordIndirect:p index:nil type:0 offset:0 arguments:arguments at:at];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexType:(MTLIndexType)t indexBuffer:(IPAMetalBuffer *)ib indexBufferOffset:(NSUInteger)o
               indirectBuffer:(IPAMetalBuffer *)arguments indirectBufferOffset:(NSUInteger)at {
    if (!ib) unsupported("MTLRenderCommandEncoder missing index buffer");
    [self recordIndirect:p index:ib type:t offset:o arguments:arguments at:at];
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n
         instanceCount:(NSUInteger)i baseInstance:(NSUInteger)b {
    [self recordPrimitive:p first:s count:n instances:i baseInstance:b index:nil type:0 offset:0 baseVertex:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n instanceCount:(NSUInteger)i {
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:i baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)p vertexStart:(NSUInteger)s vertexCount:(NSUInteger)n {
    [self drawPrimitives:p vertexStart:s vertexCount:n instanceCount:1 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t
                   indexBuffer:(IPAMetalBuffer *)ib indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i
                    baseVertex:(NSInteger)v baseInstance:(NSUInteger)b {
    if (!ib) unsupported("MTLRenderCommandEncoder missing index buffer");
    [self recordPrimitive:p first:0 count:n instances:i baseInstance:b index:ib type:t offset:o baseVertex:v];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t
                   indexBuffer:(IPAMetalBuffer *)ib indexBufferOffset:(NSUInteger)o instanceCount:(NSUInteger)i {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:ib indexBufferOffset:o instanceCount:i baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)p indexCount:(NSUInteger)n indexType:(MTLIndexType)t
                   indexBuffer:(IPAMetalBuffer *)ib indexBufferOffset:(NSUInteger)o {
    [self drawIndexedPrimitives:p indexCount:n indexType:t indexBuffer:ib indexBufferOffset:o instanceCount:1 baseVertex:0 baseInstance:0];
}
@end

@interface IPAMetalComputeEncoder : IPAMetalEncoder
@property(nonatomic) MTLDispatchType dispatchType;
@end
@implementation IPAMetalComputeEncoder {
    IPAMetalComputePipeline *_pipeline;
    IPAMetalDispatch _dispatch;
    NSMutableDictionary<NSNumber *,id> *_objects;
    uint32_t _threadgroupMemory[32];
    uint32_t _pixelSamplers; // IPAMetalTranslation.pixel_samplers
}
- (instancetype)init {
    if ((self = [super init])) _objects = [NSMutableDictionary new];
    return self;
}
@synthesize dispatchType = _dispatchType;
// MTLComputeCommandEncoder.h: the length is a multiple of 16 bytes, and the
// lengths with the kernel's static threadgroup memory stay within
// maxThreadgroupMemoryLength (32 KiB, also the D3D12 groupshared limit).
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)i {
    if (!self.owner || i >= 31 || length % 16 || length > 32 * 1024)
        unsupported("MTLComputeCommandEncoder threadgroup memory length or index");
    _threadgroupMemory[i] = (uint32_t)length;
}
// Every dispatch is recorded behind the ones before it.
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {}
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {}
// Resources reached through argument buffers. The host finds them, and their
// states, from the handles in the buffer when it encodes the dispatch.
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    if (resource) [self.owner keepEncodingData:resource];
}
- (void)useResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; ++i) [self useResource:resources[i] usage:usage];
}
- (void)useHeap:(id<MTLHeap>)heap { if (heap) [self.owner keepEncodingData:heap]; }
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}
- (void)setComputePipelineState:(IPAMetalComputePipeline *)state {
    if (!self.owner || ![state isKindOfClass:IPAMetalComputePipeline.class] || state.device != self.device)
        unsupported("MTLComputeCommandEncoder setComputePipelineState object");
    _pipeline = state;
}
- (void)setBuffer:(IPAMetalBuffer *)buffer offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (!self.owner || i >= 31 || (buffer && (![buffer isKindOfClass:IPAMetalBuffer.class] ||
        buffer.device != self.device))) unsupported("MTLComputeCommandEncoder buffer binding");
    _objects[@(i)] = buffer;
    _dispatch.bindings.buffers[i] = (IPAMetalBufferBinding){buffer.handle,o};
}
- (void)setBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    [self setBuffer:_objects[@(i)] offset:o atIndex:i];
}
- (void)setBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    // MTLComputeCommandEncoder.h pairs buffers[n] and offsets[n] with
    // range.location+n, using the same slot semantics as setBuffer:offset:atIndex:.
    bindingRange(range,31,buffers);
    if (range.length && !offsets) unsupported("MTLComputeCommandEncoder missing buffer offsets");
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location+i];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)n atIndex:(NSUInteger)i {
    static const uint32_t none[4]; // as for a render encoder
    if (!n) bytes = none, n = sizeof none;
    if (!bytes) unsupported("MTLComputeCommandEncoder setBytes address");
    NSUInteger offset = 0;
    IPAMetalBuffer *b = [self.owner storeBytes:bytes length:n offset:&offset];
    if (!b) {
        b = (id)[self.device newBufferWithBytes:bytes length:n options:MTLResourceStorageModeShared];
        if (!b) unsupported("MTLComputeCommandEncoder setBytes allocation");
        [self.owner keepEncodingData:b];
    }
    [self setBuffer:b offset:offset atIndex:i];
}
- (void)setTexture:(IPAMetalTexture *)texture atIndex:(NSUInteger)i {
    if (!self.owner || i >= 128 || (texture && (![texture isKindOfClass:IPAMetalTexture.class] ||
        texture.device != self.device))) unsupported("MTLComputeCommandEncoder texture binding");
    _objects[@(31+i)] = texture;
    if (texture.usage & MTLTextureUsageShaderWrite) [self.owner drawsInto:texture];
    _dispatch.bindings.textures[i] = texture.handle;
}
- (void)setSamplerState:(IPAMetalSampler *)sampler atIndex:(NSUInteger)i {
    if (!self.owner || i >= 16 || (sampler && (![sampler isKindOfClass:IPAMetalSampler.class] ||
        sampler.device != self.device))) unsupported("MTLComputeCommandEncoder sampler binding");
    _objects[@(159+i)] = sampler;
    _dispatch.bindings.samplers[i] = sampler.handle;
    _pixelSamplers = (_pixelSamplers & ~(1u << i)) | (sampler.descriptor.pixel_coordinates ? 1u << i : 0);
}
- (void)setTextures:(const id __unsafe_unretained *)textures withRange:(NSRange)range {
    bindingRange(range,128,textures);
    for (NSUInteger i = 0; i < range.length; ++i) [self setTexture:textures[i] atIndex:range.location+i];
}
- (void)setSamplerStates:(const id __unsafe_unretained *)samplers withRange:(NSRange)range {
    bindingRange(range,16,samplers);
    for (NSUInteger i = 0; i < range.length; ++i) [self setSamplerState:samplers[i] atIndex:range.location+i];
}
- (void)setSamplerState:(IPAMetalSampler *)sampler lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    if (sampler && (![sampler isKindOfClass:IPAMetalSampler.class] || sampler.device != self.device))
        unsupported("MTLComputeCommandEncoder sampler LOD override object");
    IPAMetalSampler *view = [sampler withMinimumLOD:lo maximum:hi];
    if (view && view != sampler) [self.owner keepEncodingData:view];
    [self setSamplerState:view atIndex:i];
}
- (void)setSamplerStates:(const id __unsafe_unretained *)samplers lodMinClamps:(const float *)lo
            lodMaxClamps:(const float *)hi withRange:(NSRange)range {
    bindingRange(range,16,samplers);
    if (range.length && (!lo || !hi)) unsupported("MTLComputeCommandEncoder missing sampler LOD clamps");
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setSamplerState:samplers[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:range.location+i];
}
- (void)executeCommandsInBuffer:(IPAIndirectBuffer *)buffer withRange:(NSRange)range {
    if (!self.owner || ![buffer isKindOfClass:IPAIndirectBuffer.class]) unsupported("compute ICB object or encoder state");
    [buffer validate:range device:self.device compute:YES];
    IPAMetalComputePipeline *pipeline = _pipeline;
    IPAMetalDispatch state = _dispatch;
    NSMutableDictionary *resources = [_objects mutableCopy];
    if (!buffer.descriptor.inheritBuffers) {
        memset(state.bindings.buffers, 0, sizeof state.bindings.buffers);
        for (unsigned i = 0; i < 31; ++i) [resources removeObjectForKey:@(i)];
    }
    uint32_t samplers = _pixelSamplers;
    [self.owner recordExecution:^(IPAMetalCommandBuffer *owner) {
        [buffer enumerate:range using:^(IPAIndirectCommand *slot) {
            IPAMetalComputeEncoder *encoder = [IPAMetalComputeEncoder new];
            encoder.device = owner.device;
            encoder.owner = owner;
            encoder->_dispatch = state;
            encoder->_objects = [resources mutableCopy];
            encoder->_pixelSamplers = samplers;
            [slot encodeInto:encoder inheritedPipeline:pipeline];
        }];
    }];
}
- (void)recordGrid:(MTLSize)grid group:(MTLSize)group countedInThreads:(BOOL)threads {
    if (!self.owner || !_pipeline || !group.width || !group.height || !group.depth ||
        group.depth > 64 || group.width > 1024 || group.height > 1024 ||
        group.width*group.height*group.depth > _pipeline.maxTotalThreadsPerThreadgroup)
        unsupported("MTLComputeCommandEncoder group shape or pipeline");
    NSUInteger n[] = {grid.width, grid.height, grid.depth};
    NSUInteger g[] = {group.width, group.height, group.depth};
    BOOL partial = NO;
    for (NSUInteger i = 0; i < 3; ++i) {
        if (!n[i]) return;
        if (n[i] > UINT32_MAX) unsupported("MTLComputeCommandEncoder grid size");
        NSUInteger groups = threads ? (n[i]+g[i]-1)/g[i] : n[i];
        if (groups > 65535) unsupported("D3D12 compute dispatch exceeds 65535 groups on an axis");
        _dispatch.groups[i] = (uint32_t)groups;
        _dispatch.grid[i] = (uint32_t)(threads ? n[i] : groups*g[i]);
        partial |= threads && n[i]%g[i] != 0;
    }
    _dispatch.indirect_buffer = _dispatch.indirect_offset = 0;
    [self recordDispatch:[_pipeline variantForGroup:group partial:partial memory:_threadgroupMemory samplers:_pixelSamplers]];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(IPAMetalBuffer *)arguments indirectBufferOffset:(NSUInteger)at threadsPerThreadgroup:(MTLSize)group {
    if (!self.owner || !_pipeline || !group.width || !group.height || !group.depth || group.depth > 64 || group.width > 1024 || group.height > 1024 ||
        group.width*group.height*group.depth > _pipeline.maxTotalThreadsPerThreadgroup || ![arguments isKindOfClass:IPAMetalBuffer.class] ||
        arguments.device != self.device || at % 4 || at > arguments.length || arguments.length - at < sizeof(MTLDispatchThreadgroupsIndirectArguments))
        unsupported("MTLComputeCommandEncoder indirect dispatch state or range");
    memset(_dispatch.groups, 0, sizeof(_dispatch.groups));
    _dispatch.grid[0] = (uint32_t)group.width; _dispatch.grid[1] = (uint32_t)group.height; _dispatch.grid[2] = (uint32_t)group.depth;
    _dispatch.indirect_buffer = arguments.handle;
    _dispatch.indirect_offset = at;
    [self.owner keepEncodingData:arguments];
    [self recordDispatch:[_pipeline variantForGroup:group partial:NO memory:_threadgroupMemory samplers:_pixelSamplers]];
}
- (void)recordDispatch:(IPAMetalFunction *)fn {
    _dispatch.function = fn.handle;
    NSData *packet = [NSData dataWithBytes:&_dispatch length:sizeof(_dispatch)];
    [self.owner keepEncodingData:packet];
    [self.owner record:(IPAMetalCommand){.kind=IPAMetalDispatchCall,.draw_address=(uintptr_t)packet.bytes}
                 first:fn second:_objects.allValues];
}
- (void)dispatchThreadgroups:(MTLSize)n threadsPerThreadgroup:(MTLSize)g { [self recordGrid:n group:g countedInThreads:NO]; }
- (void)dispatchThreads:(MTLSize)n threadsPerThreadgroup:(MTLSize)g { [self recordGrid:n group:g countedInThreads:YES]; }
@end

@interface IPAMetalBlitEncoder : IPAMetalEncoder
@end
@implementation IPAMetalBlitEncoder
// Optional scheduling hint. Expansion already skips all empty commands.
- (void)optimizeIndirectCommandBuffer:(IPAIndirectBuffer *)buffer withRange:(NSRange)range {
    if (!self.owner || ![buffer isKindOfClass:IPAIndirectBuffer.class] || buffer.device != self.device)
        unsupported("optimizeIndirectCommandBuffer object or encoder state");
    [buffer checkRange:range];
}
- (void)copyFromTexture:(IPAMetalTexture *)from sourceSlice:(NSUInteger)fromSlice sourceLevel:(NSUInteger)fromLevel sourceOrigin:(MTLOrigin)o
             sourceSize:(MTLSize)s toTexture:(IPAMetalTexture *)to destinationSlice:(NSUInteger)toSlice destinationLevel:(NSUInteger)toLevel
      destinationOrigin:(MTLOrigin)d {
    NSUInteger values[] = {o.x,o.y,o.z,d.x,d.y,d.z,s.width,s.height,s.depth,fromSlice,toSlice};
    for (int i = 0; i < 11; ++i) if (values[i] > INT32_MAX) unsupported("MTLBlitCommandEncoder texture copy region");
    if (!self.owner || ![from isKindOfClass:IPAMetalTexture.class] || ![to isKindOfClass:IPAMetalTexture.class] ||
        from.device != self.device || to.device != self.device || fromLevel >= from.mipmapLevelCount || toLevel >= to.mipmapLevelCount)
        unsupported("MTLBlitCommandEncoder texture copy objects or levels");
    if (!s.width || !s.height || !s.depth) return;
    IPAMetalCommand cmd = {.kind = IPAMetalCopyTexture, .image_copy = {from.handle,to.handle,(uint32_t)fromLevel,(uint32_t)fromSlice,
        (uint32_t)toLevel,(uint32_t)toSlice,{(uint32_t)o.x,(uint32_t)o.y,(uint32_t)o.z},{(uint32_t)d.x,(uint32_t)d.y,(uint32_t)d.z},
        {(uint32_t)s.width,(uint32_t)s.height,(uint32_t)s.depth}}};
    [self.owner record:cmd first:from second:to];
    [self.owner drawsInto:to];
}
- (void)copyFromTexture:(IPAMetalTexture *)from sourceSlice:(NSUInteger)fromSlice sourceLevel:(NSUInteger)fromLevel toTexture:(IPAMetalTexture *)to
       destinationSlice:(NSUInteger)toSlice destinationLevel:(NSUInteger)toLevel sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels {
    for (NSUInteger slice = 0; slice < slices; ++slice) for (NSUInteger level = 0; level < levels; ++level) {
        NSUInteger at = fromLevel + level;
        [self copyFromTexture:from sourceSlice:fromSlice + slice sourceLevel:at sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(MAX(1, from.width >> at), MAX(1, from.height >> at), MAX(1, from.depth >> at))
                    toTexture:to destinationSlice:toSlice + slice destinationLevel:toLevel + level destinationOrigin:MTLOriginMake(0,0,0)];
    }
}
- (void)copyFromTexture:(IPAMetalTexture *)from toTexture:(IPAMetalTexture *)to {
    BOOL cube = from.textureType == MTLTextureTypeCube || from.textureType == MTLTextureTypeCubeArray;
    // MTLBlitCommandEncoder.h: from the first level of `to` with the same size, as many levels as both have.
    NSUInteger levels = MIN(from.mipmapLevelCount, to.mipmapLevelCount);
    [self copyFromTexture:from sourceSlice:0 sourceLevel:0 toTexture:to destinationSlice:0 destinationLevel:0
               sliceCount:from.arrayLength * (cube ? 6 : 1) levelCount:levels];
}
- (void)generateMipmapsForTexture:(IPAMetalTexture *)texture {
    if (!self.owner || ![texture isKindOfClass:IPAMetalTexture.class] || texture.device != self.device || texture.mipmapLevelCount < 2)
        unsupported("MTLBlitCommandEncoder generateMipmapsForTexture texture");
    [self.owner record:(IPAMetalCommand){.kind=IPAMetalGenerateMipmaps,.clear={texture.handle}} first:texture second:nil];
}
- (void)recordTextureCopy:(uint64_t)kind buffer:(IPAMetalBuffer *)buffer offset:(NSUInteger)offset
         row:(NSUInteger)row image:(NSUInteger)image texture:(IPAMetalTexture *)tex level:(NSUInteger)level
         slice:(NSUInteger)slice origin:(MTLOrigin)o size:(MTLSize)s options:(MTLBlitOption)opts {
    if (!self.owner || ![buffer isKindOfClass:IPAMetalBuffer.class] || ![tex isKindOfClass:IPAMetalTexture.class] ||
        buffer.device != self.device || tex.device != self.device ||
        offset > buffer.length || level >= tex.mipmapLevelCount || slice > UINT32_MAX ||
        o.x > UINT32_MAX || o.y > UINT32_MAX || o.z > UINT32_MAX ||
        s.width > UINT32_MAX || s.height > UINT32_MAX || s.depth > UINT32_MAX)
        unsupported("MTLBlitCommandEncoder buffer-texture copy objects, offset or dimensions");
    IPAMetalCommand cmd = {.kind = kind, .texture_copy = {buffer.handle,tex.handle,offset,opts,
        {(uint32_t)o.x,(uint32_t)o.y,(uint32_t)o.z,(uint32_t)s.width,(uint32_t)s.height,(uint32_t)s.depth,
         (uint32_t)level,(uint32_t)slice,0,row,image}}};
    [self.owner record:cmd first:buffer second:tex];
    if (kind == IPAMetalBufferToTexture) [self.owner drawsInto:tex];
}
- (void)copyFromBuffer:(IPAMetalBuffer *)b sourceOffset:(NSUInteger)off sourceBytesPerRow:(NSUInteger)row
       sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)s toTexture:(IPAMetalTexture *)t
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)o options:(MTLBlitOption)opts {
    [self recordTextureCopy:IPAMetalBufferToTexture buffer:b offset:off row:row image:image texture:t level:level slice:slice origin:o size:s options:opts];
}
- (void)copyFromBuffer:(IPAMetalBuffer *)b sourceOffset:(NSUInteger)off sourceBytesPerRow:(NSUInteger)row
       sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)s toTexture:(IPAMetalTexture *)t
       destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)o {
    [self copyFromBuffer:b sourceOffset:off sourceBytesPerRow:row sourceBytesPerImage:image sourceSize:s
        toTexture:t destinationSlice:slice destinationLevel:level destinationOrigin:o options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(IPAMetalTexture *)t sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
       sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)s toBuffer:(IPAMetalBuffer *)b destinationOffset:(NSUInteger)off
       destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image options:(MTLBlitOption)opts {
    [self recordTextureCopy:IPAMetalTextureToBuffer buffer:b offset:off row:row image:image texture:t level:level slice:slice origin:o size:s options:opts];
}
- (void)copyFromTexture:(IPAMetalTexture *)t sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
       sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)s toBuffer:(IPAMetalBuffer *)b destinationOffset:(NSUInteger)off
       destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image {
    [self copyFromTexture:t sourceSlice:slice sourceLevel:level sourceOrigin:o sourceSize:s toBuffer:b
        destinationOffset:off destinationBytesPerRow:row destinationBytesPerImage:image options:MTLBlitOptionNone];
}
- (void)optimizeContentsForGPUAccess:(IPAMetalTexture *)texture {
    if (!self.owner || ![texture isKindOfClass:IPAMetalTexture.class] || texture.device != self.device)
        unsupported("MTLBlitCommandEncoder optimizeContentsForGPUAccess texture or encoder state");
    // MTLBlitCommandEncoder.h defines this as a performance optimization.
    // The only authoritative copy already resides in a DEFAULT heap in the
    // driver's GPU layout. CPU upload/readback uses disposable staging.
}
- (void)optimizeContentsForGPUAccess:(IPAMetalTexture *)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    [self optimizeContentsForGPUAccess:texture];
    BOOL cube = texture.textureType == MTLTextureTypeCube || texture.textureType == MTLTextureTypeCubeArray;
    if (level >= texture.mipmapLevelCount || slice >= texture.arrayLength * (cube ? 6 : 1))
        unsupported("MTLBlitCommandEncoder optimizeContentsForGPUAccess slice or level");
}
// The CPU reads and writes a texture through copies in its own row layout.
- (void)optimizeContentsForCPUAccess:(IPAMetalTexture *)texture { [self optimizeContentsForGPUAccess:texture]; }
- (void)optimizeContentsForCPUAccess:(IPAMetalTexture *)texture slice:(NSUInteger)slice level:(NSUInteger)level {
    [self optimizeContentsForGPUAccess:texture slice:slice level:level];
}
- (void)copyFromBuffer:(IPAMetalBuffer *)source sourceOffset:(NSUInteger)srcOffset
              toBuffer:(IPAMetalBuffer *)dest destinationOffset:(NSUInteger)dstOffset size:(NSUInteger)size {
    if (!self.owner || ![source isKindOfClass:IPAMetalBuffer.class] || ![dest isKindOfClass:IPAMetalBuffer.class] ||
        srcOffset > source.length || size > source.length-srcOffset ||
        dstOffset > dest.length || size > dest.length-dstOffset)
        unsupported("MTLBlitCommandEncoder copyFromBuffer range or encoder state");
    IPAMetalCommand cmd = {.kind = IPAMetalCopyBuffer, .copy = {source.handle, dest.handle, srcOffset, dstOffset, size, 0}};
    [self.owner record:cmd first:source second:dest];
}
- (void)fillBuffer:(IPAMetalBuffer *)dest range:(NSRange)range value:(uint8_t)value {
    if (!self.owner || ![dest isKindOfClass:IPAMetalBuffer.class] ||
        range.location > dest.length || range.length > dest.length-range.location)
        unsupported("MTLBlitCommandEncoder fillBuffer range or encoder state");
    IPAMetalCommand cmd = {.kind = IPAMetalFillBuffer, .copy = {0, dest.handle, 0, range.location, range.length, value}};
    [self.owner record:cmd first:dest second:nil];
}
@end

// _MTLSharedEvent (21D61 0x187ada960, IOSurface 0x1a9c01d44): not in this SDK's headers.
@interface NSObject (IPAMetalSharedEvent)
- (instancetype)initWithSharedEventHandle:(MTLSharedEventHandle *)handle;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds;
@end

// One submission to the host, kept until its GPU work is done and the host has
// written what it left for the CPU. Any thread may retire it; the first does.
@interface IPAMetalTicket : NSObject {
@public
    uint64_t _value;
    CFTimeInterval _times[2];
    os_unfair_lock _lock;
    _Atomic(BOOL) _retired;
}
@end
@implementation IPAMetalTicket
- (void)retire {
    os_unfair_lock_lock(&_lock);
    if (!_retired) {
        ipa_bridge(IPAMetalComplete, _value, (uintptr_t)_times, 0);
        _retired = YES;
    }
    os_unfair_lock_unlock(&_lock);
}
@end

@class IPAMetalEventStep;
@interface IPAMetalQueue : IPAMetalResource
@property(nonatomic, strong) dispatch_semaphore_t slots;
// Serial queues that order this queue's submissions and completions. They
// target the dispatch queues a client sets through the MTLCommandQueue SPI
// submissionQueue / completionQueue, so the work runs in the client's context
// and order holds even when a client queue is concurrent or one queue
// targets the other.
@property(nonatomic, strong) dispatch_queue_t submitter, completer;
@property(nonatomic, strong) NSMutableArray<IPAMetalCommandBuffer *> *enqueued;
@property(atomic) NSInteger inFlight; // committed command buffers not yet completed
- (IPAMetalBuffer *)takeByteBlock:(NSUInteger)length;
- (void)returnByteBlocks:(NSArray<IPAMetalBuffer *> *)blocks;
// On the submitter only.
- (IPAMetalTicket *)schedule:(const IPAMetalCommand *)commands count:(NSUInteger)count;
- (void)scheduleSignal:(IPAMetalEventStep *)step;
- (BOOL)willSignalEvent:(id<MTLSharedEvent>)event value:(uint64_t)value;
@end
// An event between two parts of a command buffer: the commands before it end here.
@interface IPAMetalEventStep : NSObject {
@public
    NSUInteger _end;
    id<MTLSharedEvent> _event;
    uint64_t _value;
    BOOL _signal;
    BOOL _signaled;
}
- (void)signal; // once; the first caller does it, and it is done when any call returns
@end
@implementation IPAMetalEventStep
- (void)signal {
    @synchronized (self) {
        if (!_signaled) _event.signaledValue = _value;
        _signaled = YES;
    }
}
@end
@implementation IPAMetalQueue {
    NSMutableArray<IPAMetalBuffer *> *_byteBlocks;
    dispatch_queue_t _submissionQueue, _completionQueue; // as the client set them
    NSMutableArray<IPAMetalTicket *> *_tickets; // scheduled, in order; the front may have retired
    dispatch_queue_t _signaler;
    NSMapTable<id, NSNumber *> *_signals; // events this queue signals, by the last value scheduled
}
- (void)insertDebugCaptureBoundary {} // 21D61 -[_MTLCommandQueue insertDebugCaptureBoundary] returns at once (0x187ae2898)
- (IPAMetalTicket *)schedule:(const IPAMetalCommand *)commands count:(NSUInteger)count {
    IPAMetalTicket *ticket = [IPAMetalTicket new];
    ticket->_value = ipa_bridge(IPAMetalSchedule, self.handle, (uintptr_t)commands, count);
    while (_tickets.firstObject && _tickets.firstObject->_retired) [_tickets removeObjectAtIndex:0];
    [_tickets addObject:ticket];
    return ticket;
}
// MTLCommandBuffer.h encodeSignalEvent:value:, once everything this queue was
// given before is done. Neither the submitter nor the completer can wait for
// that: the first would hold up later work, the second may run a client's
// handler that waits for this very event.
- (void)scheduleSignal:(IPAMetalEventStep *)step {
    id<MTLSharedEvent> event = step->_event;
    if (!_signaler) {
        _signaler = IPAMetalSerialQueue("dev.ipaworkbench.metal.events", nil);
        _signals = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                                         valueOptions:NSPointerFunctionsStrongMemory];
    }
    if ([_signals objectForKey:event].unsignedLongLongValue < step->_value) [_signals setObject:@(step->_value) forKey:event];
    NSArray<IPAMetalTicket *> *before = [_tickets copy];
    dispatch_async(_signaler, ^{ @autoreleasepool {
        for (IPAMetalTicket *ticket in before) [ticket retire];
        [step signal];
    } });
}
// The order of the queue alone satisfies a wait for what it signals itself.
- (BOOL)willSignalEvent:(id<MTLSharedEvent>)event value:(uint64_t)value {
    return [_signals objectForKey:event].unsignedLongLongValue >= value;
}
static dispatch_queue_t IPAMetalSerialQueue(const char *label, dispatch_queue_t target) {
    dispatch_queue_attr_t serial = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    return target ? dispatch_queue_create_with_target(label, serial, target) : dispatch_queue_create(label, serial);
}
- (instancetype)init {
    if ((self = [super init])) {
        _submitter = IPAMetalSerialQueue("dev.ipaworkbench.metal.commands", nil);
        _completer = IPAMetalSerialQueue("dev.ipaworkbench.metal.completion", nil);
        _byteBlocks = [NSMutableArray new];
        _tickets = [NSMutableArray new];
    }
    return self;
}
// MTLCommandQueueSPI submissionQueue / completionQueue (QuartzCore sets both).
// A change applies to command buffers committed afterwards; one with work
// still in flight would reorder it, so that is stopped explicitly.
- (dispatch_queue_t)submissionQueue { @synchronized (self) { return _submissionQueue; } }
- (dispatch_queue_t)completionQueue { @synchronized (self) { return _completionQueue; } }
- (void)setSubmissionQueue:(dispatch_queue_t)queue {
    @synchronized (self) {
        if (self.enqueued.count || _inFlight) unsupported("MTLCommandQueue setSubmissionQueue: with command buffers in flight");
        _submissionQueue = queue;
        _submitter = IPAMetalSerialQueue("dev.ipaworkbench.metal.commands", queue);
    }
}
- (void)setCompletionQueue:(dispatch_queue_t)queue {
    @synchronized (self) {
        if (self.enqueued.count || _inFlight) unsupported("MTLCommandQueue setCompletionQueue: with command buffers in flight");
        _completionQueue = queue;
        _completer = IPAMetalSerialQueue("dev.ipaworkbench.metal.completion", queue);
    }
}
// 21D61 MTLIOAccelCommandQueue initWithDevice:descriptor: initializes
// foreground priority to 1 and background priority to 3 (0x187a91830..84c).
// Its getters return those NSUInteger fields (0x187a91aa0 / 0x187a91bd0).
// D3D12 queues here retain their default scheduling policy, and the setters
// below reject changes, so these are the unchanged effective Metal values.
- (NSUInteger)getGPUPriority { return 1; }
- (NSUInteger)getBackgroundGPUPriority { return 3; }
// iOS 17.3.1 (21D61), MTLIOAccelCommandQueue: setBackgroundGPUPriority:
// is B24@0:8Q16 at 0x187a91be0; the offset variant is B28@0:8Q16S24
// at 0x187a91c58. Both validate 0..5 and call _setGPUPriority:backgroundPriority:
// (0x187a91a28), which returns NO and preserves state if the driver rejects it.
// Our D3D12 queues have a fixed creation-time NORMAL priority. There is no
// per-queue foreground/background policy here, so reject this optional request
// truthfully. Do not claim a GPU scheduling change or discard rendering work.
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    if (priority > 5) unsupported("MTLCommandQueue invalid background GPU priority");
    return NO;
}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(uint16_t)offset {
    // The 21D61 implementation ignores offset on this device.
    return [self setBackgroundGPUPriority:priority];
}
// Foreground variants (21D61 0x187a91ab0 / 0x187a91b7c) additionally
// disallow priority 3 in their shared validator at 0x187a91b04.
- (BOOL)setGPUPriority:(NSUInteger)priority {
    if (priority > 5 || priority == 3) unsupported("MTLCommandQueue invalid GPU priority");
    return NO;
}
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(uint16_t)offset {
    return [self setGPUPriority:priority];
}
- (IPAMetalBuffer *)takeByteBlock:(NSUInteger)length {
    @synchronized (_byteBlocks) {
        IPAMetalBuffer *block = _byteBlocks.lastObject;
        if (block) {
            [_byteBlocks removeLastObject];
            return block;
        }
    }
    return (id)[self.device newBufferWithLength:length options:MTLResourceStorageModeShared];
}
- (void)returnByteBlocks:(NSArray<IPAMetalBuffer *> *)blocks {
    @synchronized (_byteBlocks) {
        if (_byteBlocks.count < 32) [_byteBlocks addObjectsFromArray:blocks];
    }
}
- (id<MTLCommandBuffer>)makeCommandBuffer:(BOOL)retainResources {
    dispatch_semaphore_wait(_slots, DISPATCH_TIME_FOREVER);
    IPAMetalCommandBuffer *buffer = [IPAMetalCommandBuffer new];
    if (!buffer) {
        dispatch_semaphore_signal(_slots);
        return nil;
    }
    buffer.commandQueue = self;
    buffer.device = self.device;
    buffer.hasQueueSlot = YES;
    buffer.retainedReferences = retainResources;
    return (id)buffer;
}
- (id<MTLCommandBuffer>)commandBuffer { return [self makeCommandBuffer:YES]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self makeCommandBuffer:NO]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    // MTLCommandBuffer.h: snapshot the retention policy at creation.
    // MTLCommandBufferErrorOptionEncoderExecutionStatus adds per-encoder
    // status to the error of a failed buffer. No buffer here completes with
    // an error (a bridge failure stops the guest first, see -error), so the
    // option is kept and never has anything to add.
    if (!descriptor) unsupported("MTLCommandQueue missing command buffer descriptor");
    if (descriptor.errorOptions & ~MTLCommandBufferErrorOptionEncoderExecutionStatus)
        unsupported("MTLCommandBufferDescriptor errorOptions");
    IPAMetalCommandBuffer *buffer = (IPAMetalCommandBuffer *)[self makeCommandBuffer:descriptor.retainedReferences];
    buffer.errorOptions = descriptor.errorOptions;
    return (id)buffer;
}
@end

// Committed command buffers whose ticket has not retired.
static NSMutableSet<IPAMetalCommandBuffer *> *submitted;
static os_unfair_lock submittedLock = OS_UNFAIR_LOCK_INIT;
// What holds the bytes: a view and its texture, a texture over a buffer and
// the buffer, and all of a heap are one GPU resource.
static id storageOf(id object) {
    for (id under;; object = under) {
        under = nil;
        if ([object isKindOfClass:IPAMetalTexture.class]) {
            IPAMetalTexture *texture = object;
            under = texture.parentTexture ?: (id)texture.linearBuffer;
        }
        if (!under && [object isKindOfClass:IPAMetalResource.class]) under = ((IPAMetalResource *)object).heap;
        if (!under) return object;
    }
}
// MTLParallelRenderCommandEncoder.h: one pass encoded by several threads. The
// commands run in the order the encoders were made, whatever order they were
// used or ended in; the load and store actions happen once.
@interface IPAMetalParallelEncoder : IPAMetalEncoder
@property(nonatomic, strong) IPAMetalRenderEncoder *pass;
@end
@implementation IPAMetalParallelEncoder {
    NSMutableArray<IPAMetalCommandBuffer *> *_lists;
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    @synchronized (self) {
        if (!self.owner) unsupported("MTLParallelRenderCommandEncoder renderCommandEncoder after endEncoding");
        IPAMetalCommandBuffer *list = [self.owner newList];
        if (!_lists) _lists = [NSMutableArray new];
        [_lists addObject:list];
        return (id)[_pass encoderRecordingInto:list];
    }
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index { [(id)_pass setColorStoreAction:action atIndex:index]; }
- (void)setDepthStoreAction:(MTLStoreAction)action { [(id)_pass setDepthStoreAction:action]; }
- (void)setStencilStoreAction:(MTLStoreAction)action { [(id)_pass setStencilStoreAction:action]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index { [(id)_pass setColorStoreActionOptions:options atIndex:index]; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { [(id)_pass setDepthStoreActionOptions:options]; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { [(id)_pass setStencilStoreActionOptions:options]; }
- (void)endEncoding {
    if (!self.owner) unsupported("MTLParallelRenderCommandEncoder endEncoding twice");
    for (IPAMetalCommandBuffer *list in _lists) {
        if (list.encoding) unsupported("MTLParallelRenderCommandEncoder endEncoding before one of its encoders");
        [self.owner appendList:list toPassAt:_pass.start];
    }
    _lists = nil;
    [_pass endEncoding]; // resolves, and ends the encoding of the command buffer
    self.owner = nil;
}
@end

@interface IPAMetalCommandBuffer (Retire)
- (void)waitUntilRetired;
- (BOOL)uses:(id)storage; // of a committed buffer, with submittedLock held
@end
static NSArray<IPAMetalCommandBuffer *> *submittedWith(id resource) {
    id storage = storageOf(resource);
    NSMutableArray<IPAMetalCommandBuffer *> *found = nil;
    os_unfair_lock_lock(&submittedLock);
    for (IPAMetalCommandBuffer *buffer in submitted)
        if ([buffer uses:storage]) {
            if (!found) found = [NSMutableArray new];
            [found addObject:buffer];
        }
    os_unfair_lock_unlock(&submittedLock);
    return found;
}
static BOOL ipaResourceRetired(id resource) { return !submittedWith(resource); }
static void ipaWaitForResource(id resource) {
    for (IPAMetalCommandBuffer *buffer in submittedWith(resource)) [buffer waitUntilRetired];
}
// Whether a swizzle keeps the channels that a format stores in memory; what
// it names for the others does not reach the texture. Depth formats store red.
static BOOL keepsStoredChannels(MTLPixelFormat format, MTLTextureSwizzleChannels s) {
    unsigned stored = 4;
    if ((format >= 10 && format <= 14) || (format >= 20 && format <= 25) || (format >= 53 && format <= 55) ||
        format == MTLPixelFormatDepth16Unorm || format == MTLPixelFormatDepth32Float) stored = 1; // R8, R16, R32
    else if ((format >= 30 && format <= 34) || (format >= 60 && format <= 65) || (format >= 103 && format <= 105)) stored = 2; // RG
    // B5G6R5, RG11B10Float, RGB9E5Float, BGR10_XR and its sRGB twin, and RGBX8, RGBX16, RGBX32, the formats of GL_RGB
    else if (format == 40 || format == 92 || format == 93 || format == 554 || format == 555 || (format >= 300 && format <= 304) ||
             (format >= 313 && format <= 315) || (format >= 323 && format <= 325)) stored = 3;
    return s.red == MTLTextureSwizzleRed && (stored < 2 || s.green == MTLTextureSwizzleGreen) &&
           (stored < 3 || s.blue == MTLTextureSwizzleBlue) && (stored < 4 || s.alpha == MTLTextureSwizzleAlpha);
}

// Private packet storage, never a Metal resource. Only completed buffers
// return blocks to the cache. Do not wait for another encoder to get one.
enum { drawsPerBlock = 32, spareDrawBlocks = 8 };
typedef struct IPADrawBlock {
    struct IPADrawBlock *next;
    IPAMetalDraw packets[drawsPerBlock];
} IPADrawBlock;
static os_unfair_lock drawBlockLock = OS_UNFAIR_LOCK_INIT;
static IPADrawBlock *spareDraws;
static unsigned spareDrawCount;

static IPADrawBlock *takeDrawBlock(void) {
    IPADrawBlock *block = NULL;
    if (os_unfair_lock_trylock(&drawBlockLock)) {
        if ((block = spareDraws)) {
            spareDraws = block->next;
            --spareDrawCount;
        }
        os_unfair_lock_unlock(&drawBlockLock);
    }
    if (!block) block = malloc(sizeof *block);
    if (!block) [NSException raise:NSMallocException format:@"Metal draws: %zu bytes",sizeof *block];
    return block;
}
static void freeDrawBlocks(IPADrawBlock *block) {
    while (block) {
        IPADrawBlock *next = block->next;
        free(block);
        block = next;
    }
}
static void returnDrawBlocks(IPADrawBlock *block) {
    if (block && os_unfair_lock_trylock(&drawBlockLock)) {
        while (block && spareDrawCount < spareDrawBlocks) {
            IPADrawBlock *next = block->next;
            block->next = spareDraws;
            spareDraws = block;
            ++spareDrawCount;
            block = next;
        }
        os_unfair_lock_unlock(&drawBlockLock);
    }
    freeDrawBlocks(block);
}

@implementation IPAMetalCommandBuffer {
    NSMutableDictionary *_userDictionary;
    NSMutableData *_commands;
    BOOL _hasExecutions;
    NSMutableArray *_resources;
    NSMutableIndexSet *_drawn; // the IDs of the IOSurfaces that the commands write
    NSMutableArray *_inUse; // the IOSurfaces and `composed` textures of the commands, from the commit until the GPU is done
    NSArray<IPAMetalCommandBuffer *> *_drawnBefore; // of other queues, committed before this one and not submitted then
    BOOL _sent; // with _finished: the host has every command, or the rest waits for an event
    NSHashTable *_storages; // of _resources, made when uses: first asks
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers, *_completedHandlers;
    IPADrawBlock *_drawBlocks;
    NSUInteger _drawsInBlock;
    NSMutableArray<IPAMetalBuffer *> *_byteBlocks;
    NSUInteger _bytesInBlock;
    NSUInteger _keptLength; // of the commands of keepContentsOf:
    NSCondition *_finished;
    BOOL _scheduledHandlersDone, _completedHandlersDone;
    BOOL _signalSubmission;
    BOOL _retired; // the host retired the tickets (GPU done, downloads written)
    BOOL _traceRetire;
    CFTimeInterval _retireReturn;
    NSMutableArray<IPAMetalTicket *> *_tickets;
    NSMutableArray<IPAMetalEventStep *> *_eventSteps;
    NSMutableIndexSet *_presents; // the scheduled handlers that present a drawable
    NSMutableArray<NSString *> *_groups; // open debug groups
}
// MTLFunctionLog.h: what shader validation recorded; without it an empty list (21D61 0x187ae0764).
- (id<MTLLogContainer>)logs { return (id)@[]; }
// SPI userDictionary: a mutable dictionary the command buffer makes on first
// use and keeps (21D61 Metal 0x187adffb8..0x187adffe8). MPSCore records the
// globalTraceObjectID of its encoders there (0x1f4c17788..0x1f4c17838);
// CMImaging's CMMTLCommandBuffer forwards to the buffer it wraps.
- (NSMutableDictionary *)userDictionary {
    @synchronized (self) {
        if (!_userDictionary) _userDictionary = [NSMutableDictionary new];
        return _userDictionary;
    }
}
// 21D61 MTLIOAccelCommandBuffer::protectionOptions (0x187a1c968)
// reads the command stream's protection state. This backend creates only
// unprotected command streams; reject requests that require protected memory.
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)options {
    if (options) unsupported("Metal protected command buffer");
    if (self.status >= MTLCommandBufferStatusCommitted) unsupported("Metal protection options after commit");
}
- (instancetype)init {
    if ((self = [super init])) {
        _commands = [NSMutableData new];
        _resources = [NSMutableArray new];
        _scheduledHandlers = [NSMutableArray new];
        _completedHandlers = [NSMutableArray new];
        _finished = [NSCondition new];
    }
    return self;
}
// The commands of one encoder of a parallel pass. Threads encode into lists of
// their own; the pass joins them in the order it made the encoders.
- (IPAMetalCommandBuffer *)newList {
    IPAMetalCommandBuffer *list = [IPAMetalCommandBuffer new];
    list.device = self.device;
    list.commandQueue = self.commandQueue;
    list.retainedReferences = self.retainedReferences;
    list.encoding = YES;
    return list;
}
- (void)appendList:(IPAMetalCommandBuffer *)list toPassAt:(NSUInteger)start {
    // keepContentsOf: put its commands first; they belong in front of the pass.
    _hasExecutions |= list->_hasExecutions;
    const NSUInteger kept = list->_keptLength;
    [_commands appendBytes:(const char *)list->_commands.bytes + kept length:list->_commands.length - kept];
    [_commands replaceBytesInRange:NSMakeRange(start, 0) withBytes:list->_commands.bytes length:kept];
    [_resources addObjectsFromArray:list->_resources];
    if (list->_drawn) {
        if (_drawn) [_drawn addIndexes:list->_drawn];
        else _drawn = list->_drawn;
    }
    // Keep filling the same head block. The commands already point at
    // their packets, so only ownership passes from the parallel encoder.
    if (!_drawBlocks) {
        _drawBlocks = list->_drawBlocks;
        _drawsInBlock = list->_drawsInBlock;
    } else if (list->_drawBlocks) {
        IPADrawBlock *tail = list->_drawBlocks;
        while (tail->next) tail = tail->next;
        tail->next = _drawBlocks->next;
        _drawBlocks->next = list->_drawBlocks;
    }
    list->_drawBlocks = NULL;
    if (!_byteBlocks.count) {
        _byteBlocks = list->_byteBlocks;
        _bytesInBlock = list->_bytesInBlock;
    } else for (IPAMetalBuffer *block in list->_byteBlocks) [_byteBlocks insertObject:block atIndex:0];
    list->_byteBlocks = nil;
}
// Every command buffer keeps what it encodes until it completes, also one made
// with unretained references (whose client must keep them alive anyway). The
// commands reach the GPU only at commit here, much later than encoding on a
// device, so a client that releases an object right after encoding it (WebKit's
// GPU process does) would otherwise name a released object.
- (void)record:(IPAMetalCommand)command first:(id)first second:(id)second {
    if (first) [_resources addObject:first];
    if (second) [_resources addObject:second];
    [_commands appendBytes:&command length:sizeof(command)];
}
- (void)keepEncodingData:(id)data { [_resources addObject:data]; }
- (void)drawsInto:(IPAMetalTexture *)texture {
    IOSurfaceRef surface = texture.iosurface;
    if (!surface) return;
    if (!_drawn) _drawn = [NSMutableIndexSet new];
    [_drawn addIndex:IOSurfaceGetID(surface)];
}
// Each queue submits on a thread of its own, but the pictures in an IOSurface come in the order of the commits: a player
// commits the drawing of a video picture on its queue and hands the surface to the window, whose queue reads it at once.
// On a device commit gives the buffer to the kernel, which runs a reader of a surface behind the buffers it got before it
// that write it. Here the submission of the drawing can still be waiting for the one before it, and the window would show
// the picture that the surface held one round of the pool ago. So a buffer is submitted after those that were committed
// before it, on any queue, and draw into a surface it uses.
static NSMutableArray<IPAMetalCommandBuffer *> *drawing; // committed, not submitted, with _drawn; by drawingLock
static os_unfair_lock drawingLock = OS_UNFAIR_LOCK_INIT;
- (void)noteDrawnBefore {
    os_unfair_lock_lock(&drawingLock);
    if (drawing.count) _drawnBefore = [drawing copy];
    os_unfair_lock_unlock(&drawingLock);
}
// Behind the dispatch to the submitter: two submitters may target one queue, where a reader must not come first.
- (void)noteDrawing {
    if (!_drawn) return;
    os_unfair_lock_lock(&drawingLock);
    if (!drawing) drawing = [NSMutableArray new];
    if (!_sent) [drawing addObject:self];
    os_unfair_lock_unlock(&drawingLock);
}
- (void)noteSent {
    if (!_drawn || _sent) return;
    os_unfair_lock_lock(&drawingLock);
    [_finished lock];
    _sent = YES;
    [_finished broadcast];
    [_finished unlock];
    [drawing removeObjectIdenticalTo:self];
    os_unfair_lock_unlock(&drawingLock);
}
- (BOOL)usesSurfaceOf:(NSIndexSet *)drawn {
    for (id kept in _resources) {
        NSArray *members = [kept isKindOfClass:NSArray.class] ? kept :
                           [kept isKindOfClass:IPAMetalResourceGroup.class] ? ((IPAMetalResourceGroup *)kept).members : nil;
        for (NSUInteger i = 0, n = members ? members.count : 1; i < n; ++i) {
            id member = members ? members[i] : kept;
            if (![member isKindOfClass:IPAMetalTexture.class]) continue;
            IOSurfaceRef surface = ((IPAMetalTexture *)member).iosurface;
            if (surface && [drawn containsIndex:IOSurfaceGetID(surface)]) return YES;
        }
    }
    return NO;
}
- (void)waitForDrawnBefore {
    for (IPAMetalCommandBuffer *writer in _drawnBefore) {
        if (writer.commandQueue == self.commandQueue || ![self usesSurfaceOf:writer->_drawn]) continue;
        [writer->_finished lock];
        while (!writer->_sent) [writer->_finished wait];
        [writer->_finished unlock];
    }
    _drawnBefore = nil;
}
// What the kernel of a device does for the surfaces of a command buffer: IOGPUFamily (21D61 0xfffffff029a77010, ...7034)
// puts an event on each when the buffer is submitted, which counts as a use of the surface (IOSurface
// 0xfffffff029cfca34) until the GPU is done (0xfffffff029cfc358). A CVPixelBufferPool hands out the first surface
// that IOSurfaceIsInUse does not report, so without this a player draws its next picture over the one that the
// screen is about to show.
- (void)useSurfaces {
    // Deduplicate a few surface IDs without allocating an index set.
    // Only the IDs are temporary: _inUse still owns every use until retire.
    enum { localCapacity = 8 };
    uint32_t local[localCapacity];
    unsigned count = 0;
    NSMutableIndexSet *seen = nil;
    for (id kept in _resources) {
        NSArray *members = [kept isKindOfClass:NSArray.class] ? kept :
                           [kept isKindOfClass:IPAMetalResourceGroup.class] ? ((IPAMetalResourceGroup *)kept).members : nil;
        for (NSUInteger i = 0, n = members ? members.count : 1; i < n; ++i) {
            id member = members ? members[i] : kept;
            if (![member isKindOfClass:IPAMetalTexture.class]) continue;
            // A drawable in the windows: not handed out again until the GPU has read it (nextDrawable).
            IPAMetalTexture *whole = member;
            while (whole.parentTexture) whole = whole.parentTexture;
            if (atomic_load(&whole->_composed)) {
                atomic_fetch_add(&whole->_reads,1);
                if (!_inUse) _inUse = [NSMutableArray new];
                [_inUse addObject:whole];
                continue;
            }
            IOSurfaceRef surface = ((IPAMetalTexture *)member).iosurface;
            if (!surface) continue;
            const uint32_t name = IOSurfaceGetID(surface);
            if (!seen) {
                unsigned j = 0;
                while (j < count && local[j] != name) ++j;
                if (j < count) continue;
                if (count < localCapacity) local[count++] = name;
                else {
                    seen = [NSMutableIndexSet new];
                    for (unsigned k = 0; k < count; ++k) [seen addIndex:local[k]];
                }
            }
            if (seen) {
                if ([seen containsIndex:name]) continue;
                [seen addIndex:name];
            }
            if (!_inUse) _inUse = [NSMutableArray new];
            IOSurfaceIncrementUseCount(surface);
            [_inUse addObject:(__bridge id)surface];
        }
    }
}
// _resources does not change between the commit and the callbacks, which run
// once the buffer has left `submitted`.
- (BOOL)uses:(id)storage {
    if (!_storages) {
        _storages = [NSHashTable hashTableWithOptions:NSPointerFunctionsOpaqueMemory | NSPointerFunctionsOpaquePersonality];
        for (id kept in _resources) {
            NSArray *members = [kept isKindOfClass:NSArray.class] ? kept :
                               [kept isKindOfClass:IPAMetalResourceGroup.class] ? ((IPAMetalResourceGroup *)kept).members : @[kept];
            for (id member in members) [_storages addObject:storageOf(member)];
        }
    }
    return [_storages containsObject:storage];
}
- (NSUInteger)commandLength { return _commands.length; }
// The draw that binds a texture below an attachment comes after the pass has
// begun; the command goes in front of the pass's own.
- (void)keepContentsOf:(IPAMetalTexture *)texture under:(IPAMetalTexture *)attachment pass:(uint32_t)pass at:(NSUInteger)start {
    const IPAMetalCommand command = {.kind=IPAMetalKeepContents,.image_copy={texture.handle,attachment.handle,pass}};
    [_commands replaceBytesInRange:NSMakeRange(start, 0) withBytes:&command length:sizeof command];
    _keptLength += sizeof command;
}
// Draw packets keep their address until the buffer has completed. A block is
// 100 KB and more, and only the packets written into it are ever read: it is
// not cleared first.
- (void)recordDraw:(const IPAMetalDraw *)draw {
    if (!_drawBlocks || _drawsInBlock == drawsPerBlock) {
        IPADrawBlock *block = takeDrawBlock();
        block->next = _drawBlocks;
        _drawBlocks = block;
        _drawsInBlock = 0;
    }
    IPAMetalDraw *copy = &_drawBlocks->packets[_drawsInBlock++];
    *copy = *draw;
    IPAMetalCommand command = {.kind=IPAMetalRasterDraw,.draw_address=(uintptr_t)copy};
    [_commands appendBytes:&command length:sizeof(command)];
}
// set*Bytes: transient data in blocks shared with the GPU. The offset is a
// multiple of the length, and so of the stride of the structures it holds.
- (IPAMetalBuffer *)storeBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset {
    enum { blockBytes = 1 << 18 };
    if (length > blockBytes / 4) return nil;
    NSUInteger a = length, b = 16;
    while (b) { NSUInteger r = a % b; a = b; b = r; }
    NSUInteger alignment = length / a * 16;
    if (!_byteBlocks) _byteBlocks = [NSMutableArray new];
    NSUInteger at = (_bytesInBlock + alignment - 1) / alignment * alignment;
    if (!_byteBlocks.count || at + length > blockBytes) {
        IPAMetalBuffer *block = [self.commandQueue takeByteBlock:blockBytes];
        if (!block) return nil;
        [_byteBlocks addObject:block];
        at = 0;
    }
    IPAMetalBuffer *block = _byteBlocks.lastObject;
    memcpy((char *)block.contents + at, bytes, length);
    _bytesInBlock = at + length;
    *offset = at;
    return block;
}
- (void)recordMarker:(enum IPAMetalCommandKind)kind label:(NSString *)label {
    IPAMetalCommand cmd = {.kind = kind};
    if (label) {
        NSData *text = [label dataUsingEncoding:NSUTF16LittleEndianStringEncoding];
        if (!text) unsupported("Metal debug label UTF-16 encoding");
        [self keepEncodingData:text];
        cmd.label.address = (uintptr_t)text.bytes;
        cmd.label.length = text.length;
    }
    [_commands appendBytes:&cmd length:sizeof(cmd)];
}
// Command buffer and encoder have independent label stacks. PIX has one
// stack per list, so temporarily close and reopen any active encoder scopes
// when a command-buffer scope changes during encoding.
- (void)recordBufferGroup:(enum IPAMetalCommandKind)kind label:(NSString *)label {
    for (NSUInteger depth = _encoderGroups.count; depth; --depth) [self recordMarker:IPAMetalEndGroup label:nil];
    [self recordMarker:kind label:label];
    for (NSString *group in _encoderGroups) [self recordMarker:IPAMetalBeginGroup label:group];
}
- (void)pushDebugGroup:(NSString *)label {
    if (self.status >= MTLCommandBufferStatusCommitted) unsupported("MTLCommandBuffer pushDebugGroup after commit");
    if (!label) unsupported("MTLCommandBuffer pushDebugGroup nil label");
    [self recordBufferGroup:IPAMetalBeginGroup label:label];
    if (!_groups) _groups = [NSMutableArray new];
    [_groups addObject:[label copy]];
}
- (void)popDebugGroup {
    if (self.status >= MTLCommandBufferStatusCommitted || !_groups.count)
        unsupported("MTLCommandBuffer popDebugGroup state or empty stack");
    [self recordBufferGroup:IPAMetalEndGroup label:nil];
    [_groups removeLastObject];
}
// MTLCommandBuffer.h: events order whole parts of a command buffer. Each part
// is a submission of its own, so the debug groups open here end and begin again.
- (void)encodeEvent:(id)event value:(uint64_t)value signal:(BOOL)signal {
    if (_encoding || self.status >= MTLCommandBufferStatusCommitted) unsupported("MTLCommandBuffer event state");
    if (![event isKindOfClass:objc_getClass("_MTLSharedEvent")]) unsupported("MTLCommandBuffer event class");
    for (NSUInteger k = _groups.count; k; --k) [self recordMarker:IPAMetalEndGroup label:nil];
    IPAMetalEventStep *step = [IPAMetalEventStep new];
    step->_end = _commands.length;
    step->_event = event;
    step->_value = value;
    step->_signal = signal;
    if (!_eventSteps) _eventSteps = [NSMutableArray new];
    [_eventSteps addObject:step];
    for (NSString *group in _groups) [self recordMarker:IPAMetalBeginGroup label:group];
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value { [self encodeEvent:event value:value signal:YES]; }
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value { [self encodeEvent:event value:value signal:NO]; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    if (_encoding || _status >= MTLCommandBufferStatusCommitted) unsupported("MTLCommandBuffer computeCommandEncoder state");
    IPAMetalComputeEncoder *encoder = [IPAMetalComputeEncoder new];
    encoder.owner = self;
    encoder.device = self.device;
    _encoding = YES;
    return (id)encoder;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
    if (type > MTLDispatchTypeConcurrent) unsupported("MTLDispatchType");
    IPAMetalComputeEncoder *encoder = (id)[self computeCommandEncoder];
    encoder.dispatchType = type; // a serial order is valid for concurrent dispatches
    return (id)encoder;
}
// 21D61 -[_MTLCommandBuffer computeCommandEncoderWithDescriptor:] (0x187ae05c0)
// passes the dispatch type on. The rest of both descriptors are counter sample
// buffers, which a device without counter sets cannot make.
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor {
    return [self computeCommandEncoderWithDispatchType:descriptor.dispatchType];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor { return [self blitCommandEncoder]; }
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    if (_encoding || _status >= MTLCommandBufferStatusCommitted)
        unsupported("MTLCommandBuffer blitCommandEncoder state");
    IPAMetalBlitEncoder *encoder = [IPAMetalBlitEncoder new];
    encoder.owner = self;
    encoder.device = self.device;
    _encoding = YES;
    return (id)encoder;
}
// MTLCommandBuffer.h and 21D61 Metal 0x1879de8d4/0x187adfa34/0x187adfd00
// register a scheduled handler in order. The public MTLDrawable path
// dispatches distinct selectors (0x187adf8e8/0x187adfbb4/0x187adfe80).
// Host present already waits for the submitted fences before copying the
// texture. Retain the drawable through completion as well as scheduling.
- (void)scheduleDrawable:(id<MTLDrawable>)drawable selector:(SEL)action handler:(MTLCommandBufferHandler)handler {
    if (![drawable conformsToProtocol:@protocol(MTLDrawable)] || ![drawable respondsToSelector:action])
        unsupported("MTLCommandBuffer presentDrawable requires an MTLDrawable with the requested selector");
    @synchronized (self.commandQueue) {
        if (self.status >= MTLCommandBufferStatusCommitted) unsupported("MTLCommandBuffer presentDrawable after commit");
        [_resources addObject:drawable];
        if (!_presents) _presents = [NSMutableIndexSet new];
        [_presents addIndex:_scheduledHandlers.count];
        [_scheduledHandlers addObject:[handler copy]];
    }
}
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    [self scheduleDrawable:drawable selector:@selector(present) handler:^(id<MTLCommandBuffer> cb) {
        [drawable present];
    }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time {
    [self scheduleDrawable:drawable selector:@selector(presentAtTime:) handler:^(id<MTLCommandBuffer> cb) {
        [drawable presentAtTime:time];
    }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    [self scheduleDrawable:drawable selector:@selector(presentAfterMinimumDuration:) handler:^(id<MTLCommandBuffer> cb) {
        [drawable presentAfterMinimumDuration:duration];
    }];
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)pass {
    if (_encoding || _status >= MTLCommandBufferStatusCommitted)
        unsupported("MTLCommandBuffer renderCommandEncoderWithDescriptor state");
    if (!pass) unsupported("missing MTLRenderPassDescriptor");
    const NSUInteger layers = MAX(1, pass.renderTargetArrayLength);
    if (pass.visibilityResultBuffer && ![(id)pass.visibilityResultBuffer isKindOfClass:IPAMetalBuffer.class])
        unsupported("MTLRenderPassDescriptor visibility buffer");
    IPAMetalRenderEncoder *encoder = [IPAMetalRenderEncoder new];
    // The owner first: attaching keeps the attachments in this command buffer.
    encoder.device = self.device;
    encoder.owner = self;
    encoder.visibilityBuffer = (id)pass.visibilityResultBuffer;
    // SPI of 21D61 MTLRenderPassDescriptorInternal that AppleMetalGLRenderer
    // sets. pointCoordYFlipEnabled flips [[point_coord]] in y (the renderer
    // draws GL framebuffers with a negative viewport height); the host checks
    // it against fragment functions that read point coordinates. Dithering
    // (GL_DITHER, on by default) has no D3D12 counterpart. It selects between
    // the two values of the format next to a component, by any rule that
    // depends on the component and its place only (OpenGL ES 3.0, 4.1.9
    // Dithering); a D3D12 store takes the nearer one everywhere. In the
    // packed 16-bit formats a gradient then shows its steps.
    BOOL (^flag)(id, SEL) = ^BOOL(id object, SEL selector) {
        return [object respondsToSelector:selector] && ((BOOL (*)(id, SEL))objc_msgSend)(object, selector);
    };
    [encoder flipPointCoordinates:flag(pass, @selector(pointCoordYFlipEnabled))];
    BOOL attached = NO, inverted = NO;
    // Metal allows separate depth and stencil textures; a D3D12 pass has one
    // depth/stencil view. A Stencil8 texture is stored with a depth plane
    // (host texture_format 253), so the pass draws there: the depth texture
    // is copied in for MTLLoadActionLoad and back for MTLStoreActionStore.
    const BOOL separate = pass.depthAttachment.texture && pass.stencilAttachment.texture &&
        pass.depthAttachment.texture != pass.stencilAttachment.texture;
    if (separate && layers > 1) unsupported("layered rendering with split depth/stencil");
    IPAMetalTexture *combined = nil;
    for (NSUInteger i = 0; i < 10; ++i) {
        MTLRenderPassAttachmentDescriptor *a = i < 8 ? pass.colorAttachments[i] :
            i == 8 ? (MTLRenderPassAttachmentDescriptor *)pass.depthAttachment : pass.stencilAttachment;
        IPAMetalTexture *texture = (id)a.texture;
        if (!texture) continue;
        if (![texture isKindOfClass:IPAMetalTexture.class] || texture.device != self.device)
            unsupported("MTLRenderPassAttachmentDescriptor texture or device");
        if (a.loadAction > MTLLoadActionClear) unsupported("MTLLoadAction");
        // SPI yInvert: the attachment is stored upside down. AppleMetalGLRenderer
        // sets it on the colour attachment of a GL context's drawable
        // (GLDContextRec::drawableInvert) and not on its depth renderbuffer.
        // The pass is drawn flipped when its colour attachments are; a depth
        // or stencil attachment then keeps its rows in the order of the colour
        // ones, which only a later pass with the other order could tell apart.
        if (i < 8 || !attached) {
            if (attached && flag(a, @selector(yInvert)) != inverted)
                unsupported("MTLRenderPassDescriptor colour attachments with and without yInvert");
            inverted = flag(a, @selector(yInvert));
            attached = i < 8;
        }
        // SPI writeSwizzleEnabled (MTLTextureDescriptorInternal): writes go
        // through the swizzle too; D3D12 render target views do not swizzle.
        // AppleMetalGLRenderer enables it on every GL texture
        // (GLDTextureRec::updateDescriptor 0x21f186df0) and names constants
        // for the channels that the format does not store: red, 0, 0, 1 for
        // GL_R8 and red, green, blue, 1 for GL_RGB. A swizzle that keeps the
        // stored channels writes what a plain write does.
        if (texture.writeSwizzled && !keepsStoredChannels(texture.pixelFormat,texture.swizzle)) {
            const MTLTextureSwizzleChannels s = texture.swizzle;
            char reason[160];
            snprintf(reason, sizeof reason, "render target with writeSwizzleEnabled, swizzle %u%u%u%u, format %lu",
                     s.red, s.green, s.blue, s.alpha, (unsigned long)texture.pixelFormat);
            unsupported(reason);
        }
        if (layers > 1 && a.resolveTexture) unsupported("layered multisample resolve");
        [encoder configureStore:a at:i];
        IPAMetalTexture *whole = texture;
        texture = [texture attachmentAtLevel:a.level slice:a.slice depthPlane:a.depthPlane layers:layers];
        if (i < 8) {
            [encoder attachColor:texture of:whole at:i];
            if (a.loadAction == MTLLoadActionClear) {
                MTLClearColor v = pass.colorAttachments[i].clearColor;
                [self record:(IPAMetalCommand){.kind=IPAMetalClearColor,.clear={texture.handle,
                    {(float)v.red,(float)v.green,(float)v.blue,(float)v.alpha}}} first:texture second:nil];
            }
        } else if (i == 8 && separate) {
            MTLRenderPassStencilAttachmentDescriptor *s = pass.stencilAttachment;
            IPAMetalTexture *stencil = (id)s.texture;
            if (![stencil isKindOfClass:IPAMetalTexture.class] || stencil.device != self.device)
                unsupported("MTLRenderPassDescriptor stencil texture or device");
            combined = [stencil attachmentAtLevel:s.level slice:s.slice depthPlane:s.depthPlane layers:1];
            // The copies are of single-sample textures (D3D12 copies multisample
            // ones only as a whole between equal formats); a multisample pass
            // works when its depth is neither loaded nor stored (endEncoding).
            if (texture.pixelFormat != MTLPixelFormatDepth32Float || combined.pixelFormat != MTLPixelFormatStencil8 ||
                texture.sampleCount != combined.sampleCount || (texture.sampleCount != 1 && a.loadAction == MTLLoadActionLoad) ||
                texture.width != combined.width || texture.height != combined.height) {
                char reason[160];
                snprintf(reason, sizeof reason, "MTLRenderPassDescriptor separate depth format %lu and stencil format %lu, samples %lu/%lu",
                         (unsigned long)texture.pixelFormat, (unsigned long)combined.pixelFormat,
                         (unsigned long)texture.sampleCount, (unsigned long)combined.sampleCount);
                unsupported(reason);
            }
            if (a.loadAction == MTLLoadActionLoad)
                [self record:(IPAMetalCommand){.kind=IPAMetalCopyDepthPlane,.image_copy={texture.handle,combined.handle}}
                       first:texture second:combined];
            else if (a.loadAction == MTLLoadActionClear)
                [self record:(IPAMetalCommand){.kind=IPAMetalClearDepthStencil,.depth_clear={combined.handle,
                    (float)pass.depthAttachment.clearDepth,0,1}} first:combined second:nil];
            [encoder splitDepth:texture into:combined];
        } else {
            if (i == 9 && combined) texture = combined; // the same view as the copies above
            [encoder attachDepth:texture];
            if (a.loadAction == MTLLoadActionClear) {
                [self record:(IPAMetalCommand){.kind=IPAMetalClearDepthStencil,.depth_clear={texture.handle,
                    (float)pass.depthAttachment.clearDepth,pass.stencilAttachment.clearStencil,(uint32_t)(i == 8 ? 1 : 2)}}
                    first:texture second:nil];
            }
        }
    }
    [encoder configureExtent:pass];
    if (inverted) [encoder invertY];
    _encoding = YES;
    return (id)encoder;
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)pass {
    IPAMetalParallelEncoder *encoder = [IPAMetalParallelEncoder new];
    encoder.device = self.device;
    encoder.pass = (id)[self renderCommandEncoderWithDescriptor:pass];
    encoder.owner = self;
    return (id)encoder;
}
- (void)addHandler:(MTLCommandBufferHandler)handler to:(NSMutableArray *)handlers {
    @synchronized (self.commandQueue) {
        if (!handler || self.status >= MTLCommandBufferStatusCommitted)
            unsupported("MTLCommandBuffer handler registration after commit or nil block");
        [handlers addObject:[handler copy]];
    }
}
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler { [self addHandler:handler to:_scheduledHandlers]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler { [self addHandler:handler to:_completedHandlers]; }
- (NSError *)error { return nil; } // Bridge failures stop the guest before reporting a completed buffer.
- (void)enqueue {
    @synchronized (self.commandQueue) {
        if (self.status != MTLCommandBufferStatusNotEnqueued) unsupported("MTLCommandBuffer enqueue state");
        self.status = MTLCommandBufferStatusEnqueued;
        [self.commandQueue.enqueued addObject:self];
    }
}
// Kind zero is private to this stream. The copied block stays in the
// resource list (also when parallel lists are joined). No marker or block
// address reaches the host. Event boundaries are byte offsets in the stream.
- (void)recordExecution:(IPAIndirectExecution)execution {
    IPAIndirectExecution block = [execution copy];
    [self record:(IPAMetalCommand){.kind=0,.draw_address=(uintptr_t)(__bridge void *)block} first:block second:nil];
    _hasExecutions = YES;
}
- (void)expandExecutions {
    NSData *original = _commands;
    _commands = [NSMutableData new];
    NSUInteger event = 0;
    for (NSUInteger pos = 0;; pos += sizeof(IPAMetalCommand)) {
        while (event < _eventSteps.count && _eventSteps[event]->_end == pos)
            _eventSteps[event++]->_end = _commands.length;
        if (pos == original.length) break;
        const IPAMetalCommand *cmd = (const IPAMetalCommand *)((const char *)original.bytes + pos);
        if (cmd->kind) [_commands appendBytes:cmd length:sizeof *cmd];
        else {
            IPAIndirectExecution block = (__bridge IPAIndirectExecution)(void *)(uintptr_t)cmd->draw_address;
            block(self);
        }
    }
}
- (void)commit {
    [self commitReturningTail:NULL];
}
// Metal 21D61 -[_MTLCommandBuffer commitAndWaitUntilSubmitted] (B16@0:8,
// 0x187adf61c) commits once then returns the queue's submitCommandBuffer:
// result. _submitAvailableCommandBuffers (0x18799a8a0..0x18799ab24)
// submits the committed prefix and compares its length to the queue size.
// A hole must not make the caller wait for a future commit. Wait for host
// submission of the eligible prefix, outside the queue monitor. Completion
// handlers and GPU retirement are separate operations.
- (BOOL)commitAndWaitUntilSubmitted {
    IPAMetalCommandBuffer *tail = nil;
    const BOOL all = [self commitReturningTail:&tail];
    [tail waitForHostSubmission];
    return all;
}
- (void)waitForHostSubmission {
    [_finished lock];
    while (self.status < MTLCommandBufferStatusScheduled) [_finished wait];
    [_finished unlock];
}
- (BOOL)commitReturningTail:(IPAMetalCommandBuffer *__autoreleasing *)tail {
    @synchronized (self.commandQueue) {
        if (_encoding || self.status >= MTLCommandBufferStatusCommitted) unsupported("MTLCommandBuffer commit state");
        while (_groups.count) [self popDebugGroup];
        if (_hasExecutions) [self expandExecutions];
        if (self.status == MTLCommandBufferStatusNotEnqueued) [self enqueue];
        self.status = MTLCommandBufferStatusCommitted;
        os_unfair_lock_lock(&submittedLock);
        if (!submitted) submitted = [NSMutableSet new];
        [submitted addObject:self];
        os_unfair_lock_unlock(&submittedLock);
        // MTLCommandQueue.h: enqueue determines order even when a later
        // buffer commits first. The serial submitter submits in that order;
        // the serial completer observes the fences in the same order.
        while (self.commandQueue.enqueued.firstObject.status == MTLCommandBufferStatusCommitted) {
            IPAMetalCommandBuffer *next = self.commandQueue.enqueued.firstObject;
            [self.commandQueue.enqueued removeObjectAtIndex:0];
            self.commandQueue.inFlight += 1;
            if (tail && self.commandQueue.enqueued.firstObject.status != MTLCommandBufferStatusCommitted) {
                next->_signalSubmission = YES;
                *tail = next;
            }
            [next noteDrawnBefore];
            [next useSurfaces];
            dispatch_async(self.commandQueue.submitter, ^{ @autoreleasepool { [next executeCommittedBuffer]; } });
            [next noteDrawing];
        }
        return self.commandQueue.enqueued.count == 0;
    }
}
- (void)executeCommittedBuffer {
    static dispatch_once_t once;
    static BOOL tracing;
    dispatch_once(&once, ^{ tracing = getenv("IPA_METAL_RETIRE_TRACE") != NULL; });
    _traceRetire = tracing;
    _kernelStartTime = CACurrentMediaTime();
    _tickets = [NSMutableArray new];
    if (_drawnBefore) [self waitForDrawnBefore];
    IPAMetalQueue *queue = self.commandQueue;
    NSUInteger start = 0;
    for (IPAMetalEventStep *step in _eventSteps) {
        // A signal follows all earlier work of the queue, so it needs a ticket
        // even when this part has no commands.
        if (step->_signal || step->_end > start) {
            IPAMetalTicket *part = [self scheduleFrom:start to:step->_end];
            if (part->_value & IPAMetalTicketWritesShared) [part retire];
        }
        start = step->_end;
        if (step->_signal) [queue scheduleSignal:step];
        else if (![queue willSignalEvent:step->_event value:step->_value] && step->_event.signaledValue < step->_value) {
            // On a device the GPU does this wait, after the buffer is scheduled.
            [self noteSent]; // the reader may be what signals the event
            [self reportScheduled:NO];
            // A CPU or another task may still signal this event. A later
            // signal in this buffer cannot run until this wait is satisfied.
            while (![(id)step->_event waitUntilSignaledValue:step->_value timeoutMS:5000]) {
                BOOL past = NO, behind = NO;
                for (IPAMetalEventStep *signal in _eventSteps) {
                    if (signal == step) past = YES;
                    if (past && signal->_signal && signal->_event == step->_event && signal->_value >= step->_value)
                        behind = YES;
                }
                fprintf(stderr, "[metal-event-wait] pid=%d queue=%llu buffer=%p offset=%lu event=%p target=%llu done=%llu same_buffer_signal=%d\n",
                        getpid(), (unsigned long long)queue.handle, self, (unsigned long)start, step->_event,
                        (unsigned long long)step->_value, (unsigned long long)step->_event.signaledValue, behind);
            }
        }
    }
    if (!_tickets.count || _commands.length > start) [self scheduleFrom:start to:_commands.length];
    [self noteSent];
    IPAMetalTicket *ticket = _tickets.lastObject;
    _kernelEndTime = CACurrentMediaTime();
    [self reportScheduled:YES];
    // The next buffer can be encoded while the GPU runs this one, unless it may
    // read shared memory that this one writes (its ticket has downloads): then
    // this submission waits for the GPU here. Only such tickets write guest
    // memory when retired, so retiring them ahead of earlier tickets keeps the
    // memory order. The wait cannot go through the completion queue: a client
    // completion queue may target the submission queue (QuartzCore).
    if (ticket->_value & IPAMetalTicketWritesShared) [self retire];
    dispatch_async(queue.completer, ^{ @autoreleasepool { [self finish]; } });
}
- (IPAMetalTicket *)scheduleFrom:(NSUInteger)start to:(NSUInteger)end {
    IPAMetalTicket *ticket = [self.commandQueue schedule:(const IPAMetalCommand *)((const char *)_commands.bytes + start)
                                                   count:(end - start) / sizeof(IPAMetalCommand)];
    [_tickets addObject:ticket];
    return ticket;
}
// Before a wait for an event not every command has reached the host, which
// copies a drawable when it is presented: those handlers run after the rest.
- (void)reportScheduled:(BOOL)all {
    if (self.status < MTLCommandBufferStatusScheduled) self.status = MTLCommandBufferStatusScheduled;
    if (_signalSubmission) {
        [_finished lock];
        [_finished broadcast];
        [_finished unlock];
    }
    NSIndexSet *held = all ? nil : _presents;
    NSArray<MTLCommandBufferHandler> *later = held ? [_scheduledHandlers objectsAtIndexes:held] : @[];
    [_scheduledHandlers enumerateObjectsUsingBlock:^(MTLCommandBufferHandler handler, NSUInteger k, BOOL *stop) {
        if (![held containsIndex:k]) handler((id)self);
    }];
    [_scheduledHandlers setArray:later];
    _presents = later.count ? [NSMutableIndexSet indexSetWithIndexesInRange:NSMakeRange(0, later.count)] : nil;
    [_finished lock];
    _scheduledHandlersDone = YES;
    [_finished broadcast];
    [_finished unlock];
}
- (void)retire {
    for (IPAMetalTicket *ticket in _tickets) [ticket retire];
    for (id used in _inUse) {
        if ([used isKindOfClass:IPAMetalTexture.class]) atomic_fetch_sub(&((IPAMetalTexture *)used)->_reads,1);
        else IOSurfaceDecrementUseCount((__bridge IOSurfaceRef)used);
    }
    _inUse = nil;
    if (_traceRetire) _retireReturn = CACurrentMediaTime();
    _GPUStartTime = _tickets.firstObject->_times[0];
    _GPUEndTime = _tickets.lastObject->_times[1];
    [_finished lock];
    _retired = YES;
    [_finished broadcast];
    [_finished unlock];
    os_unfair_lock_lock(&submittedLock);
    [submitted removeObject:self];
    os_unfair_lock_unlock(&submittedLock);
}
- (void)waitUntilRetired {
    [_finished lock];
    while (!_retired) [_finished wait];
    [_finished unlock];
}
- (void)finish {
    if (!_retired) [self retire];
    if (_byteBlocks.count) [self.commandQueue returnByteBlocks:_byteBlocks];
    _byteBlocks = nil;
    // A buffer that has completed has signaled its events. The signaler waits
    // for the same tickets, but may get there later.
    for (IPAMetalEventStep *step in _eventSteps) if (step->_signal) [step signal];
    self.status = MTLCommandBufferStatusCompleted;
    _hasQueueSlot = NO;
    dispatch_semaphore_signal(self.commandQueue.slots);
    @synchronized (self.commandQueue) { self.commandQueue.inFlight -= 1; }
    // A client completion queue (MTLCommandQueueSPI) runs the completed
    // handlers: this block runs on the completer, which targets it.
    if (!_completedHandlers.count || self.commandQueue.completionQueue) [self finishCallbacks];
    else dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        @autoreleasepool { [self finishCallbacks]; }
    });
}
- (void)finishCallbacks {
    const CFTimeInterval entered = _traceRetire ? CACurrentMediaTime() : 0;
    for (MTLCommandBufferHandler handler in _completedHandlers) handler((id)self);
    if (_traceRetire)
        fprintf(stderr, "[metal-callback] pid=%d ticket=%llu handlers=%lu schedule_us=%.0f retire_us=%.0f dispatch_us=%.0f handlers_us=%.0f\n", getpid(),
                (unsigned long long)(_tickets.lastObject->_value & ~IPAMetalTicketWritesShared), (unsigned long)_completedHandlers.count,
                (_kernelEndTime-_kernelStartTime)*1e6, (_retireReturn-_kernelEndTime)*1e6,
                (entered-_retireReturn)*1e6, (CACurrentMediaTime()-entered)*1e6);
    [_completedHandlers removeAllObjects];
    [_resources removeAllObjects];
    IPADrawBlock *blocks = _drawBlocks;
    _drawBlocks = NULL;
    returnDrawBlocks(blocks);
    _eventSteps = nil;
    [_finished lock];
    _completedHandlersDone = YES;
    [_finished broadcast];
    [_finished unlock];
}
- (void)dealloc {
    freeDrawBlocks(_drawBlocks); // never committed
    if (_hasQueueSlot) dispatch_semaphore_signal(_commandQueue.slots);
}
- (void)waitUntilScheduled {
    [_finished lock];
    while (!_scheduledHandlersDone) [_finished wait];
    [_finished unlock];
}
- (void)waitUntilCompleted {
    [_finished lock];
    while (!_completedHandlersDone) [_finished wait];
    [_finished unlock];
}
@end

@class IPAMetalHeap;
@interface IPAMetalDevice : IPAMetalObject
@property(nonatomic, readonly) NSString *name;
@property(nonatomic, readonly) NSUInteger maxBufferLength;
@property(nonatomic) unsigned appleFamily;
// MTLIOAccelDevice sharedMemorySize: Q16@0:8, 21D61 0x187a81a80.
@property(nonatomic, readonly) NSUInteger sharedMemorySize;
@property(nonatomic, readonly) NSUInteger dedicatedMemorySize;
- (BOOL)supportsTextureSampleCount:(NSUInteger)count;
- (id<MTLBuffer>)makeBuffer:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options heap:(IPAMetalHeap *)heap;
- (id<MTLTexture>)makeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap;
- (id<MTLTexture>)makeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap offset:(NSUInteger)offset
                     planar:(const IPAMetal420Surface *)planes;
- (id<MTLBuffer>)placeBuffer:(NSUInteger)length options:(MTLResourceOptions)options heap:(IPAMetalHeap *)heap offset:(NSUInteger)offset;
- (id<MTLTexture>)placeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap offset:(NSUInteger)offset;
@end

// Bits 21 and 22: wired memory. 21D61 CMImaging ORs 0x600000 into a heap's
// options when its configuration asks wireMemory (0x1d5c1de10..0x1d5c1de24);
// Metal turns them into IOAccel residency flags (0x1879b208c..0x1879b20c0)
// and its MTLResourceOptionsString names neither. Allocations here stay
// resident (see setPurgeableState:), which is what wiring them asks.
static const MTLResourceOptions kResourceWiredMemory = 0x600000;
static void validateResourceOptions(MTLResourceOptions options) {
    MTLStorageMode storage = (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
    if ((storage != MTLStorageModeShared && storage != MTLStorageModePrivate) ||
        (options & ~(MTLResourceStorageModeMask | MTLResourceCPUCacheModeMask | MTLResourceHazardTrackingModeMask |
                     kResourceWiredMemory)) ||
        (options & MTLResourceCPUCacheModeMask) > MTLResourceCPUCacheModeWriteCombined ||
        (options & MTLResourceHazardTrackingModeMask) > MTLResourceHazardTrackingModeTracked) {
        char text[64];
        snprintf(text, sizeof text, "Metal resource options 0x%llx", (unsigned long long)options);
        unsupported(text);
    }
}

@interface IPAMetalHeap : IPAMetalAllocationObject
@property(nonatomic) MTLResourceOptions resourceOptions;
@property(nonatomic) MTLHeapType heapType;
// A shared placement heap: the CPU bytes of the whole heap, so that buffers
// placed over the same range share their contents as on the device.
@property(nonatomic) void *placementContents;
@end
@implementation IPAMetalHeap
- (MTLHeapType)type { return _heapType; }
// SPI: the protected-content options the heap was made with (21D61 Metal
// MTLIOAccelHeap 0x187ad0a20); newHeapWithDescriptor: makes none.
- (uint64_t)protectionOptions { return 0; }
- (void)dealloc { free(_placementContents); }
- (MTLStorageMode)storageMode { return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (MTLHazardTrackingMode)hazardTrackingMode {
    return (_resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift ?: MTLHazardTrackingModeUntracked;
}
- (NSUInteger)size { return ipa_bridge(IPAMetalHeapMetric, self.handle, IPAMetalHeapSize, 0); }
- (NSUInteger)usedSize { return ipa_bridge(IPAMetalHeapMetric, self.handle, IPAMetalHeapUsed, 0); }
- (NSUInteger)currentAllocatedSize { return self.size; } // Resident ID3D12Heap, sized at creation.
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)align {
    return ipa_bridge(IPAMetalHeapMetric, self.handle, IPAMetalHeapLargest, align);
}
- (void)checkOptions:(MTLResourceOptions)options {
    if ((options ^ _resourceOptions) & (MTLResourceStorageModeMask | MTLResourceCPUCacheModeMask))
        unsupported("MTLHeap resource storage/cache mode mismatch");
}
// MTLHeap.h: the allocations without an offset are those of an automatic
// heap, the ones with an offset those of a placement heap.
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if (_heapType != MTLHeapTypeAutomatic) unsupported("MTLHeap newBufferWithLength:options: on a placement heap");
    [self checkOptions:options];
    return [(IPAMetalDevice *)self.device makeBuffer:NULL length:length options:options heap:self];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (_heapType != MTLHeapTypeAutomatic) unsupported("MTLHeap newTextureWithDescriptor: on a placement heap");
    [self checkOptions:desc.resourceOptions];
    return [(IPAMetalDevice *)self.device makeTexture:desc heap:self];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    if (_heapType != MTLHeapTypePlacement) unsupported("MTLHeap newBufferWithLength:options:offset: on an automatic heap");
    [self checkOptions:options];
    return [(IPAMetalDevice *)self.device placeBuffer:length options:options heap:self offset:offset];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    if (_heapType != MTLHeapTypePlacement) unsupported("MTLHeap newTextureWithDescriptor:offset: on an automatic heap");
    [self checkOptions:desc.resourceOptions];
    return [(IPAMetalDevice *)self.device placeTexture:desc heap:self offset:offset];
}
@end

// MTLBinaryArchive.h: an archive holds GPU binaries of pipeline functions;
// pipeline creation uses a matching binary from descriptor.binaryArchives and
// compiles the functions otherwise. A binary is GPU specific (the universal
// metallib slices are AGX code), and the virtual GPU translates AIR on the
// host, so an archive of this device never has a binary: every lookup misses.
// Adding pipelines to an archive and serializing it stop as unsupported
// (the IPAMetalObject catch-all).
@interface IPAMetalBinaryArchive : IPAMetalObject
@property(nonatomic, copy) NSURL *url;
@end
@implementation IPAMetalBinaryArchive
@end

// SPI textureWriteRoundingMode of a render or compute pipeline descriptor
// (21D61 Metal 0x1879e3328, 0x1879eb8e4): only the default mode 0 is
// implemented (supportsTextureWriteRoundingMode:).
static void checkRounding(id descriptor) {
    SEL selector = sel_registerName("textureWriteRoundingMode");
    if ([descriptor respondsToSelector:selector] && ((NSInteger (*)(id, SEL))objc_msgSend)(descriptor, selector) != 0)
        unsupported("pipeline textureWriteRoundingMode other than 0");
}
// The archives of a pipeline descriptor, or an error when the caller requires
// a binary from them (MTLPipelineOptionFailOnBinaryArchiveMiss).
static BOOL binaryArchivesMiss(NSArray *archives, MTLPipelineOption options, NSError **error) {
    for (id archive in archives)
        if (![archive isKindOfClass:IPAMetalBinaryArchive.class]) unsupported("binary archive of another Metal device");
    if (!(options & MTLPipelineOptionFailOnBinaryArchiveMiss)) return YES;
    if (error) *error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorCompilationFailure
        userInfo:@{NSLocalizedDescriptionKey:@"The binary archives have no binary of this pipeline for this GPU"}];
    return NO;
}

@protocol IPAMetalDriverLimits
- (NSUInteger)deviceLinearTextureAlignmentBytes; // SPI of MTLDevice
@end
@implementation IPAMetalBuffer (LinearTexture)
// MTLBuffer.h newTextureWithDescriptor:offset:bytesPerRow: and SPI
// newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage: (21D61
// Metal 0x187a7f528, asked by MPSCore+0x49048 for MPS temporary images): one
// 2D image whose texels are the buffer's bytes, rows bytesPerRow apart from
// offset. A program should make both multiples of
// minimumLinearTextureAlignmentForPixelFormat: (64), but the driver takes any
// multiple of deviceLinearTextureAlignmentBytes (AGXMetalG16P_B0 0x2219e21ac
// asserts neither): the Bilibili player's rows of 1170 BGRA texels are 4688.
// The host copies the rows around the commands that use it
// (MetalGraphics::sync_linear); a private buffer's bytes reach no one else.
// Over CPU-visible storage (QuartzCore wraps the pixels of an image, 21D61
// 0x1893fb740) the texture works as one over an IOSurface: the guest's bytes
// are its storage, read before each command list that samples it.
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row {
    if (!d || d.textureType != MTLTextureType2D || d.mipmapLevelCount != 1 || d.arrayLength != 1 || d.sampleCount != 1)
        unsupported("MTLBuffer texture other than one 2D image");
    const BOOL visible = (_resourceOptions & MTLResourceStorageModeMask) != MTLResourceStorageModePrivate;
    // MTLBuffer.h: the texture aliases this buffer, not the enclosing
    // VM pages. Padding after the last row need not be present.
    const NSUInteger f = d.pixelFormat;
    if (wideFormat(f) || f == MTLPixelFormatR8Unorm_sRGB || f == MTLPixelFormatRG8Unorm_sRGB) {
        const NSUInteger bpp = f == MTLPixelFormatR8Unorm_sRGB ? 1 : f == MTLPixelFormatRG8Unorm_sRGB ? 2 :
                               f == 552 || f == 553 ? 8 : 4;
        const NSUInteger w = d.width, h = d.height;
        if (f == 550 || f == 551 || !w || !h || offset >= _length ||
            w > row / bpp || w > (_length - offset) / bpp ||
            h - 1 > (_length - offset - w * bpp) / row) return nil;
    }
    const NSUInteger align = [(id<IPAMetalDriverLimits>)self.device deviceLinearTextureAlignmentBytes];
    if (offset >= _length || (!visible && (offset % align || row % align)))
        unsupported([NSString stringWithFormat:@"MTLBuffer texture offset %lu or bytesPerRow %lu of %lux%lu format %lu, length %lu",(unsigned long)offset,
            (unsigned long)row,(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.pixelFormat,(unsigned long)_length].UTF8String);
    IPAMetalTexture *texture = (id)[self.device newTextureWithDescriptor:d];
    if (!texture) return nil;
    const uint64_t link[2] = {offset, row};
    if (visible) {
        if (!_contents || !d.height || !row || d.height-1 > (_length-offset-1)/row) unsupported("MTLBuffer texture rows past the shared bytes");
        ipa_bridge(IPAMetalAttachSurface, texture.handle, (uintptr_t)_contents+offset, row);
    } else ipa_bridge(IPAMetalLinkBufferTexture, texture.handle, self.handle, (uintptr_t)link);
    texture.linearBuffer = self;
    texture.linearOffset = offset;
    texture.linearRow = row;
    return (id)texture;
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image {
    // One image: bytesPerImage spans its rows (0 also accepted, as for a 2D
    // copy). The last row may end with its texels: QuartzCore passes 46048
    // for 120x90 BGRA texels in rows of 512.
    if (image && image <= row * (d.height - 1)) unsupported("MTLBuffer linear texture bytesPerImage");
    return [self newTextureWithDescriptor:d offset:offset bytesPerRow:row];
}
@end

@protocol IPAMetalArchitectureSPI
- (id)initWithCPUType:(int)type cpuSubtype:(int)subtype revision:(NSString *)revision;
@end
static NSData *stateKey(const void *info, size_t size, NSString *label) {
    NSMutableData *key = [NSMutableData dataWithBytes:info length:size];
    if (label) [key appendData:[label dataUsingEncoding:NSUTF8StringEncoding]];
    return key;
}
@implementation IPAMetalDevice {
    dispatch_once_t _limitsOnce;
    NSString *_adapterName;
    NSUInteger _bufferLimit, _sharedBytes, _dedicatedBytes;
    uint64_t _registryID;
    BOOL _airPatches;
    os_unfair_lock _statesLock;
    NSMutableDictionary<NSData *, IPAMetalDepthStencil *> *_depthStates;
    NSMapTable<NSData *, IPAMetalSampler *> *_samplers;
}
// The D3D12 adapter is created on first use. Devices in a non-graphics task
// can be registered with Metal without opening a D3D12 command queue.
- (void)loadAdapterInfo {
    dispatch_once(&_limitsOnce, ^{
        char name[512];
        // Older ABI 31 runners ignore the third argument. Keep the old
        // capability and FindFunction convention until the host opts in.
        uint32_t patches = 0;
        _registryID = ipa_bridge(IPAMetalDeviceName, (uintptr_t)name, sizeof(name), (uintptr_t)&patches);
        _airPatches = patches == 1;
        _adapterName = [NSString stringWithUTF8String:name];
        _bufferLimit = ipa_bridge(IPAMetalMaxBufferLength, 0, 0, 0);
        _sharedBytes = ipa_bridge(IPAMetalAdapterMemorySize, 0, 0, 0);
        _dedicatedBytes = ipa_bridge(IPAMetalAdapterMemorySize, 1, 0, 0);
    });
}
// 21D61 Metal MTLRegisterDevices (0x1879dd1e4..0x1879dd1f8) sends this to
// the MetalPluginClassName class of every IOAcceleratorES service and adds
// a non-nil result; the service is the host's D3D12 adapter.
- (instancetype)initWithAcceleratorPort:(unsigned int)port { return [self init]; }
- (NSString *)name { [self loadAdapterInfo]; return _adapterName; }
// MTLDeviceSPI strings of the 21D61 A17 Pro driver AGXMetalG16P_B0
// (0x221e44328..44348): vendor @"Apple", family @"A17 Pro", product @"".
// This cache carries no M2 driver. 21D61 -[_MTLDevice name] (0x1879d2e10)
// joins the non-empty vendorName, familyName, productName and "GPU" with
// spaces, so a device's public name gives its family: iPhone16,2 reports
// "Apple A17 Pro GPU", which matches the strings above, and iPad14,3 reports
// "Apple M2 GPU" (Geekbench Metal results of both models, iOS 17).
- (NSString *)vendorName { return @"Apple"; }
- (NSString *)familyName { return ipa_metal_apple_family() == 1008 ? @"M2" : @"A17 Pro"; }
- (NSString *)productName { return @""; }
// 21D61 MPSCore+0x57470 queries gpuCoreCount for the family-specific
// kernel variant. Guest topology, not DXGI execution units: Apple tech
// specs 111828 (iPhone16,2) and 111842 (iPad14,3).
- (NSUInteger)gpuCoreCount { return ipa_metal_apple_family() == 1008 ? 10 : 6; }
// AGXMetalG16P_B0 isFloat32FilteringSupported / isMsaa32bSupported return
// YES (0x221e441b8, 0x221e441b0); _MTLDevice forwards the public getters to
// them. D3D12 requires linear sampling and 4x multisampled rendering of
// R32_FLOAT, R32G32_FLOAT and R32G32B32A32_FLOAT at feature level 11.
- (BOOL)isFloat32FilteringSupported { return YES; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)isMsaa32bSupported { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
// Metal Feature Set Tables: MSAA depth resolve from Apple3, stencil resolve
// from Apple5.
- (BOOL)supportsMSAADepthResolve { return YES; }
- (BOOL)supportsMSAAStencilResolve { return YES; }
// What the encoders and translators implement: base vertex/instance (b0,
// space3), setDepthClipMode:, dispatchThreads: with partial groups,
// single-sample framebuffer fetch and cube array textures. Not implemented:
// layered resolves, read-write cube arguments, vertex amplification,
// and vertex fetch at offsets the D3D12 input assembler rejects.
- (BOOL)supportsBaseVertexInstanceDrawing { return YES; }
- (BOOL)supportsDepthClipMode { return YES; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supportsProgrammableBlending { return YES; }
- (BOOL)supportsTextureCubeArray { return YES; }
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)desc
                                                      maxCommandCount:(NSUInteger)count options:(MTLResourceOptions)options {
    validateResourceOptions(options);
    const NSUInteger render = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
    const NSUInteger types = desc.commandTypes;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
    if (!types || ((types & ~render) && (types & ~ipaComputeCommands)) || !count || count > UINT32_MAX ||
        (options & MTLResourceStorageModeMask) != MTLResourceStorageModeShared ||
        ([desc respondsToSelector:@selector(supportRayTracing)] && [desc supportRayTracing]))
        unsupported("MTLIndirectCommandBuffer descriptor or storage mode");
#pragma clang diagnostic pop
    IPAIndirectBuffer *buffer = [IPAIndirectBuffer new];
    buffer.device = (id)self;
    buffer.descriptor = [desc copy];
    buffer.size = count;
    buffer.resourceOptions = options;
    return (id)buffer;
}
- (BOOL)supportsLayeredRendering { return YES; }
- (NSUInteger)maxViewportCount { return IPAMetalMaxViewports; }
// Advertise the D3D12 tessellator only with both source and AIR support.
- (BOOL)supportsTessellation { [self loadAdapterInfo]; return _airPatches; }
- (NSUInteger)maxTessellationFactor { return self.supportsTessellation ? 64 : 0; }
- (BOOL)supportsReadWriteTextureCubeArguments { return NO; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count <= 1; }
- (BOOL)supportsUnalignedVertexFetch { return NO; }
// 21D61 -[AGXG16PFamilyDevice featureProfile] (0x221e4401c) returns 10 for
// this device's GPU; Jet maps it to its 16384 texture size limit.
- (NSUInteger)featureProfile { return 10; }
// The renderer implements no ray tracing, visible function tables, dynamic
// libraries or pull-model interpolation; MTLDevice.h lets clients test these.
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsRaytracingFromRender { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supportsFunctionPointersFromRender { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRenderDynamicLibraries { return NO; }
- (BOOL)supportsPullModelInterpolation { return NO; }
// An archive of this device never holds a binary and adding pipelines to one
// is not implemented (IPAMetalBinaryArchive): pipelines are always compiled.
// Clients (VectorKit for MKMapView) ask this before building archives.
- (BOOL)supportsBinaryArchives { return NO; }
// AGXMetalG16P_B0 0x221e15ad0 reports 1024 per dimension (1024 in total).
// D3D12 compute shaders allow at most 64 threads along Z
// (D3D12_CS_THREAD_GROUP_MAX_Z), which is what this renderer can dispatch.
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }
- (uint64_t)registryID { [self loadAdapterInfo]; return _registryID; }
- (NSUInteger)maxBufferLength { [self loadAdapterInfo]; return _bufferLimit; }
- (NSUInteger)sharedMemorySize { [self loadAdapterInfo]; return _sharedBytes; }
- (NSUInteger)dedicatedMemorySize { [self loadAdapterInfo]; return _dedicatedBytes; }
// 21D61 -[IOGPUMetalDevice currentAllocatedSize] (0x1fe534640) asks the driver
// what the task's resources take; here the host adds up this process's.
- (NSUInteger)currentAllocatedSize { return ipa_bridge(IPAMetalAdapterMemorySize, 2, 0, 0); }
// 21D61 -[IOGPUMetalDevice recommendedMaxWorkingSetSize] (0x1fe541240) returns
// the dedicated memory size, or the shared one of a device without any. The
// "dedicated" part of an integrated adapter is a small carve-out, so the larger
// of the two; a phone's is a part of its own memory and never exceeds that.
- (uint64_t)recommendedMaxWorkingSetSize {
    [self loadAdapterInfo];
    return MIN((uint64_t)MAX(_dedicatedBytes, _sharedBytes), NSProcessInfo.processInfo.physicalMemory);
}
// MTLDevice.h, iOS 17. The driver gives the CPU type and subtype of its native
// code (0x221e43f04) and Metal's own table names them: 0xf3 is applegpu_g16p
// (A17 Pro, revision B0), 0x192 applegpu_g14g (M2).
- (id)architecture {
    static id architecture;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        architecture = [(id<IPAMetalArchitectureSPI>)[NSClassFromString(@"MTLArchitecture") alloc]
            initWithCPUType:0x1000013 cpuSubtype:ipa_metal_apple_family() == 1008 ? 0x192 : 0xf3 revision:@"b0"];
    });
    return architecture;
}
// AGXG16PFamilyDevice (0x221e138e8): the time of the CPU in nanoseconds, for both.
- (void)sampleTimestamps:(MTLTimestamp *)cpuTimestamp gpuTimestamp:(MTLTimestamp *)gpuTimestamp {
    *cpuTimestamp = *gpuTimestamp = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
// 21D61 -[_MTLDevice getDefaultSamplePositions:count:] (0x187a71a64) and its
// table at 0x187b243d0, for the sample counts this device supports.
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count {
    static const MTLSamplePosition table[] = {{.5f, .5f}, {.75f, .75f}, {.25f, .25f},
        {.375f, .125f}, {.875f, .375f}, {.125f, .625f}, {.625f, .875f}};
    if (!positions || (count != 1 && count != 2 && count != 4)) unsupported("MTLDevice getDefaultSamplePositions:count:");
    memcpy(positions, table + count - 1, count * sizeof *table);
}
- (NSUInteger)sparseTileSizeInBytes { return 0x4000; } // 21D61 _MTLDevice (0x187a72528)
- (NSUInteger)maxArgumentBufferSamplerCount { return 96; } // 21D61 _MTLDevice initLimits (0x1879dbde0) for featureProfile 10
// MTLDevice.h, iOS 16: the encoder of the structure a buffer binding points
// to, which is the one its function gives for the binding's index.
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferBinding:(IPAMetalArgument *)argument {
    if (![argument isKindOfClass:IPAMetalArgument.class] || argument.type != MTLArgumentTypeBuffer || !argument.function)
        unsupported("MTLDevice newArgumentEncoderWithBufferBinding");
    return [argument.function newArgumentEncoderWithBufferIndex:argument.index];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments {
    return (id)[[IPAMetalArgumentEncoder alloc] initWithArguments:arguments device:(id)self];
}
// 21D61 MTLAddDevice calls these driver hooks before inserting the device.
// Fixed dimensional limits are implemented by the getters below. Adapter
// memory limits are resolved lazily. The reference initWorkarounds is empty.
- (void)initLimits { }
- (void)initFeatureQueries { _appleFamily = ipa_metal_apple_family(); }
- (void)initWorkarounds { }
// The profile sets the hardware family ceiling. Feature-specific getters
// below still reflect restrictions of the implemented renderer.
// SPI. Metal's own MTLDevice answers only mode 0 (21D61 0x187a6eff4: x2 == 0);
// the G16 driver adds modes 1 and 2 (AGXMetalG16P_A0 0x221631974). Shader
// writes here convert as D3D12 does, the default mode 0: a pipeline that
// asks for another (textureWriteRoundingMode) stops (checkRounding).
- (BOOL)supportsTextureWriteRoundingMode:(NSInteger)mode { return mode == 0; }
- (BOOL)supportsFamily:(MTLGPUFamily)family {
    return (family >= MTLGPUFamilyApple1 && family <= (MTLGPUFamily)_appleFamily) ||
           (family >= MTLGPUFamilyCommon1 && family <= MTLGPUFamilyCommon3) ||
           family == (MTLGPUFamily)5001 /* MTLGPUFamilyMetal3 */;
}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet {
    return (NSInteger)featureSet >= 0 && (NSInteger)featureSet <= 16;
}
// Apple Metal Feature Set Tables (Oct 23, 2026), GPU families and limits:
// A17 Pro is Apple9. The Apple9 column has 2x and 4x MSAA tile sizes,
// maximum sample count 4, no 8x tile size. One sample is an ordinary texture.
- (BOOL)supportsTextureSampleCount:(NSUInteger)count {
    return count == 1 || count == 2 || count == 4;
}
// Feature availability by GPU family: programmable sample positions Apple2,
// tier 2 argument buffers Apple6, barycentrics
// Apple7, query texture LOD Apple8, BC compression on all Apple9 devices.
- (BOOL)areProgrammableSamplePositionsSupported { return YES; }
// Apple4 has raster order groups, but the AIR translator emits no rasterizer
// ordered views for [[raster_order_group]], so ordered access is not provided.
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)supportsRasterOrderGroups { return NO; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
- (BOOL)supportsShaderBarycentricCoordinates { return YES; }
- (BOOL)areBarycentricCoordsSupported { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
// Feature availability by GPU family: memoryless render targets Apple2. The
// renderer accepts MTLStorageModeMemoryless textures (textureInfo:) and keeps
// them in GPU memory; QuartzCore asks this before choosing MSAA storage.
- (BOOL)supportsMemorylessRenderTargets { return YES; }
// _MTLDevice SPI queries for the multi-planar and packed YCbCr pixel formats
// (8/10-bit, 12-bit, PQ and XR). The D3D12 format table maps no YCbCr Metal
// pixel format, so clients take their RGB paths.
// Apple GPUs execute half precision natively; the AIR translator accepts half
// types in every shader whatever this answers, so it only selects variants.
- (BOOL)supportsNativeHardwareFP16 { return YES; }
// No tile shading (tile functions, imageblocks).
// Precompiled (AIR) functions translate SIMD-group
// functions to D3D wave operations, but the Metal source front end does not
// parse them, so a client that asks is still told no.
- (BOOL)supportsTileShaders { return NO; }
- (BOOL)supportsSIMDGroup { return NO; }
- (BOOL)supportsSIMDShuffleAndFill { return NO; }
// 21D61 MPSCore+0x2480..0x2578 builds a feature mask. Directly bound
// texture arrays are lowered by the AIR translator (metal_air.m,
// resource_arrays). SIMD queries follow supportsSIMDGroup above: AIR
// handles a subset but the source front end does not. No cubic sampler,
// tier-2 read/write textures or jumps inside a command buffer.
- (BOOL)supportsArrayOfTextures { return YES; }
- (BOOL)supportsQuadShufflesAndBroadcast { return NO; }
- (BOOL)supportsSIMDShufflesAndBroadcast { return NO; }
- (BOOL)supportsSIMDReduction { return NO; }
- (BOOL)supportsReadWriteTextureArgumentsTier2 { return self.readWriteTextureSupport == MTLReadWriteTextureTier2; }
- (BOOL)supportsNorm16BCubicFiltering { return NO; }
- (BOOL)supportsFloat16BCubicFiltering { return NO; }
- (BOOL)supportsCommandBufferJump { return NO; }
// MPSCore+0x577c4..0x5780c: no AIR atomic wait/notify, conditional
// load/store or UAV for compressed textures in this backend.
- (BOOL)supportsAtomicWaitNotify { return NO; }
- (BOOL)supportsConditionalLoadStore { return NO; }
- (BOOL)supportsComputeCompressedTextureWrite { return NO; }
- (BOOL)supportsExtendedXR10Formats {
    if (!(IPAShimCapabilities & IPAShimWideColor)) return NO;
    static dispatch_once_t once;
    static BOOL supported;
    dispatch_once(&once, ^{ supported = ipa_bridge(IPAMetalWideDrawable, 0, 0, 0) != 0; });
    return supported;
}
// 21D61 Metal 0x187a717f4 (no driver overrides it): 64 bytes for every
// format; a compressed (BC, PVRTC, EAC/ETC, ASTC: 130..235), packed 4:2:2
// (240, 241) or depth/stencil (250..262) format is reported as a failure
// (MTLReportFailure, 0x187a71854..0x187a718b8) and stops here.
// SPI: 21D61 _MTLDevice unloadShaderCaches (0x187a6ded8) asks the device's
// MTLCompiler (+0x178) to drop its in-memory caches, a hint without visible
// effect. Translations here live with their function objects and the host's
// on-disk cache: there is nothing more to drop.
- (void)unloadShaderCaches {}
// SPI: 21D61 _MTLDevice copyShaderCacheToPath: (0x187a6df14) forwards to
// MTLCompiler (0x187aacf6c), which answers YES without copying when it has no
// shader cache (+0x38 nil, 0x187aad01c). This device keeps no MTLCompiler
// cache (translations are the host's), so there is nothing to copy either.
- (BOOL)copyShaderCacheToPath:(NSString *)path { return YES; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format {
    if (format >= 130 && format <= 262)
        unsupported([NSString stringWithFormat:@"minimumLinearTextureAlignmentForPixelFormat: of format %lu", (unsigned long)format].UTF8String);
    return 64;
}
// AGXG16PFamilyDevice (0x221e14168) answers with the linear texture alignment.
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format {
    return [self minimumLinearTextureAlignmentForPixelFormat:format];
}
// AGXMetalG16P_B0 0x221e44024 / 0x221e4402c both return 16.
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 16; }
- (NSUInteger)deviceLinearTextureAlignmentBytes { return 16; }
- (BOOL)supportsYCBCRFormats { return NO; }
- (BOOL)supportsYCBCRFormats12 { return NO; }
- (BOOL)supportsYCBCRFormatsPQ { return NO; }
- (BOOL)supportsYCBCRFormatsXR { return NO; }
- (BOOL)supportsYCBCRPackedFormats12 { return NO; }
- (BOOL)supportsYCBCRPackedFormatsPQ { return NO; }
- (BOOL)supportsYCBCRPackedFormatsXR { return NO; }
// MTLDevice.h requires the map factory to return nil for an unsupported
// layer count. Our render passes currently use uniform rasterization only.
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)count { return NO; }
- (id<MTLRasterizationRateMap>)newRasterizationRateMapWithDescriptor:(MTLRasterizationRateMapDescriptor *)desc {
    return nil;
}
// MTLDevice.h exposes only counters clients can sample at an encoder
// boundary. The D3D12 command encoders do not encode counter samples.
- (NSArray<id<MTLCounterSet>> *)counterSets { return @[]; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)point { return NO; }
// MTLDevice.h measures support for access::read_write within one shader.
// The MSL translator currently accepts sampled and write-only textures.
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTierNone; }
// Metal feature set tables, GPU limits, "Maximum total threadgroup memory
// allocation", Apple9 column.
- (NSUInteger)maxThreadgroupMemoryLength { return 32 * 1024; }
// MPSCore+0x3efc reads this limit in bytes from W0.
- (uint32_t)maxComputeThreadgroupMemory { return (uint32_t)self.maxThreadgroupMemoryLength; }
// 21D61 _MTLDevice exposes these as Q16@0:8 (e.g. maxTextureWidth2D
// 0x187996194). Limits common to Apple9 and our D3D12 backend: Windows SDK
// d3d12.h D3D12_REQ_TEXTURE{1D_U,2D_U_OR_V,CUBE,3D_U_V_OR_W}_DIMENSION
// and D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION.
- (NSUInteger)maxTextureWidth1D { return 16384; }
- (NSUInteger)maxTextureWidth2D { return 16384; }
- (NSUInteger)maxTextureHeight2D { return 16384; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureDimensionCube { return 16384; }
- (NSUInteger)maxTextureLayers { return 2048; }
// Metal feature set tables: 8 color render targets per pass on Apple2 and
// later; render pipelines here carry eight color targets (IPAMetalPipelineInfo).
- (NSUInteger)maxColorAttachments { return 8; }
// SPI (GL renderer's framebuffer completeness check, 0x21f1838c4): 21D61
// -[_MTLDevice maxFramebufferStorageBits] is the first word of the limits that
// -[_MTLDevice initLimits] fills from featureProfile; run on the real code with
// AGXG16P's profile 10 it is 512 (64 bytes per pixel).
- (NSUInteger)maxFramebufferStorageBits { return 512; }
// 21D61 _MTLDevice max{Vertex,Fragment,Compute}{Buffers,Textures,Samplers}
// return NSUInteger. Advertise exactly the slots our bridge encodes.
- (NSUInteger)maxComputeTextures { return sizeof(((IPAMetalStageBindings *)0)->textures) / sizeof(uint64_t); }
- (NSUInteger)maxVertexTextures { return self.maxComputeTextures; }
- (NSUInteger)maxFragmentTextures { return self.maxComputeTextures; }
- (NSUInteger)maxComputeSamplers { return sizeof(((IPAMetalStageBindings *)0)->samplers) / sizeof(uint64_t); }
- (NSUInteger)maxVertexSamplers { return self.maxComputeSamplers; }
- (NSUInteger)maxFragmentSamplers { return self.maxComputeSamplers; }
- (NSUInteger)maxComputeBuffers { return sizeof(((IPAMetalStageBindings *)0)->buffers) / sizeof(IPAMetalBufferBinding); }
- (NSUInteger)maxVertexBuffers { return self.maxComputeBuffers; }
- (NSUInteger)maxFragmentBuffers { return self.maxComputeBuffers; }
// _MTLDevice 21D61: Q16@0:8 at 0x1879b56ec / 0x1879b5708.
// They read the limits (+0xa4, +0xa8) that initLimits fills: 16 for AGXG16P's
// profile 10, run on the real code. QuartzCore takes it as the row alignment
// of every surface (CADeviceSetMinimumAlignment 0x1894bc3b0) and silently drops
// an image whose surface has another one (is_viable_texture_from_iosurface
// 0x1894d21c4); CoreUI's surfaces have rows of 64 bytes. D3D12's 256-byte pitch
// is the host's own: it copies surfaces row by row.
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 16; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 16; }
// _MTLDevice 21D61 0x1879a202c reads the driver limits (+0x78). Metal feature
// set tables: minimum constant buffer offset alignment is 4 bytes on Apple
// GPUs. Buffers reach shaders as D3D12 raw (ByteAddressBuffer) views, whose
// offsets are counted in 4-byte units.
- (NSUInteger)minConstantBufferAlignmentBytes { return 4; }
// Unified memory on every Apple-family GPU (Metal Best Practices).
- (BOOL)hasUnifiedMemory { return YES; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
// SPI properties of 21D61 MTLRenderPipelineDescriptorInternal that
// AppleMetalGLRenderer sets, with the values of a new descriptor (read from
// the real class in the guest). A pipeline that changes one stops here until
// the D3D12 path draws it the same way.
static void checkPipelineSPI(MTLRenderPipelineDescriptor *d) {
    static const struct { const char *name; NSUInteger value; } spi[] = {
        {"isAlphaTestEnabled", 0}, {"isLogicOperationEnabled", 0},
        {"isPointSmoothEnabled", 0}, {"sampleMask", 0xffffffff}, {"sampleCoverageInvert", 0},
{"vertexDepthCompareClampMask", 0},
        {"fragmentDepthCompareClampMask", 0}, {"isTwoSideEnabled", 0}, {"isPointCoordLowerLeft", 0},
        {"isPointSizeOutputVS", 0}, {"forceSoftwareVertexFetch", 0},
    };
    for (size_t i = 0; i < sizeof spi / sizeof *spi; ++i) {
        SEL selector = sel_registerName(spi[i].name);
        if (![d respondsToSelector:selector]) continue;
        // Every one is at most 32 bits wide (sampleMask is a uint32_t, all ones by default).
        const NSUInteger value = ((NSUInteger (*)(id, SEL))objc_msgSend)(d, selector) & 0xffffffff;
        if (value != spi[i].value)
            unsupported([NSString stringWithFormat:@"MTLRenderPipelineDescriptor %s = %#lx", spi[i].name, (unsigned long)value].UTF8String);
    }
    SEL coverage = sel_registerName("sampleCoverage");
    if ([d respondsToSelector:coverage] && ((float (*)(id, SEL))objc_msgSend)(d, coverage) != 1.0f)
        unsupported("MTLRenderPipelineDescriptor sampleCoverage");
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error {
    checkPipelineSPI(d);
    if (![(id)d.vertexFunction isKindOfClass:IPAMetalFunction.class] ||
        (d.fragmentFunction && ![(id)d.fragmentFunction isKindOfClass:IPAMetalFunction.class]) ||
        d.vertexFunction.functionType != MTLFunctionTypeVertex ||
        (d.fragmentFunction && d.fragmentFunction.functionType != MTLFunctionTypeFragment)) {
        fprintf(stderr, "[Metal] invalid render functions vertex=%s fragment=%s\n",
                d.vertexFunction ? object_getClassName(d.vertexFunction) : "(none)",
                d.fragmentFunction ? object_getClassName(d.fragmentFunction) : "(none)");
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL
            userInfo:@{NSLocalizedDescriptionKey:@"Render pipeline requires vertex and optional fragment functions"}];
        return nil;
    }
    if (d.alphaToOneEnabled) unsupported("MTLRenderPipelineDescriptor alpha-to-one");
    if ([d respondsToSelector:@selector(vertexLinkedFunctions)] &&
        [d respondsToSelector:@selector(fragmentLinkedFunctions)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
        if (d.vertexLinkedFunctions.functions.count || d.fragmentLinkedFunctions.functions.count)
            unsupported("MTLRenderPipelineDescriptor linked functions");
#pragma clang diagnostic pop
    }
    IPAMetalPipelineInfo info = {};
    info.samples = (uint32_t)d.rasterSampleCount;
    info.topology = (uint32_t)d.inputPrimitiveTopology;
    info.depth_format = (uint32_t)d.depthAttachmentPixelFormat;
    info.stencil_format = (uint32_t)d.stencilAttachmentPixelFormat;
    info.alpha_to_coverage = d.alphaToCoverageEnabled;
    info.rasterization = d.rasterizationEnabled;
    // SPI openGLModeEnabled. AppleMetalGLRenderer sets it with functions from
    // GL IR, which write gl_Position unchanged, and gives the viewport depth
    // range as znear = (n + f) / 2, zfar = f (updateRenderViewport
    // 0x21f18c800): the clip volume is -w <= z <= w. In AGXMetalG16P it also
    // makes sampleCoverage take effect (0x2219c1688), checked above, and keys
    // the fragment compile (0x2219c173c), which the D3D12 path has no part of.
    SEL glMode = sel_registerName("openGLModeEnabled");
    info.gl_clip = [d respondsToSelector:glMode] && ((BOOL (*)(id, SEL))objc_msgSend)(d, glMode);
    SEL clipMask = sel_registerName("clipDistanceEnableMask");
    // SPI depthStencilWriteDisabled: masks the depth and stencil writes of
    // the depth stencil state for draws with this pipeline.
    SEL noWrites = sel_registerName("isDepthStencilWriteDisabled");
    info.depth_stencil_write_disabled = [d respondsToSelector:noWrites] && ((BOOL (*)(id, SEL))objc_msgSend)(d, noWrites);
    info.clip_distances = [d respondsToSelector:clipMask] ? (uint32_t)((NSUInteger (*)(id, SEL))objc_msgSend)(d, clipMask) : 0xff;
    for (NSUInteger i=0; i<8; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
        info.colors[i] = (IPAMetalColorTarget){(uint32_t)c.pixelFormat,(uint32_t)c.writeMask,c.blendingEnabled,
            (uint32_t)c.sourceRGBBlendFactor,(uint32_t)c.destinationRGBBlendFactor,(uint32_t)c.rgbBlendOperation,
            (uint32_t)c.sourceAlphaBlendFactor,(uint32_t)c.destinationAlphaBlendFactor,(uint32_t)c.alphaBlendOperation};
    }
    for (NSUInteger i=0; i<31; ++i) {
        MTLVertexAttributeDescriptor *a = d.vertexDescriptor.attributes[i];
        MTLVertexBufferLayoutDescriptor *l = d.vertexDescriptor.layouts[i];
        if (a.bufferIndex >= 31 || a.offset > UINT32_MAX || l.stride > UINT32_MAX || l.stepRate > UINT32_MAX)
            unsupported("MTLVertexDescriptor attribute or layout exceeds D3D12 limits");
        info.attributes[i] = (IPAMetalAttribute){(uint32_t)a.format,(uint32_t)a.offset,(uint32_t)a.bufferIndex};
        info.layouts[i] = (IPAMetalVertexLayout){(uint32_t)l.stride,(uint32_t)l.stepFunction,(uint32_t)l.stepRate};
    }
    IPAMetalFunction *vertex = (id)d.vertexFunction, *fragment = (id)d.fragmentFunction;
    if (vertex.patchType) info.tessellation = patchSettings(d, vertex);
    if (info.tessellation.type && ![vertex.library isKindOfClass:IPAMetalBinaryLibrary.class]) {
        const IPAMetalTessellation t = info.tessellation;
        NSMutableDictionary *opts = [vertex.library.compileSettings mutableCopy];
        opts[@"linkEntry"] = vertex.name;
        opts[@"tessellation"] = @[@(t.partition),@(t.maximum),@(t.winding),@(t.step),@(t.index_type),@(t.scale_enabled),@(t.format)];
        NSMutableArray *attributes = [NSMutableArray array];
        for (unsigned i = 0; i < 31; ++i) {
            const IPAMetalAttribute a = info.attributes[i];
            if (!a.format) continue;
            const IPAMetalVertexLayout l = info.layouts[a.slot];
            [attributes addObject:@[@(i),@(a.slot),@(a.format),@(a.offset),@(l.stride),@(l.step),@(l.rate)]];
        }
        opts[@"patchAttributes"] = attributes;
        IPAMetalLibrary *linked = [self compileMetalSource:vertex.library.source settings:opts error:error];
        vertex = (id)[linked newFunctionWithName:vertex.name];
        if (!vertex.handle) return nil;
        // A fragment from a separate runtime library may have gone through
        // the device frontend. Relink its original source to the DS outputs.
        if ([fragment.library isKindOfClass:IPAMetalBinaryLibrary.class] && fragment.library.source && !fragment.constants.length) {
            NSMutableDictionary *settings = [fragment.library.compileSettings mutableCopy];
            settings[@"linkEntry"] = fragment.name;
            settings[@"vertexOutputs"] = vertex.stageInterface;
            IPAMetalLibrary *pixel = [self compileMetalSource:fragment.library.source settings:settings error:error];
            fragment = (id)[pixel newFunctionWithName:fragment.name];
        }
    } else vertex = [vertex translatedForPipeline:d error:error];
    if (!vertex) return nil;
    fragment = [fragment linkedTo:vertex samples:d.rasterSampleCount error:error];
    if (d.fragmentFunction && !fragment) return nil;
    info.vertex = vertex.handle;
    info.fragment = fragment.handle;
    IPAMetalPipeline *pipeline = [IPAMetalPipeline new];
    pipeline.handle = ipa_bridge(IPAMetalNewPipeline,(uintptr_t)&info,0,0);
    if (!pipeline.handle) {
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain
            code:EINVAL userInfo:@{NSLocalizedDescriptionKey:
            @"D3D12 rejected the render pipeline shader linkage or descriptor"}];
        return nil;
    }
    pipeline.device = (id)self;
    pipeline.label = d.label;
    pipeline.samples = d.rasterSampleCount;
    pipeline.supportIndirectCommandBuffers = d.supportIndirectCommandBuffers;
    pipeline.vertexFunction = d.vertexFunction;
    pipeline.fragmentFunction = (id)fragment;
    return (id)pipeline;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(IPAMetalFunction *)fn error:(NSError **)error {
    if (![fn isKindOfClass:IPAMetalFunction.class] || fn.device != (id)self || fn.functionType != MTLFunctionTypeKernel) {
        fprintf(stderr, "[Metal] compute pipeline of %s: not a kernel of this device\n", fn ? [[fn description] UTF8String] : "nil");
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                                            userInfo:@{NSLocalizedDescriptionKey:@"Compute pipeline requires a kernel function"}];
        return nil;
    }
    // A compiled kernel is translated for the threadgroup size of its first dispatch.
    if (fn.handle) ipa_bridge(IPAMetalPrepareCompute,fn.handle,0,0);
    IPAMetalComputePipeline *p = [IPAMetalComputePipeline new];
    p.device = (id)self;
    p.kernel = fn;
    p.variants = [NSMutableDictionary new];
    p.maxTotalThreadsPerThreadgroup = 1024;
    return (id)p;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(IPAMetalFunction *)fn options:(MTLPipelineOption)options
                                                          reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error {
    const BOOL arguments = reflection && wantsArguments(options, "MTLComputePipelineState reflection options");
    if ((options & MTLPipelineOptionFailOnBinaryArchiveMiss) || (!reflection && options))
        unsupported("MTLComputePipelineState options");
    if (reflection) *reflection = nil;
    id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:fn error:error];
    if (state && arguments) {
        IPAMetalComputeReflection *result = [IPAMetalComputeReflection new];
        result.list = reflectedArguments((id)fn);
        *reflection = result;
    }
    return state;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
        options:(MTLPipelineOption)options reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error {
    checkRounding(desc);
    MTLStageInputOutputDescriptor *inputs = desc.stageInputDescriptor;
    if (inputs) for (NSUInteger i = 0; i < 31; ++i)
        if (inputs.attributes[i].format != MTLAttributeFormatInvalid)
            unsupported("MTLComputePipelineDescriptor stage input attribute");
    if (desc.supportAddingBinaryFunctions) unsupported("MTLComputePipelineDescriptor adding binary functions");
    if (!binaryArchivesMiss(desc.binaryArchives, options, error)) return nil;
    if (desc.linkedFunctions.functions.count || desc.linkedFunctions.binaryFunctions.count || desc.linkedFunctions.groups.count)
        unsupported("MTLComputePipelineDescriptor linked functions");
    if ([desc respondsToSelector:@selector(preloadedLibraries)]) {
        if ([(id<IPAComputeLibraryLists>)desc preloadedLibraries].count ||
            [(id<IPAComputeLibraryLists>)desc.linkedFunctions privateFunctions].count)
            unsupported("MTLComputePipelineDescriptor preloaded libraries or private functions");
    } else if (desc.insertLibraries.count) unsupported("MTLComputePipelineDescriptor inserted libraries");
    if (desc.maxTotalThreadsPerThreadgroup > 1024) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey:@"Compute threadgroup limit exceeds 1024"}];
        return nil;
    }
    IPAMetalComputePipeline *state = (id)[self newComputePipelineStateWithFunction:(id)desc.computeFunction
                                                options:options reflection:reflection error:error];
    state.label = desc.label;
    state.supportIndirectCommandBuffers = desc.supportIndirectCommandBuffers;
    if (desc.maxTotalThreadsPerThreadgroup) state.maxTotalThreadsPerThreadgroup = desc.maxTotalThreadsPerThreadgroup;
    return (id)state;
}
// 21D61 Portrait+0x4bde4..0x4be00 passes a stack array of object
// pointers and its count, and stores the returned +1 object.
- (id)newResourceGroupFromResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (count && !resources) unsupported("MTLResourceGroup null resources");
    for (NSUInteger i = 0; i < count; ++i) {
        if (![resources[i] isKindOfClass:IPAMetalResource.class] || [resources[i] device] != (id)self)
            unsupported("MTLResourceGroup invalid or foreign resource");
    }
    IPAMetalResourceGroup *group = [IPAMetalResourceGroup new];
    group.device = (id)self;
    group.members = [NSArray arrayWithObjects:resources count:count];
    return group;
}
// 21D61 CMImaging via CMMTLDevice uses the two-argument descriptor
// selector (MTLDevice.h); no extra options or reflection are requested.
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                                             error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:desc options:MTLPipelineOptionNone reflection:NULL error:error];
}
- (id<MTLLibrary>)libraryWithHandle:(uint64_t)handle bytes:(NSData *)bytes error:(NSError **)error {
    if (!handle) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:1
            userInfo:@{NSLocalizedDescriptionKey:@"Invalid library file"}];
        return nil;
    }
    IPAMetalBinaryLibrary *library = [IPAMetalBinaryLibrary new];
    library.device = (id)self;
    library.handle = handle;
    library.bytes = bytes;
    return (id)library;
}
- (id<MTLLibrary>)libraryWithBytes:(NSData *)bytes error:(NSError **)error {
    uint64_t handle = bytes.length ? ipa_bridge(IPAMetalOpenLibrary,(uintptr_t)bytes.bytes,bytes.length,0) : 0;
    return [self libraryWithHandle:handle bytes:bytes error:error];
}
// SPI of CoreImage: links Core Image kernels ([[extern "C"]] functions built
// with -fcikernel) and their connections into one function, "ciKernelMain".
// 21D61 -[_MTLDevice newLibraryWithImageFilterFunctionsSPI:...] (0x187a70498)
// is newLibraryWithCIFilters:... (0x187a6e3c8, MTLLibraryBuilder 0x187aaa2b4),
// a request to the compiler service. The device's own compiler answers it here
// too (MetalFrontend.m).
- (id<MTLLibrary>)newLibraryWithCIFilters:(NSArray<id<MTLFunction>> *)functions
                  imageFilterFunctionInfo:(const struct IPAImageFilterFunction *)info error:(NSError **)error {
    if (!functions.count || !info) unsupported("MTLDevice newLibraryWithCIFilters without functions");
    NSMutableArray *names = [NSMutableArray new], *modules = [NSMutableArray new];
    for (IPAMetalFunction *function in (NSArray *)functions) {
        if (![function isKindOfClass:IPAMetalFunction.class]) unsupported("MTLDevice newLibraryWithCIFilters function");
        [names addObject:function.name];
        [modules addObject:function.bitcode];
    }
    NSData *compiled = ipa_metal_filter_library(names, modules, info, error);
    return compiled ? [self libraryWithBytes:compiled error:error] : nil;
}
- (id<MTLLibrary>)newLibraryWithImageFilterFunctionsSPI:(NSArray<id<MTLFunction>> *)functions
                                imageFilterFunctionInfo:(const struct IPAImageFilterFunction *)info error:(NSError **)error {
    return [self newLibraryWithCIFilters:functions imageFilterFunctionInfo:info error:error];
}
- (id<MTLLibrary>)newLibraryWithDescriptorSPI:(id)descriptor error:(NSError **)error {
    NSData *json = [NSJSONSerialization dataWithJSONObject:stitchGraphs(descriptor) options:0 error:error];
    if (!json) return nil;
    uint64_t handle = ipa_bridge(IPAMetalStitchLibrary,(uintptr_t)json.bytes,json.length,0);
    return [self libraryWithHandle:handle bytes:nil error:error];
}
// MTLDevice.h designates these as compiled libraries. Do file IO in the guest
// namespace so ordinary open/read errors reach the caller.
- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (!url) unsupported("MTLDevice newLibraryWithURL nil URL");
    // Metal (21D61, 0x1879d15d8) takes the file system representation
    // even for a bare absolute path. Exclude network-path references,
    // including an empty authority, before decoding percent escapes.
    if (!url.scheme && !url.host && [url.absoluteString hasPrefix:@"/"] &&
        ![url.absoluteString hasPrefix:@"//"]) {
        const char *path = url.fileSystemRepresentation;
        if (path && path[0] == '/')
            url = [NSURL fileURLWithFileSystemRepresentation:path isDirectory:NO relativeToURL:nil];
    }
    if (url.fileURL) {
        NSFileHandle *file = [NSFileHandle fileHandleForReadingFromURL:url error:error];
        if (!file) return nil;
        uint64_t handle = ipa_bridge(IPAMetalOpenLibraryFile, file.fileDescriptor, 0, 0);
        [file closeFile];
        IPAMetalBinaryLibrary *library = (id)[self libraryWithHandle:handle bytes:nil error:error];
        library.fileURL = url;
        return (id)library;
    }
    NSData *bytes = [NSData dataWithContentsOfURL:url options:NSDataReadingMappedIfSafe error:error];
    return bytes ? [self libraryWithBytes:bytes error:error] : nil;
}
// 21D61 CMImaging uses this SPI separately from the default metallib.
// Propagate actual guest file errors. A readable pipeline archive needs
// its own decoder; never submit it to the ordinary MTLLibrary loader.
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error {
    if (!path) unsupported("MTLDevice newPipelineLibraryWithFilePath nil path");
    NSFileHandle *file = [NSFileHandle fileHandleForReadingFromURL:[NSURL fileURLWithPath:path] error:error];
    if (!file) return nil;
    [file closeFile];
    unsupported("MTLDevice pipeline library archive");
}
- (id<MTLLibrary>)newLibraryWithFile:(NSString *)path error:(NSError **)error {
    if (!path) unsupported("MTLDevice newLibraryWithFile nil path");
    return [self newLibraryWithURL:[NSURL fileURLWithPath:path] error:error];
}
- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    const void *bytes;
    size_t length;
    dispatch_data_t contiguous = data ? dispatch_data_create_map(data, &bytes, &length) : nil;
    if (!contiguous) unsupported("MTLDevice newLibraryWithData nil data");
    return [self libraryWithBytes:[[NSData alloc] initWithBytesNoCopy:(void *)bytes length:length
        deallocator:^(void *p, NSUInteger n) { (void)contiguous; }] error:error];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (url) return [self newLibraryWithURL:url error:error];
    if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:6 // MTLLibraryErrorFileNotFound
        userInfo:@{NSLocalizedDescriptionKey:@"no default library was found"}];
    return nil;
}
- (id<MTLLibrary>)newDefaultLibrary { return [self newDefaultLibraryWithBundle:NSBundle.mainBundle error:nil]; }
// SPI of AppleMetalGLRenderer (0x21f17fe5c): GL IR becomes an AIR module
// through the device's own GL front end (MetalFrontend.m) and loads as a
// one-function precompiled library; 21D61 names the function "#main".
- (id<MTLFunction>)newFunctionWithGLESIR:(const void *)ir inputsDescription:(id)inputs functionType:(MTLFunctionType)type {
    NSError *error = nil;
    id<MTLLibrary> library = [self libraryWithBytes:ipa_metal_gles_library(ir, inputs, type) error:&error];
    if (!library) unsupported([NSString stringWithFormat:@"GLES AIR library: %@", error].UTF8String);
    IPAMetalFunction *function = (IPAMetalFunction *)[library newFunctionWithName:@"#main"];
    // _newFunctionWithGLIR 0x187aa41a0..0x187aa41c0: SHA-256 of the length
    // and the module is the function's bitcode hash.
    uint32_t length;
    memcpy(&length, ir, 4);
    NSMutableData *digest = [NSMutableData dataWithLength:CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(ir, (CC_LONG)length + 4, digest.mutableBytes);
    function.bitcodeDigest = digest;
    return (id)function;
}
- (id<MTLFunction>)newFunctionWithGLESIR:(const void *)ir functionType:(MTLFunctionType)type {
    return [self newFunctionWithGLESIR:ir inputsDescription:nil functionType:type];
}
// MTLBinaryArchiveDescriptor.url names an existing archive to load (QuartzCore
// passes its universal default.metallib); nil makes an empty archive. The file
// must be a Metal library or archive; MTLBinaryArchiveErrorInvalidFile else.
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error {
    NSURL *url = descriptor.url;
    if (url) {
        NSError *readError = nil;
        NSFileHandle *file = url.fileURL ? [NSFileHandle fileHandleForReadingFromURL:url error:&readError] : nil;
        NSData *head = [file readDataUpToLength:4 error:&readError];
        [file closeFile];
        const uint8_t *magic = head.length == 4 ? head.bytes : NULL;
        const BOOL library = magic && (!memcmp(magic, "MTLB", 4) ||
            (magic[0] == 0xca && magic[1] == 0xfe && magic[2] == 0xba && (magic[3] == 0xbe || magic[3] == 0xbf)));
        if (!library) {
            if (error) *error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorInvalidFile
                userInfo:readError ? @{NSLocalizedDescriptionKey:@"Cannot read the binary archive", NSUnderlyingErrorKey:readError}
                                   : @{NSLocalizedDescriptionKey:@"The file is not a Metal binary archive"}];
            return nil;
        }
    }
    IPAMetalBinaryArchive *archive = [IPAMetalBinaryArchive new];
    archive.device = (id)self;
    archive.url = url;
    return (id)archive;
}
// MTLDevice.h: the completion handler runs after the pipeline has been made.
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    MTLRenderPipelineDescriptor *descriptor = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool {
        NSError *error = nil;
        id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];
        handler(state, error);
    } });
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    MTLRenderPipelineDescriptor *descriptor = [d copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool {
        NSError *error = nil;
        MTLRenderPipelineReflection *reflection = nil;
        id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:descriptor options:options
                                                                           reflection:&reflection error:&error];
        handler(state, reflection, error);
    } });
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool {
        NSError *error = nil;
        id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:(id)function error:&error];
        handler(state, error);
    } });
}
- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool {
        NSError *error = nil;
        MTLComputePipelineReflection *reflection = nil;
        id<MTLComputePipelineState> state = [self newComputePipelineStateWithFunction:(id)function options:options
                                                                           reflection:&reflection error:&error];
        handler(state, reflection, error);
    } });
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    MTLComputePipelineDescriptor *descriptor = [desc copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool {
        NSError *error = nil;
        MTLComputePipelineReflection *reflection = nil;
        id<MTLComputePipelineState> state = [self newComputePipelineStateWithDescriptor:descriptor options:options
                                                                             reflection:&reflection error:&error];
        handler(state, reflection, error);
    } });
}
- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)handler {
    NSString *text = [source copy];
    MTLCompileOptions *copied = [options copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool {
        NSError *error = nil;
        id<MTLLibrary> library = [self newLibraryWithSource:text options:copied error:&error];
        handler(library, error);
    } });
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                                        reflection:(MTLRenderPipelineReflection **)reflection error:(NSError **)error {
    const BOOL arguments = reflection && wantsArguments(options, "MTLRenderPipelineState reflection options");
    if (reflection) *reflection = nil;
    checkRounding(d);
    if (!binaryArchivesMiss(d.binaryArchives, options, error)) return nil;
    id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:d error:error];
    if (state && arguments) {
        IPAMetalRenderReflection *result = [IPAMetalRenderReflection new];
        result.vertexList = reflectedArguments(d.vertexFunction);
        result.fragmentList = reflectedArguments(d.fragmentFunction);
        // The translation the pipeline made (cached by the function).
        IPAMetalFunction *vertex = [(IPAMetalFunction *)d.vertexFunction translatedForPipeline:d error:NULL];
        if (vertex != (id)d.vertexFunction) result.vertex = vertex;
        *reflection = result;
    }
    return state;
}
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    if (!source) unsupported("MTLDevice newLibraryWithSource nil source");
    if (options.libraryType != MTLLibraryTypeExecutable) unsupported("MTLCompileOptions libraryType");
    if (options.libraries.count) unsupported("MTLCompileOptions libraries");
    if (options.installName) unsupported("MTLCompileOptions installName");
    // A nil options object compiles with MTLCompileOptions' defaults.
    MTLCompileOptions *effective = options ?: [MTLCompileOptions new];
    // Patch layout is unavailable until pipeline creation. Preserve MSL
    // for specialization instead of losing it in the device AIR frontend.
    if (!getenv("IPA_METAL_SOURCE_TRANSLATOR")) {
        BOOL patch = NO;
        NSData *compiled = ipa_metal_frontend_library(source, effective, &patch, error);
        if (!patch) {
            IPAMetalLibrary *library = compiled ? (id)[self libraryWithBytes:compiled error:error] : nil;
            if (library && !options && [source containsString:@"fragment"]) {
                library.source = source;
                library.compileSettings = @{@"fastMath":@(effective.fastMathEnabled),@"languageVersion":@(effective.languageVersion)};
            }
            return (id)library;
        }
        if ([source rangeOfString:@"\\[\\[\\s*patch\\s*\\(" options:NSRegularExpressionSearch].location == NSNotFound)
            unsupported("AIR tessellation patch without a directly translatable MSL declaration");
    }
    if ([effective respondsToSelector:sel_registerName("additionalCompilerArguments")] &&
        [[effective valueForKey:@"additionalCompilerArguments"] length])
        unsupported("MTLCompileOptions additionalCompilerArguments in diagnostic source translator");
    NSMutableDictionary *settings = [@{
        @"fastMath":@(effective.fastMathEnabled),
        @"languageVersion":@(effective.languageVersion),
        @"macros":options.preprocessorMacros ?: @{}
    } mutableCopy];
    // metal_stdlib includes metal_config, which only defines the __HAVE_*__
    // feature-test macros per platform and language version. The device's
    // own copy goes along when the source can observe one of them.
    if ([source rangeOfString:@"__HAVE_"].location != NSNotFound) {
        static NSString *config;
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            config = [NSString stringWithContentsOfFile:@"/System/Library/PrivateFrameworks/GPUCompiler.framework/"
                "Libraries/lib/clang/32023.116/include/metal/metal_config" encoding:NSUTF8StringEncoding error:NULL];
        });
        if (!config) unsupported("GPUCompiler metal_config header is missing");
        settings[@"metalConfig"] = config;
    }
    return (id)[self compileMetalSource:source settings:settings error:error];
}
- (IPAMetalLibrary *)compileMetalSource:(NSString *)source settings:(NSDictionary *)opts error:(NSError **)error {
    NSData *msl = [source dataUsingEncoding:NSUTF8StringEncoding];
    NSData *settings = [NSJSONSerialization dataWithJSONObject:opts options:0 error:error];
    if (!settings) return nil;
    if (!msl.length) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey:@"Empty Metal source"}];
        return nil;
    }
    // Room for every function's interface and argument list.
    NSMutableData *reply = [NSMutableData dataWithLength:1 << 20];
    IPAMetalLibraryRequest request = {(uintptr_t)msl.bytes,msl.length,(uintptr_t)settings.bytes,settings.length,
        (uintptr_t)reply.mutableBytes,reply.length};
    reply.length = ipa_bridge(IPAMetalCompileLibrary,(uintptr_t)&request,0,0);
    NSDictionary *result = [NSJSONSerialization JSONObjectWithData:reply options:0 error:error];
    if (!result) return nil;
    if (result[@"error"]) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey:result[@"error"]}];
        return nil;
    }
    IPAMetalLibrary *library = [IPAMetalLibrary new];
    library.device = (id)self;
    library.entries = result[@"functions"];
    library.source = source;
    library.compileSettings = opts;
    return (id)library;
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d {
    if (!d) unsupported("MTLSamplerDescriptor nil");
    // supportArgumentBuffers asks for a gpuResourceID, which every sampler has.
    IPAMetalSamplerInfo info = {(uint32_t)d.minFilter, (uint32_t)d.magFilter, (uint32_t)d.mipFilter,
        (uint32_t)d.maxAnisotropy, {(uint32_t)d.sAddressMode, (uint32_t)d.tAddressMode, (uint32_t)d.rAddressMode},
        (uint32_t)d.borderColor, (uint32_t)d.compareFunction, d.lodMinClamp, d.lodMaxClamp, !d.normalizedCoordinates};
    // As for the depth states below, but the driver's map holds its samplers weakly (WeakObjCPtr, 0x221655314).
    NSData *key = stateKey(&info, sizeof info, d.label);
    os_unfair_lock_lock(&_statesLock);
    IPAMetalSampler *state = [_samplers objectForKey:key];
    if (!state) {
        state = [IPAMetalSampler new];
        state.handle = ipa_bridge(IPAMetalNewSampler, (uintptr_t)&info, 0, 0);
        state.descriptor = info;
        state.device = (id)self;
        state.label = d.label;
        if (!_samplers) _samplers = [NSMapTable strongToWeakObjectsMapTable];
        [_samplers setObject:state forKey:key];
    }
    os_unfair_lock_unlock(&_statesLock);
    return (id)state;
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d {
    if (!d) unsupported("MTLDepthStencilDescriptor nil");
    IPAMetalDepthInfo info = {(uint32_t)d.depthCompareFunction, d.depthWriteEnabled,
        stencilFace(d.frontFaceStencil), stencilFace(d.backFaceStencil)};
    // 21D61 AGXG16PFamilyDevice (0x2216613fc) keeps every state it makes, by the values of the descriptor and the label,
    // and answers with the same object again. AppleMetalGLRenderer relies on it (0x21f180b6c): when two threads miss its
    // own table, the second one's state replaces the first one's there, and the first thread goes on with its own.
    NSData *key = stateKey(&info, sizeof info, d.label);
    os_unfair_lock_lock(&_statesLock);
    IPAMetalDepthStencil *state = _depthStates[key];
    if (!state) {
        state = [IPAMetalDepthStencil new];
        state.handle = ipa_bridge(IPAMetalNewDepthStencil, (uintptr_t)&info, 0, 0);
        state.device = (id)self;
        state.label = d.label;
        if (!_depthStates) _depthStates = [NSMutableDictionary new];
        _depthStates[key] = state;
    }
    os_unfair_lock_unlock(&_statesLock);
    return (id)state;
}
- (id<MTLBuffer>)makeBuffer:(const void *)initial length:(NSUInteger)length options:(MTLResourceOptions)options heap:(IPAMetalHeap *)heap {
    MTLStorageMode storage = (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
    validateResourceOptions(options);
    if (!length || length > self.maxBufferLength) return nil;
    IPAMetalBuffer *buffer = [IPAMetalBuffer new];
    NSUInteger room = length; // of the storage
    if (storage == MTLStorageModeShared && !heap && length >= 65536) {
        // MTLStorageModeShared: one allocation for both processors.
        uint64_t contents = 0;
        buffer.handle = ipa_bridge(IPAMetalNewMappedBuffer, length, (uintptr_t)&contents, 0);
        if (buffer.handle) {
            buffer.mapped = YES;
            buffer.contents = (void *)contents;
            if (initial) memcpy(buffer.contents, initial, length);
        }
    }
    if (storage == MTLStorageModeShared && !buffer.mapped) {
        // The driver hands out units of 256 bytes, on such boundaries (IOGPUMetalSuballocatorAllocate 0x1fe5390f4 to
        // 0x1fe5392b0, MTLRangeAllocatorAllocate 0x1879beaa4). Clients that write a little past the length they asked for
        // go unnoticed on a device, and the GPU sees what they wrote.
        room = (length + 255) & ~(NSUInteger)255;
        void *contents = NULL;
        if (posix_memalign(&contents, 256, room)) return nil;
        memset(contents, 0, room);
        buffer.contents = contents;
        if (initial) memcpy(contents, initial, length);
    }
    if (!buffer.handle) buffer.handle = heap ? ipa_bridge(IPAMetalHeapBuffer, heap.handle, length, (uintptr_t)buffer.contents) :
                           ipa_bridge(IPAMetalNewBuffer, room, (uintptr_t)buffer.contents, (uintptr_t)initial);
    if (!buffer.handle) return nil;
    buffer.device = (id)self;
    buffer.heap = (id)heap;
    buffer.length = length;
    buffer.resourceOptions = options;
    return (id)buffer;
}
- (id<MTLBuffer>)placeBuffer:(NSUInteger)length options:(MTLResourceOptions)options heap:(IPAMetalHeap *)heap offset:(NSUInteger)offset {
    validateResourceOptions(options);
    if (!length || length > self.maxBufferLength) return nil;
    IPAMetalBuffer *buffer = [IPAMetalBuffer new];
    if (heap.placementContents) {
        // Shared storage: the heap's bytes at the offset, shared with every
        // resource placed over them; the heap frees them.
        NSUInteger size = heap.size;
        if (offset > size || length > size - offset) unsupported("MTLHeap placed buffer outside the heap");
        buffer.contents = (char *)heap.placementContents + offset;
        buffer.clientMemory = YES;
    }
    IPAMetalPlacedResource placed = {length, (uintptr_t)buffer.contents, {0}};
    buffer.handle = ipa_bridge(IPAMetalPlaceResource, heap.handle, offset, (uintptr_t)&placed);
    if (!buffer.handle) return nil;
    buffer.device = (id)self;
    buffer.heap = (id)heap;
    buffer.placed = YES;
    buffer.placedOffset = offset;
    buffer.length = length;
    buffer.resourceOptions = options;
    return (id)buffer;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [self makeBuffer:NULL length:length options:options heap:nil];
}
- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options {
    if (!bytes && length) unsupported("MTLDevice newBufferWithBytes null source");
    return [self makeBuffer:bytes length:length options:options heap:nil];
}
// MTLDevice.h: the buffer uses the client's memory in place. A shared buffer
// here is that guest memory, uploaded to the GPU when commands that read it
// are committed and written back when GPU writes complete. MTLDevice.h asks
// for a page-aligned pointer, but 21D61 does not check it: AGX passes the
// pointer on (AGXMetalG16P_B0 0x221e39ed4..0x221e39f18, 0x2219ad0a0) and
// IOGPU only requires sysMemSize >= length (0x1fe5367f8..0x1fe536808) before
// the kernel wraps the address range. VideoDeghostingV2 passes the bytes of
// an NSMutableData (plugin offsets 0x6dc8..0x6e1c), 16-byte aligned.
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *pointer, NSUInteger length))deallocator {
    validateResourceOptions(options);
    if ((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift != MTLStorageModeShared)
        unsupported("MTLDevice newBufferWithBytesNoCopy storage mode other than shared");
    if (!pointer) unsupported("MTLDevice newBufferWithBytesNoCopy null pointer");
    if (!length || length > self.maxBufferLength) return nil;
    IPAMetalBuffer *buffer = [IPAMetalBuffer new];
    buffer.handle = ipa_bridge(IPAMetalNewBuffer, length, (uintptr_t)pointer, 1); // 1: client memory
    if (!buffer.handle) return nil;
    buffer.contents = pointer;
    buffer.clientMemory = YES;
    buffer.deallocator = deallocator;
    buffer.device = (id)self;
    buffer.length = length;
    buffer.resourceOptions = options;
    return (id)buffer;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    validateResourceOptions(options);
    IPAMetalAllocation layout;
    ipa_bridge(IPAMetalBufferLayout, length, (uintptr_t)&layout, 0);
    return (MTLSizeAndAlign){layout.size, layout.align};
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    IPAMetalTextureDescriptor info = [self textureInfo:desc];
    IPAMetalAllocation layout;
    ipa_bridge(IPAMetalTextureLayout, (uintptr_t)&info, (uintptr_t)&layout, 0);
    return (MTLSizeAndAlign){layout.size, layout.align};
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)desc {
    if (!desc) unsupported("MTLHeapDescriptor nil");
    if (desc.type != MTLHeapTypeAutomatic && desc.type != MTLHeapTypePlacement)
        unsupported("MTLHeapDescriptor type sparse");
    validateResourceOptions(desc.resourceOptions);
    // SPI MTLHeapDescriptor protectionOptions (21D61 0x187a9dce0): protected
    // (DRM) memory, which the virtual GPU does not make.
    SEL protection = sel_registerName("protectionOptions");
    if ([desc respondsToSelector:protection] && ((uint64_t (*)(id, SEL))objc_msgSend)(desc, protection))
        unsupported("MTLHeapDescriptor protectionOptions");
    IPAMetalHeap *heap = [IPAMetalHeap new];
    heap.handle = ipa_bridge(IPAMetalNewHeap, desc.size, desc.type == MTLHeapTypePlacement, 0);
    if (!heap.handle) return nil;
    heap.device = (id)self;
    heap.resourceOptions = desc.resourceOptions;
    heap.heapType = desc.type;
    if (desc.type == MTLHeapTypePlacement && heap.storageMode == MTLStorageModeShared) {
        heap.placementContents = calloc(1, heap.size);
        if (!heap.placementContents) return nil;
    }
    return (id)heap;
}
// Events are Metal's own _MTLSharedEvent: a 64-bit value in the IOSurface
// kernel extension (host shared_event.cpp) that other processes can share by
// its port, with listeners. An event of this device alone needs nothing else.
- (id<MTLEvent>)newEvent { return [self newSharedEvent]; }
- (id<MTLSharedEvent>)newSharedEvent { return [self newSharedEventWithOptions:0]; }
- (id<MTLSharedEvent>)newSharedEventWithOptions:(NSInteger)options {
    return [[objc_getClass("_MTLSharedEvent") alloc] initWithOptions:options];
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
    return [[objc_getClass("_MTLSharedEvent") alloc] initWithSharedEventHandle:handle];
}
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)port {
    return [[objc_getClass("_MTLSharedEvent") alloc] initWithMachPort:port];
}
- (id<MTLFence>)newFence {
    IPAMetalFence *fence = [IPAMetalFence new];
    fence.device = (id)self;
    return (id)fence;
}
- (id<MTLCommandQueue>)newCommandQueue {
    // MTLDevice.h specifies 64 non-completed buffers on the default queue.
    return [self newCommandQueueWithMaxCommandBufferCount:64];
}
// 21D61 MTLCommandQueueDescriptorInternal (SPI). AppleMetalGLRenderer sets
// isOpenGLQueue and maxCommandBufferCount (GLDContextRec::initWithShareGroup
// 0x21f18dbd8..0x21f18dbe4). Scheduling hints (OpenGL queue, QoS, hazard
// tracking, IO fencing, low-latency events, parameter buffer size) need no
// different behaviour from this queue; options that change where or when
// work and completions run are not implemented.
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(id<IPAMetalCommandQueueDescriptorSPI>)d {
    if (!d) unsupported("MTLDevice newCommandQueueWithDescriptor nil");
    if (d.commitQueue || d.completionQueue || d.commitSynchronously || d.disableAsyncCompletionDispatch || d.devicePartition)
        unsupported("MTLCommandQueueDescriptor commit/completion queue, synchronous commit or device partition");
    return [self newCommandQueueWithMaxCommandBufferCount:d.maxCommandBufferCount];
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    if (!count || count > LONG_MAX) return nil;
    IPAMetalQueue *queue = [IPAMetalQueue new];
    queue.device = (id)self;
    queue.slots = dispatch_semaphore_create((long)count);
    queue.enqueued = [NSMutableArray new];
    queue.handle = ipa_bridge(IPAMetalNewQueue, 0, 0, 0);
    return (id)queue;
}
- (IPAMetalTextureDescriptor)textureInfo:(MTLTextureDescriptor *)desc {
    if (!desc || desc.width > UINT32_MAX || desc.height > UINT32_MAX || desc.depth > UINT32_MAX ||
        desc.arrayLength > UINT16_MAX || desc.mipmapLevelCount > UINT16_MAX ||
        desc.textureType > UINT32_MAX || desc.pixelFormat > UINT32_MAX || desc.usage > UINT32_MAX ||
        ![self supportsTextureSampleCount:desc.sampleCount] ||
        (desc.storageMode != MTLStorageModeShared && desc.storageMode != MTLStorageModePrivate && desc.storageMode != MTLStorageModeMemoryless))
        unsupported("MTLTextureDescriptor dimensions, textureType or storageMode");
    return (IPAMetalTextureDescriptor){(uint32_t)desc.textureType, (uint32_t)desc.pixelFormat,
        (uint32_t)desc.width, (uint32_t)desc.height, (uint32_t)desc.depth, (uint32_t)desc.mipmapLevelCount,
        (uint32_t)desc.arrayLength, (uint32_t)desc.sampleCount, (uint32_t)desc.usage, packedSwizzle(desc.swizzle)};
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return [self makeTexture:desc heap:nil];
}
- (IPAMetalMemoryLayout *)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)desc isHeapOrBufferBacked:(BOOL)backed {
    return desc ? [[IPAMetalMemoryLayout alloc] initWithDevice:(id)self descriptor:desc] : nil;
}
// SPI (21D61 -[AGXTexture initWithDevice:bytes:length:desc:deallocator:] 0x221e72544): a texture whose memory the client
// arranged with the layout above, nil when that memory is too small. The clients in 21D61 (QuartzCore 0x1894c5bf8, RenderBox
// 0x1f7349594, PhotosUICore 0x1aba4eb70) give it the pixels of an image, which nothing changes after that: they are uploaded
// once. The memory stays theirs until the deallocator runs, when the texture goes away.
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)pointer length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)desc
                                deallocator:(void (^)(void *pointer, NSUInteger length))deallocator {
    if (!pointer || !desc) return nil;
    if (!(desc.usage & MTLTextureUsageShaderRead) || desc.usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget))
        unsupported("MTLDevice newTextureWithBytesNoCopy usage other than reading");
    IPAMetalMemoryLayout *layout = [self newTextureLayoutWithDescriptor:desc isHeapOrBufferBacked:NO];
    if (length < layout.texelBytes) return nil;
    IPAMetalTexture *texture = (id)[self newTextureWithDescriptor:desc];
    if (!texture) return nil;
    [layout uploadMemory:pointer to:texture];
    if (deallocator) texture.goneAway = ^{ deallocator(pointer, length); };
    return (id)texture;
}
// MTLDevice.h: the IOSurface is the storage, not an initial image copy.
// Retain it until all texture references have gone away; the host synchronizes
// CPU pixels at submission and GPU writes before command-buffer completion.
// IOSurfaceRef.h: a surface with planes (count > 0) has a base address, row
// stride and size for each plane; a surface without planes is plane 0. A
// planar video buffer (CVPixelBuffer 420v/420f: R8 luma, RG8 chroma) is
// read as one texture per plane over that plane's own storage.
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane {
    const size_t planes = surface ? IOSurfaceGetPlaneCount(surface) : 0;
    if (!surface || (planes ? plane >= planes : plane != 0) || desc.textureType != MTLTextureType2D ||
        desc.mipmapLevelCount != 1 || desc.arrayLength != 1 || desc.sampleCount != 1 ||
        desc.width > (planes ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface)) ||
        desc.height > (planes ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface)) ||
        desc.storageMode == MTLStorageModeMemoryless)
        unsupported([[NSString stringWithFormat:@"Metal IOSurface texture plane=%lu count=%lu type=%lu size=%lux%lu surface=%lux%lu levels=%lu arrays=%lu samples=%lu storage=%lu",
            (unsigned long)plane, (unsigned long)(surface ? IOSurfaceGetPlaneCount(surface) : 0),
            (unsigned long)desc.textureType, (unsigned long)desc.width, (unsigned long)desc.height,
            (unsigned long)(surface ? IOSurfaceGetWidth(surface) : 0), (unsigned long)(surface ? IOSurfaceGetHeight(surface) : 0),
            (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.arrayLength, (unsigned long)desc.sampleCount,
            (unsigned long)desc.storageMode] UTF8String]);
    IPAMetalTexture *drawn = textureOfSurface(surface); // ipa_queue_drawable
    if (drawn) {
        if (drawn.width != desc.width || drawn.height != desc.height) unsupported("Metal texture over a part of a drawable's surface");
        if (desc.pixelFormat == MTLPixelFormatRGBA16Float && (IPAShimCapabilities & IPAShimWideColor) &&
            (drawn.pixelFormat == MTLPixelFormatBGRA10_XR_sRGB || drawn.pixelFormat == MTLPixelFormatBGR10_XR_sRGB ||
             drawn.pixelFormat == 551)) return (id)drawn;
        return drawn.pixelFormat == desc.pixelFormat ? (id)drawn : [drawn newTextureViewWithPixelFormat:desc.pixelFormat];
    }
    // Video in a layer: QuartzCore's four_cc_to_mtl_format (0x18942d944) gives
    // 420f/v MTLPixelFormatYCBCR8_420_2P (500, 520 with _sRGB), whose samples
    // are RGB. The matrix is the descriptor's, or for its default what AGX
    // takes from the surface (AGXMetalG16P_B0 TextureGen4 0x221e05d30 to
    // 0x221e06510): the code point of IOSurfaceGetYCbCrMatrix and whether the
    // pixel format is a full range one.
    // 21D61 VideoToolbox uses MTLPixelFormatRGB8_420_2P at plane 0
    // for both planes. CoreVideo exposes Y at full size, interleaved
    // CbCr at half size, with independent IOSurface offsets and pitches.
    // The other formats of the two rows: ten bits a component ('x420', HEVC
    // Main 10) and the wider chroma of ProRes.
    static const struct { OSType video, full; uint16_t raw, converted, linear; uint8_t across, down; } kinds[] = {
        {'420v', '420f', 540, 500, 520, 2, 2}, {'422v', '422f', 541, 502, 522, 2, 1}, {'444v', '444f', 542, 503, 523, 1, 1},
        {'x420', 'xf20', 543, 505, 525, 2, 2}, {'x422', 'xf22', 544, 506, 526, 2, 1}, {'x444', 'xf44', 545, 507, 527, 1, 1}};
    for (size_t i = 0; i < sizeof kinds / sizeof *kinds; ++i) {
        const __typeof__(*kinds) k = kinds[i];
        if (desc.pixelFormat != k.raw && desc.pixelFormat != k.converted && desc.pixelFormat != k.linear) continue;
        const OSType fmt = IOSurfaceGetPixelFormat(surface);
        if (plane || planes != 2 || (fmt != k.video && fmt != k.full) ||
            (desc.width + k.across - 1) / k.across > IOSurfaceGetWidthOfPlane(surface,1) ||
            (desc.height + k.down - 1) / k.down > IOSurfaceGetHeightOfPlane(surface,1))
            unsupported([[NSString stringWithFormat:@"Metal texture of pixel format %lu over plane %lu of %lu of a surface of format %u",
                (unsigned long)desc.pixelFormat, (unsigned long)plane, (unsigned long)planes, (unsigned)fmt] UTF8String]);
        IPAMetal420Surface layout = {
            (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface,0), IOSurfaceGetBytesPerRowOfPlane(surface,0),
            (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface,1), IOSurfaceGetBytesPerRowOfPlane(surface,1), 0};
        if (desc.pixelFormat != k.raw) {
            enum { BT601Video = 1, BT709Video, BT601Full, BT709Full, BT2020Video, BT2020Full };
            const SEL chosen = sel_registerName("colorSpaceConversionMatrix");
            if ([desc respondsToSelector:chosen]) layout.matrix = ((NSUInteger (*)(id, SEL))objc_msgSend)(desc, chosen);
            if (!layout.matrix) {
                static int32_t (*matrixOf)(IOSurfaceRef, uint32_t *);
                static dispatch_once_t once;
                dispatch_once(&once, ^{ matrixOf = dlsym(RTLD_DEFAULT, "IOSurfaceGetYCbCrMatrix"); });
                uint32_t code = 0;
                if (matrixOf) matrixOf(surface, &code);
                const BOOL full = fmt == k.full;
                layout.matrix = code == 1 || code == 7 ? (full ? BT709Full : BT709Video) :
                                code == 9 ? (full ? BT2020Full : BT2020Video) : full ? BT601Full : BT601Video;
            }
        }
        IPAMetalTexture *planar = (id)[self makeTexture:desc heap:nil offset:NSUIntegerMax planar:&layout];
        planar.surfaceOwner = (__bridge id)surface;
        return (id)planar;
    }
    IPAMetalTexture *texture = (id)[self makeTexture:desc heap:nil];
    if (!texture) return nil;
    texture.surfaceOwner = (__bridge id)surface;
    // 21D61 QuartzCore four_cc_to_mtl_format('b3a8') -> 550. CoreVideo's
    // pixel format description has 32-bit wide RGB, then 8-bit alpha.
    // WebKit.GPU requests one texture at plane zero over both planes.
    if (desc.pixelFormat == 550 || (desc.pixelFormat == 551 && (IPAShimCapabilities & IPAShimWideColor))) {
        if (plane || planes != 2 || IOSurfaceGetPixelFormat(surface) != 'b3a8' ||
            desc.width > IOSurfaceGetWidthOfPlane(surface, 1) ||
            desc.height > IOSurfaceGetHeightOfPlane(surface, 1))
            unsupported("Metal RGB10A8_2P_XR10 requires both b3a8 planes");
        IPAMetalXRSurface layout = {
            (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, 0), IOSurfaceGetBytesPerRowOfPlane(surface, 0),
            (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, 1), IOSurfaceGetBytesPerRowOfPlane(surface, 1)};
        ipa_bridge(IPAMetalAttachXRSurface, texture.handle, (uintptr_t)&layout, sizeof layout);
        return (id)texture;
    }
    ipa_bridge(IPAMetalAttachSurface, texture.handle,
               (uintptr_t)(planes ? IOSurfaceGetBaseAddressOfPlane(surface, plane) : IOSurfaceGetBaseAddress(surface)),
               planes ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface));
    return (id)texture;
}
- (id<MTLTexture>)makeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap {
    return [self makeTexture:desc heap:heap offset:NSUIntegerMax];
}
- (id<MTLTexture>)placeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap offset:(NSUInteger)offset {
    if (offset == NSUIntegerMax) unsupported("MTLHeap texture offset NSUIntegerMax");
    return [self makeTexture:desc heap:heap offset:offset];
}
// offset NSUIntegerMax: wherever the heap (or the device without one) chooses.
- (id<MTLTexture>)makeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap offset:(NSUInteger)offset {
    return [self makeTexture:desc heap:heap offset:offset planar:NULL];
}
- (id<MTLTexture>)makeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap offset:(NSUInteger)offset
                     planar:(const IPAMetal420Surface *)planes {
    IPAMetalTextureDescriptor info = [self textureInfo:desc];
    IPAMetalTexture *texture = [IPAMetalTexture new];
    if (offset != NSUIntegerMax) {
        IPAMetalPlacedResource placed = {0, 0, info};
        texture.handle = ipa_bridge(IPAMetalPlaceResource, heap.handle, offset, (uintptr_t)&placed);
        texture.placed = YES;
        texture.placedOffset = offset;
    } else {
        const BOOL memoryless = desc.storageMode == MTLStorageModeMemoryless && !heap && !planes;
        if (memoryless) texture.handle = ipaTakeMemoryless(&info);
        if (!texture.handle)
            texture.handle = heap ? ipa_bridge(IPAMetalHeapTexture, heap.handle, (uintptr_t)&info, 0) :
                                    ipa_bridge(IPAMetalCreateTexture, (uintptr_t)&info, (uintptr_t)planes, planes ? sizeof(*planes) : 0);
        texture.memorylessWhole = memoryless;
        texture.memorylessInfo = info;
    }
    if (!texture.handle) {
        fprintf(stderr,"[Metal] texture creation failed size=%lux%lu usage=%lu\n",
                (unsigned long)desc.width,(unsigned long)desc.height,(unsigned long)desc.usage);
        return nil;
    }
    texture.heap = (id)heap;
    texture.device = (id)self;
    texture.width = desc.width;
    texture.height = desc.height;
    texture.depth = desc.depth;
    texture.arrayLength = desc.arrayLength;
    texture.mipmapLevelCount = desc.mipmapLevelCount;
    texture.sampleCount = desc.sampleCount;
    texture.textureType = desc.textureType;
    texture.resourceOptions = desc.resourceOptions;
    texture.swizzle = desc.swizzle;
    SEL writeSwizzle = @selector(writeSwizzleEnabled);
    texture.writeSwizzleEnabled = [desc respondsToSelector:writeSwizzle] && ((BOOL (*)(id, SEL))objc_msgSend)(desc, writeSwizzle);
    texture.usage = desc.usage;
    texture.pixelFormat = desc.pixelFormat;
    texture.storageMode = desc.storageMode;
    return (id)texture;
}
@end

// Whether -nextDrawable has a drawable now or within the given time.
// The composed windows: their picture goes to the host when it is drawn, with the time at which it shows. What the
// host still has to do for it does not make it late then.
void ipa_present_ahead(CAMetalLayer *layer) { stateOf(layer).ahead = YES; }
static BOOL drawableFree(CAMetalLayer *layer, CFTimeInterval wait, void (*wake)(void)) {
    IPAMetalLayerState *state;
    @synchronized (layer) { state = objc_getAssociatedObject(layer,&layerKey); }
    if (!state) return YES;
    const NSUInteger limit = layer.maximumDrawableCount;
    NSDate *deadline = nil;
    [state.available lock];
    while (!wake && state.outstanding >= limit) {
        if (!deadline) deadline = [NSDate dateWithTimeIntervalSinceNow:wait];
        if (![state.available waitUntilDate:deadline]) break;
    }
    const BOOL available = state.outstanding < limit;
    if (!available && wake) state->_onAvailable = wake;
    [state.available unlock];
    return available;
}
BOOL ipa_drawable_free(CAMetalLayer *layer, CFTimeInterval wait) {
    return drawableFree(layer,wait,NULL);
}
// Only for the display's single replay thread. Subscribe under the same
// lock as retire so that a slot cannot return between the test and the arm.
BOOL ipa_replay_drawable_free(CAMetalLayer *layer, void (*wake)(void)) {
    return drawableFree(layer,0,wake);
}

@interface CALayer (IPAMetalGeometry)
- (CGSize)size;
@end

static id<CAMetalDrawable> nextDrawable(CAMetalLayer *layer, SEL selector) {
    id<MTLDevice> device = layer.device;
    if (!device) return nil;
    if (![(id)device isKindOfClass:IPAMetalDevice.class]) unsupported("CAMetalLayer nextDrawable unbridged device");
    CGSize size = layer.drawableSize;
    // 21D61 QuartzCore 0x1894c6884..0x1894c68d4: once a device exists,
    // initialize an unset drawable extent from -size times contentsScale,
    // truncating each product (fcvtzu). The real setter publishes the same
    // dimensions and initialized bit (0x1894ec44c..0x1894ec494).
    if (size.width == 0 && size.height == 0) @synchronized (layer) {
        size = layer.drawableSize;
        if (size.width == 0 && size.height == 0) {
            CGSize points = layer.size;
            CGFloat scale = layer.contentsScale;
            CGSize pixels = CGSizeMake(trunc(points.width * scale), trunc(points.height * scale));
            if (!(pixels.width >= 1 && pixels.width <= 16384 &&
                  pixels.height >= 1 && pixels.height <= 16384)) return nil;
            layer.drawableSize = pixels;
            size = layer.drawableSize;
            if (getenv("IPA_DRAWABLE_TRACE"))
                fprintf(stderr, "[Metal] initial drawable %gx%g scale=%g pixels=%gx%g\n",
                        points.width, points.height, scale, size.width, size.height);
        }
    }
    if (size.width <= 0 || size.height <= 0) return nil;
    if (!isfinite(size.width) || !isfinite(size.height) || size.width > UINT32_MAX || size.height > UINT32_MAX)
        unsupported("CAMetalLayer drawableSize");
    IPAMetalLayerState *state = stateOf(layer);
    IPAMetalDrawable *drawable = [IPAMetalDrawable new];
    NSUInteger limit = layer.maximumDrawableCount;
    if (limit != 2 && limit != 3) unsupported("CAMetalLayer maximumDrawableCount");
    [state.available lock];
    if (state.outstanding >= limit) {
        NSDate *deadline = layer.allowsNextDrawableTimeout ? [NSDate dateWithTimeIntervalSinceNow:1.0] : nil;
        while (state.outstanding >= limit) {
            if (!deadline) [state.available wait];
            else if (![state.available waitUntilDate:deadline] && state.outstanding >= limit) {
                [state.available unlock];
                fprintf(stderr, "[Metal] nextDrawable timeout at %lu drawables %.3fx%.3f\n",
                        (unsigned long)limit, size.width, size.height);
                return nil;
            }
        }
    }
    ++state.outstanding;
    drawable.drawableID = state.nextID++; // MTLDrawable.h: per-layer sequence starts at zero
    [state.available unlock];
    drawable.state = state;
    drawable.layer = layer;
    // A pooled drawable already has the format and dimensions validated
    // by the 2D descriptor (21D61 Metal 0x187994ef4). Build one only on a miss.
    const MTLPixelFormat format = layer.pixelFormat;
    const NSUInteger width = (NSUInteger)size.width, height = (NSUInteger)size.height;
    MTLTextureUsage usage = MTLTextureUsageRenderTarget;
    if (!layer.framebufferOnly) usage |= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    IPAMetalTexture *texture = nil;
    [state.available lock];
    state->_poolWidth = width;
    state->_poolHeight = height;
    IPAMetalTexture *displayed = state.lastTexture, *composing = state.composing;
    for (NSUInteger i = state.idleTextures.count; i > 0; --i) {
        IPAMetalTexture *idle = state.idleTextures[i-1];
        if (idle.width != width || idle.height != height || idle.pixelFormat != format || idle.usage != usage) {
            [state discardTexture:idle];
            [state.idleTextures removeObjectAtIndex:i-1];
        } else if (idle != displayed && idle != composing && !atomic_load(&idle->_reads)) {
            texture = idle;
            [state.idleTextures removeObjectAtIndex:i-1];
            break;
        }
    }
    [state.available unlock];
    if (!texture) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                     width:width height:height mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = usage;
        texture = (id)[device newTextureWithDescriptor:desc];
    }
    drawable.texture = texture;
    // CAMetalLayer.h permits nil on allocation failure. Never hand out a
    // drawable with a nil texture or keep its slot reserved until a pool drains.
    if (!texture) {
        [state retire];
        drawable.state = nil;
        return nil;
    }
    drawable.pool = state;
    texture.framebufferOnly = layer.framebufferOnly;
    texture.drawable = YES;
    // Do not acquire a weak layer on the presentation thread. A pooled
    // texture can be acquired again with a different layer color space.
    if (wideFormat(format) && (IPAShimCapabilities & IPAShimWideColor)) {
        CGColorSpaceRef colors = layer.colorspace;
        CFStringRef name = colors ? CGColorSpaceGetName(colors) : NULL;
        uint64_t space = 0;
        if (name && (CFEqual(name, kCGColorSpaceDisplayP3) || CFEqual(name, kCGColorSpaceExtendedDisplayP3)))
            space = IPAMetalPresentP3;
        else if (name && CFEqual(name, kCGColorSpaceExtendedLinearDisplayP3))
            space = IPAMetalPresentP3 | IPAMetalPresentLinear;
        else if (name && (CFEqual(name, kCGColorSpaceLinearSRGB) || CFEqual(name, kCGColorSpaceExtendedLinearSRGB)))
            space = IPAMetalPresentLinear;
        else if (name) {
            // Introduced in iOS 15. The shim also links against iOS 14.
            static CFStringRef linearP3;
            static dispatch_once_t once;
            dispatch_once(&once, ^{
                const CFStringRef *symbol = dlsym(RTLD_DEFAULT, "kCGColorSpaceLinearDisplayP3");
                if (symbol) linearP3 = *symbol;
            });
            if (linearP3 && CFEqual(name, linearP3))
                space = IPAMetalPresentP3 | IPAMetalPresentLinear;
        }
        // Only wide drawables carry metadata. Neither the normal present
        // packet nor the timed present field changes, even on a new host.
        objc_setAssociatedObject(texture, &drawableSpaceKey, @(space), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        ipa_bridge(IPAMetalWideDrawable, texture.handle, space, 0);
    }
    drawable.device = device;
    return (id)drawable;
}

// The class the IOAcceleratorES service names (MetalPluginClassName). 21D61
// Metal takes it from this bundle image (-[NSBundle classNamed:]) and accepts
// it only as a subclass of _MTLDevice (0x1879dd31c..0x1879dd338), then sends
// objc_alloc and -initWithAcceleratorPort:. Allocation yields the device
// object itself, so no partially initialized _MTLDevice is created.
@interface _MTLDevice : NSObject
@end
@interface IPAMetalDriver : _MTLDevice
@end
@implementation IPAMetalDriver
+ (instancetype)allocWithZone:(struct _NSZone *)zone { return (id)[IPAMetalDevice allocWithZone:zone]; }
+ (instancetype)alloc { return (id)[IPAMetalDevice alloc]; }
@end

void ipa_install_metal_layer(void) {
    // 21D61 QuartzCore 0x1894c6794 obtains a display drawable; the caller
    // sends shimDrawable: at 0x1894c67a8. Keep the real CALayer and its setters.
    Method method = class_getInstanceMethod(CAMetalLayer.class, @selector(nextDrawable));
    if (!method) unsupported("-[CAMetalLayer nextDrawable]");
    method_setImplementation(method, (IMP)nextDrawable);
    class_addProtocol(IPAMetalDrawable.class, @protocol(CAMetalDrawable));
}

// The shim image is the executable of Metal's driver bundle for the virtual
// GPU (/System/Library/Extensions/IPAMetal.bundle; the runner publishes the
// IOAcceleratorES service naming it). Metal loads it and creates the device
// on its first device query, in any process (see IPAMetalDriver). The object
// classes declare their Metal protocols when the image loads, before any
// client can ask them with conformsToProtocol:.
void ipa_install_metal_driver(void) {
    Protocol *driverProtocol = objc_getProtocol("MTLDeviceSPI");
    if (!driverProtocol) unsupported("Metal driver protocol MTLDeviceSPI");
    class_addProtocol(IPAMetalDevice.class, driverProtocol);
    class_addProtocol(IPAMetalDevice.class, @protocol(MTLDevice));
    class_addProtocol(IPAMetalQueue.class, @protocol(MTLCommandQueue));
    class_addProtocol(IPAMetalCommandBuffer.class, @protocol(MTLCommandBuffer));
    class_addProtocol(IPAMetalTexture.class, @protocol(MTLTexture));
    class_addProtocol(IPAMetalBuffer.class, @protocol(MTLBuffer));
    class_addProtocol(IPAIndirectBuffer.class, @protocol(MTLIndirectCommandBuffer));
    class_addProtocol(IPAIndirectRender.class, @protocol(MTLIndirectRenderCommand));
    class_addProtocol(IPAIndirectCompute.class, @protocol(MTLIndirectComputeCommand));
    class_addProtocol(IPAMetalHeap.class, @protocol(MTLHeap));
    class_addProtocol(IPAMetalSampler.class, @protocol(MTLSamplerState));
    class_addProtocol(IPAMetalLibrary.class, @protocol(MTLLibrary));
    class_addProtocol(IPAMetalPipeline.class, @protocol(MTLRenderPipelineState));
    class_addProtocol(IPAMetalFunction.class, @protocol(MTLFunction));
    class_addProtocol(IPAMetalDepthStencil.class, @protocol(MTLDepthStencilState));
    class_addProtocol(IPAMetalBlitEncoder.class, @protocol(MTLBlitCommandEncoder));
    class_addProtocol(IPAMetalComputeEncoder.class, @protocol(MTLComputeCommandEncoder));
    class_addProtocol(IPAMetalComputePipeline.class, @protocol(MTLComputePipelineState));
    class_addProtocol(IPAMetalRenderEncoder.class, @protocol(MTLRenderCommandEncoder));
    class_addProtocol(IPAMetalBinaryArchive.class, @protocol(MTLBinaryArchive));
    class_addProtocol(IPAMetalFence.class, @protocol(MTLFence));
}
