#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <errno.h>
#include <os/lock.h>
#include <CommonCrypto/CommonDigest.h>
#include <time.h>
#include <math.h>
#import "metal_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
extern unsigned ipa_metal_apple_family(void); // DeviceIdentity.m
extern CFTimeInterval ipa_frame_duration(CFTimeInterval requested); // DisplayLink.m
extern NSData *ipa_metal_frontend_library(NSString *, MTLCompileOptions *, NSError **); // MetalFrontend.m
extern NSData *ipa_metal_gles_library(const void *, id, MTLFunctionType); // MetalFrontend.m
static void unsupported(const char *name) __attribute__((noreturn));
static void unsupported(const char *name) {
    ipa_bridge(2, (uintptr_t)name, 0, 0);
    __builtin_trap();
}
static BOOL binaryArchivesMiss(NSArray *archives, MTLPipelineOption options, NSError **error);

@interface IPAMetalObject : NSObject
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic, copy) NSString *label;
@end
@implementation IPAMetalObject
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
@end
@implementation IPAMetalResource
- (void)dealloc { if (_handle) ipa_bridge(IPAMetalRelease, _handle, 0, 0); }
- (void)makeAliasable {
    if (!_heap) unsupported("MTLResource makeAliasable without heap");
    ipa_bridge(IPAMetalMakeAliasable, _handle, 0, 0);
    _aliasable = YES;
}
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
// whether the GPU has finished the work submitted with the resource. Draw
// bindings are not tracked per resource here, so a resource counts as busy
// while any committed command buffer of the process has not retired.
static BOOL ipaSubmittedWorkRetired(void);
static void ipaWaitForSubmittedWork(void);
@implementation IPAMetalBuffer
// MTLResource.h allocatedSize. A shared client range without a D3D
// allocation owns only its bytes; placed and private buffers use the
// same D3D12 allocation layout as the heap allocator.
- (NSUInteger)allocatedSize {
    if (_contents && !_mapped && !self.heap) return _length;
    return [self.device heapBufferSizeAndAlignWithLength:_length options:_resourceOptions].size;
}
- (BOOL)isComplete { return ipaSubmittedWorkRetired(); }
- (void)waitUntilComplete { ipaWaitForSubmittedWork(); }
- (uint64_t)protectionOptions { return 0; } // no protected (DRM) resources
- (MTLStorageMode)storageMode { return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (void)dealloc {
    if (_clientMemory) { if (_deallocator) _deallocator(_contents, _length); }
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
@property(nonatomic, strong) id<MTLFunction> vertexFunction, fragmentFunction;
@end
@implementation IPAMetalPipeline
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
@property(nonatomic, strong) NSMutableDictionary<NSNumber *, NSArray *> *constantDeclarations; // by function index
@end
@interface IPAMetalFunction : IPAMetalObject
@property(nonatomic, strong) IPAMetalLibrary *library;
@property(nonatomic, copy) NSString *name;
@property(nonatomic) MTLFunctionType functionType;
@property(nonatomic) uint64_t handle;
@property(nonatomic, copy) NSArray *stageInterface;
// Declared resources from the translator (msl_to_hlsl.py "arguments"); nil
// for a function of a compiled library.
@property(nonatomic, copy) NSArray<NSDictionary *> *arguments;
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
// SPI bitCodeHash: 32 bytes, set for a function made from GL IR.
@property(nonatomic, strong) NSData *bitcodeDigest;
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial error:(NSError **)error;
// memory: 32 setThreadgroupMemoryLength:atIndex: lengths of a kernel, or NULL.
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory error:(NSError **)error;
// samples: rasterSampleCount of the pipeline of a fragment function.
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory samples:(NSUInteger)samples error:(NSError **)error;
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
// SPI (AppleMetalGLRenderer shader cache keys): a pointer to the 32-byte
// hash of the function's bitcode, the HASH tag of its metallib entry
// (MTLLibraryData) or the GL IR digest (newFunctionWithGLESIR).
- (const void *)bitCodeHash {
    @synchronized (self) {
        if (!_bitcodeDigest) {
            if (![_library isKindOfClass:IPAMetalBinaryLibrary.class])
                unsupported("MTLFunction bitCodeHash of a function compiled by the MSL translator");
            NSData *bytes = ((IPAMetalBinaryLibrary *)_library).bytes;
            const uint8_t *base = bytes.bytes;
            uint64_t list = 0, listSize = 0;
            uint32_t count = 0;
            if (bytes.length < 40) unsupported("MTLFunction bitCodeHash: metallib header");
            memcpy(&list, base + 24, 8);
            memcpy(&listSize, base + 32, 8);
            if (list > bytes.length || listSize > bytes.length - list || listSize < 4) unsupported("MTLFunction bitCodeHash: function list");
            memcpy(&count, base + list, 4);
            uint64_t at = list + 4, end = list + listSize;
            for (uint32_t i = 0; i < count && !_bitcodeDigest; ++i) {
                uint32_t length = 0;
                if (end - at < 4) unsupported("MTLFunction bitCodeHash: function entry");
                memcpy(&length, base + at, 4);
                if (length < 4 || length > end - at) unsupported("MTLFunction bitCodeHash: function entry");
                for (uint64_t tag = at + 4; i == _binaryIndex && tag + 6 <= at + length;) {
                    uint16_t size = 0;
                    memcpy(&size, base + tag + 4, 2);
                    if (!memcmp(base + tag, "ENDT", 4)) break;
                    if (tag + 6 + size > at + length) unsupported("MTLFunction bitCodeHash: function entry tag");
                    if (!memcmp(base + tag, "HASH", 4) && size == CC_SHA256_DIGEST_LENGTH)
                        _bitcodeDigest = [NSData dataWithBytes:base + tag + 6 length:size];
                    tag += 6 + size;
                }
                at += length;
            }
            if (!_bitcodeDigest) unsupported("MTLFunction bitCodeHash: no HASH for the function");
        }
        return _bitcodeDigest.bytes;
    }
}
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
    if (reflection) unsupported("MTLFunction newArgumentEncoderWithBufferIndex reflection");
    return [self newArgumentEncoderWithBufferIndex:index];
}
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial error:(NSError **)error {
    return [self translatedFor:vertex group:size partial:partial memory:NULL samples:1 error:error];
}
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory error:(NSError **)error {
    return [self translatedFor:vertex group:size partial:partial memory:memory samples:1 error:error];
}
- (IPAMetalFunction *)translatedFor:(IPAMetalFunction *)vertex group:(MTLSize)size partial:(BOOL)partial
                             memory:(const uint32_t *)memory samples:(NSUInteger)samples error:(NSError **)error {
    if (![_library isKindOfClass:IPAMetalBinaryLibrary.class]) return self;
    NSMutableArray *key = [NSMutableArray arrayWithArray:_functionType == MTLFunctionTypeKernel ?
        @[@(size.width),@(size.height),@(size.depth),@(partial)] : @[@(vertex.linkage)]];
    // A fragment function for a multisample pipeline reads its attachment per sample.
    if (samples > 1) [key addObjectsFromArray:@[@"samples",@(samples)]];
    // Each set of threadgroup memory lengths is a translation of its own.
    for (int i = 0; memory && i < 32; ++i) if (memory[i]) [key addObjectsFromArray:@[@(i),@(memory[i])]];
    @synchronized (self) {
        IPAMetalFunction *cached = _linkedFragments[key];
        if (cached) return cached;
        char text[512] = "";
        IPAMetalTranslation request = {.library=((IPAMetalBinaryLibrary *)_library).handle,.index=_binaryIndex,.vertex=vertex.handle,
            .threadgroup={(uint32_t)size.width,(uint32_t)size.height,(uint32_t)size.depth},.partial=partial,
            .error=(uintptr_t)text,.error_capacity=sizeof(text),
            .constants=(uintptr_t)_constants.bytes,.constants_length=_constants.length,.samples=(uint32_t)MAX(samples, 1)};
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
- (MTLPatchType)patchType { return MTLPatchTypeNone; } // Translator accepts only non-tessellated vertex/fragment stages.
- (NSInteger)patchControlPointCount { return -1; } // MTLLibrary.h: no count specified.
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
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        scalars = @{@"float":@(MTLDataTypeFloat), @"half":@(MTLDataTypeHalf), @"int":@(MTLDataTypeInt), @"uint":@(MTLDataTypeUInt),
                    @"short":@(MTLDataTypeShort), @"ushort":@(MTLDataTypeUShort), @"char":@(MTLDataTypeChar),
                    @"uchar":@(MTLDataTypeUChar), @"bool":@(MTLDataTypeBool), @"long":@(MTLDataTypeLong), @"ulong":@(MTLDataTypeULong)};
    });
    NSRegularExpression *pattern = [NSRegularExpression regularExpressionWithPattern:@"^([a-z]+?)([2-4])?(?:x([2-4]))?$" options:0 error:NULL];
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
        MTLDataType type = details ? MTLDataTypeStruct : namedDataType(m[@"type"]);
        if ([m[@"count"] unsignedIntegerValue]) {
            details = (__bridge_transfer id)((void *(*)(void *, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, id))objc_msgSend)(
                (__bridge_retained void *)[arrayClass alloc], arrayInit, [m[@"count"] unsignedIntegerValue], type, [m[@"size"] unsignedIntegerValue], 0, 0, details);
            type = MTLDataTypeArray;
        }
        [made addObject:(__bridge_transfer id)((void *(*)(void *, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, id))objc_msgSend)(
            (__bridge_retained void *)[memberClass alloc], memberInit, m[@"name"], [m[@"offset"] unsignedIntegerValue], type, 0, 0, 0, 0, 0, details)];
    }
    __unsafe_unretained id list[made.count ?: 1];
    for (NSUInteger i = 0; i < made.count; ++i) list[i] = made[i];
    return (__bridge_transfer id)((void *(*)(void *, SEL, __unsafe_unretained id *, NSUInteger))objc_msgSend)(
        (__bridge_retained void *)[structClass alloc], structInit, list, made.count);
}

@interface IPAMetalArgument : MTLArgument
@property(nonatomic, copy) NSDictionary *info;
@end
@implementation IPAMetalArgument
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
        self.bufferDataSize, NO, [info[@"constant"] boolValue]);
}
- (NSUInteger)threadgroupMemoryAlignment { unsupported("MTLArgument threadgroup memory"); }
- (NSUInteger)threadgroupMemoryDataSize { unsupported("MTLArgument threadgroup memory"); }
@end

// A function of a precompiled library reads its arguments from its AIR
// metadata (metal_air.cpp metal_function_arguments) the first time.
static NSArray<NSDictionary *> *declaredArguments(IPAMetalFunction *function) {
    @synchronized (function) {
        if (function.arguments) return function.arguments;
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
        function.arguments = arguments;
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
        [arguments addObject:argument];
    }
    return arguments;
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
- (NSArray *)vertexBindings { unsupported("MTLRenderPipelineReflection bindings"); }
- (NSArray *)fragmentBindings { unsupported("MTLRenderPipelineReflection bindings"); }
- (NSArray *)tileBindings { unsupported("MTLRenderPipelineReflection bindings"); }
- (NSArray *)objectBindings { unsupported("MTLRenderPipelineReflection bindings"); }
- (NSArray *)meshBindings { unsupported("MTLRenderPipelineReflection bindings"); }
@end

@interface IPAMetalComputeReflection : MTLComputePipelineReflection
@property(nonatomic, copy) NSArray<MTLArgument *> *list;
@end
@implementation IPAMetalComputeReflection
- (NSArray<MTLArgument *> *)arguments { return _list; }
- (NSArray *)bindings { unsupported("MTLComputePipelineReflection bindings"); }
@end
#pragma clang diagnostic pop

@interface IPAMetalComputePipeline : IPAMetalObject
@property(nonatomic, strong) IPAMetalFunction *kernel;
@property(nonatomic) NSUInteger maxTotalThreadsPerThreadgroup;
@property(nonatomic, strong) NSMutableDictionary<NSArray *, IPAMetalFunction *> *variants;
- (IPAMetalFunction *)variantForGroup:(MTLSize)size partial:(BOOL)partial memory:(const uint32_t *)memory;
@end
// Build with iOS 14 as the deployment target. Query selectors introduced
// in iOS 15 on the actual descriptor without compiler-rt version probing.
@protocol IPAComputeLibraryLists
- (NSArray *)preloadedLibraries;
- (NSArray *)privateFunctions;
@end
@implementation IPAMetalComputePipeline
- (NSUInteger)threadExecutionWidth { return ipa_bridge(IPAMetalComputeWidth,0,0,0); }
// Apple Feature Set Tables: Apple9 maximum 1024. The translator supports
// kernels without dynamic threadgroup memory; SM6.x limits a group to 1024.
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (IPAMetalFunction *)variantForGroup:(MTLSize)size partial:(BOOL)partial memory:(const uint32_t *)memory {
    if ([_kernel.library isKindOfClass:IPAMetalBinaryLibrary.class]) {
        NSError *error = nil;
        IPAMetalFunction *fn = [_kernel translatedFor:nil group:size partial:partial memory:memory error:&error];
        if (!fn) unsupported(error.localizedDescription.UTF8String);
        return fn;
    }
    for (int i = 0; i < 32; ++i)
        if (memory[i]) unsupported("threadgroup memory arguments of a kernel compiled from source");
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
- (NSArray<NSString *> *)externFunctionNames {
    NSMutableArray *names = [NSMutableArray new];
    for (NSString *name in self.functionNames) {
        id<MTLFunction> function = [self newFunctionWithName:name];
        if (function.functionType == 4) [names addObject:name];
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
        if (![entry[@"name"] isEqualToString:name] || ![entry[@"id"] unsignedLongLongValue]) continue;
        IPAMetalFunction *function = [IPAMetalFunction new];
        function.handle = [entry[@"id"] unsignedLongLongValue];
        function.functionType = [entry[@"type"] unsignedIntegerValue];
        function.stageInterface = entry[@"interface"];
        function.arguments = entry[@"arguments"];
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

@implementation IPAMetalBinaryLibrary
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
    uint64_t found = name ? ipa_bridge(IPAMetalFindFunction,_handle,(uintptr_t)name.UTF8String,0) : 0;
    if (!found) return nil;
    IPAMetalFunction *function = [IPAMetalFunction new];
    function.binaryIndex = (uint32_t)found - 1;
    function.functionType = found >> 32;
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
        NSMutableData *text = [NSMutableData dataWithLength:1024];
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

@interface IPAMetalTexture : IPAMetalAllocationObject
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
@property(nonatomic, strong) IPAMetalTexture *parentTexture;
@property(nonatomic) NSUInteger parentRelativeLevel, parentRelativeSlice;
@property(nonatomic, strong) id surfaceOwner;
- (IPAMetalTexture *)attachmentAtLevel:(NSUInteger)level slice:(NSUInteger)slice depthPlane:(NSUInteger)plane;
@end
static uint32_t packedSwizzle(MTLTextureSwizzleChannels s) {
    return (s.red | s.green << 8 | s.blue << 16 | (uint32_t)s.alpha << 24) ^ 0x05040302;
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
- (BOOL)isComplete { return ipaSubmittedWorkRetired(); }
- (void)waitUntilComplete { ipaWaitForSubmittedWork(); }
// SPI: 21D61 -[AGXTexture canGenerateMipmapLevels] (0x221e71e40) and the
// AGXG16PFamilyTexture override (0x221b1e728) both return NO.
- (BOOL)canGenerateMipmapLevels { return NO; }
- (BOOL)writeSwizzled {
    const MTLTextureSwizzleChannels identity = MTLTextureSwizzleChannelsDefault;
    return _writeSwizzleEnabled && memcmp(&_swizzle, &identity, sizeof identity);
}
- (id<MTLBuffer>)buffer { return nil; }
- (NSUInteger)bufferOffset { return 0; }
- (NSUInteger)bufferBytesPerRow { return 0; }
- (IOSurfaceRef)iosurface { return (__bridge IOSurfaceRef)(_surfaceOwner ?: (__bridge id)_parentTexture.iosurface); }
- (NSUInteger)iosurfacePlane { return 0; }
- (BOOL)isShareable { return NO; }
- (BOOL)isSparse { return NO; }
// _MTLResource protectionOptions: the protected-content (DRM) options of the
// resource. The virtual GPU makes no protected resources.
- (uint64_t)protectionOptions { return 0; }
- (BOOL)allowGPUOptimizedContents { return YES; }
// MTLTexture.h: what an argument buffer stores for the texture.
- (MTLResourceID)gpuResourceID API_AVAILABLE(ios(16.0)) { return (MTLResourceID){self.handle}; }
- (id<MTLResource>)rootResource { return nil; }
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (_resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift; }
// MTLTexture.h: a texture that shares the storage of this one.
- (IPAMetalTexture *)viewWithFormat:(MTLPixelFormat)format type:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
                              plane:(NSUInteger)plane swizzle:(MTLTextureSwizzleChannels)swizzle {
    BOOL cube = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    NSUInteger all = _arrayLength * (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray ? 6 : 1);
    if (!levels.length || levels.location >= _mipmapLevelCount || levels.length > _mipmapLevelCount - levels.location ||
        !slices.length || slices.location >= all || slices.length > all - slices.location || (cube && slices.length % 6))
        unsupported("MTLTexture newTextureView levels or slices");
    IPAMetalTexture *view = [IPAMetalTexture new];
    NSUInteger level = levels.location;
    view.width = MAX(1, _width >> level);
    view.height = MAX(1, _height >> level);
    view.depth = type == MTLTextureType3D ? MAX(1, _depth >> level) : 1;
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
    IPAMetalTextureView info = {{(uint32_t)type, (uint32_t)format, (uint32_t)view.width, (uint32_t)view.height, (uint32_t)view.depth,
        (uint32_t)levels.length, (uint32_t)view.arrayLength, (uint32_t)_sampleCount, (uint32_t)_usage, packedSwizzle(swizzle)},
        (uint32_t)level, (uint32_t)slices.location, (uint32_t)plane};
    view.handle = ipa_bridge(IPAMetalNewTextureView, self.handle, (uintptr_t)&info, 0);
    return view;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels
                                         slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle {
    IPAMetalTexture *view = [self viewWithFormat:format type:type levels:levels slices:slices plane:0 swizzle:swizzle];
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
// so it does not have to keep this object.
- (IPAMetalTexture *)attachmentAtLevel:(NSUInteger)level slice:(NSUInteger)slice depthPlane:(NSUInteger)plane {
    if (!level && !slice && !plane && (_textureType == MTLTextureType2D || _textureType == MTLTextureType2DMultisample)) return self;
    if (level > 31 || slice > UINT16_MAX || plane > UINT16_MAX || (plane && _textureType != MTLTextureType3D) ||
        (_textureType == MTLTextureType3D && plane >= MAX(1, _depth >> level)))
        unsupported("MTLRenderPassAttachmentDescriptor level, slice or depthPlane");
    NSNumber *key = @(level | slice << 8 | plane << 32);
    @synchronized (self) {
        IPAMetalTexture *view = _attachments[key];
        if (view) return view;
        view = [self viewWithFormat:_pixelFormat type:_sampleCount > 1 ? MTLTextureType2DMultisample : MTLTextureType2D
                             levels:NSMakeRange(level, 1) slices:NSMakeRange(slice, 1) plane:plane swizzle:MTLTextureSwizzleChannelsDefault];
        if (!_attachments) _attachments = [NSMutableDictionary new];
        _attachments[key] = view;
        return view;
    }
}
- (void)transfer:(uint64_t)op bytes:(uintptr_t)bytes region:(MTLRegion)r level:(NSUInteger)level
           slice:(NSUInteger)slice row:(NSUInteger)row image:(NSUInteger)image {
    if (self.storageMode != MTLStorageModeShared || self.framebufferOnly || self.sampleCount != 1)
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

@interface IPAMetalLayerState : IPAMetalResource
@property(nonatomic, strong) NSCondition *available;
@property(nonatomic) NSUInteger outstanding, nextID;
@property(nonatomic) CFTimeInterval lastPresentation, lastTarget;
@property(nonatomic, strong) NSMutableArray<IPAMetalTexture *> *idleTextures;
@property(atomic, strong) IPAMetalTexture *lastTexture, *composing;
@property(nonatomic, strong) id snapshot;
@property(nonatomic) BOOL redrawQueued;
@end
@implementation IPAMetalLayerState
- (void)retire {
    [_available lock];
    --_outstanding;
    [_available signal];
    [_available unlock];
}
@end

static char layerKey;
static BOOL managedPresentation;
static __weak CAMetalLayer *baseLayer;
extern void ipa_overlay_frame_changed(CALayer *layer);

// The host waits for the GPU in some of the calls below. They are made outside
// the lock, so that one layer does not hold up the others, and the texture that
// is read is kept out of the layer's pool until then.
static void presentBase(CAMetalLayer *layer) {
    IPAMetalLayerState *state = layer ? objc_getAssociatedObject(layer, &layerKey) : nil;
    IPAMetalTexture *texture;
    @synchronized (CAMetalLayer.class) { state.composing = texture = state.lastTexture; }
    if (!texture) return;
    ipa_bridge(IPAMetalPresent, state.handle, texture.handle, 0);
    @synchronized (CAMetalLayer.class) { if (state.composing == texture) state.composing = nil; }
}

// Window selection runs on the main thread, while other threads present.
BOOL ipa_select_metal_base(CAMetalLayer *layer) {
    @synchronized (CAMetalLayer.class) {
        managedPresentation = YES;
        if (baseLayer == layer) return NO;
        baseLayer = layer;
    }
    presentBase(layer);
    return YES;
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

id ipa_drawable_image(CAMetalLayer *layer) {
    @synchronized (CAMetalLayer.class) {
        IPAMetalLayerState *state = objc_getAssociatedObject(layer, &layerKey);
        IPAMetalTexture *texture = state.lastTexture;
        if (!texture || state.snapshot) return state.snapshot;
        BOOL bgra = texture.pixelFormat == MTLPixelFormatBGRA8Unorm || texture.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB;
        BOOL srgb = texture.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB || texture.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB;
        if (!bgra && texture.pixelFormat != MTLPixelFormatRGBA8Unorm && texture.pixelFormat != MTLPixelFormatRGBA8Unorm_sRGB)
            unsupported("upper CAMetalLayer drawable pixel format");
        NSUInteger row = texture.width * 4;
        NSMutableData *data = [NSMutableData dataWithLength:row * texture.height];
        IPAMetalReadRegion region = {0,0,(uint32_t)texture.width,(uint32_t)texture.height,(uintptr_t)data.mutableBytes,row};
        ipa_bridge(IPAMetalReadPixels, texture.handle, (uintptr_t)&region, 0);
        CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
        CGColorSpaceRef space = srgb ? CGColorSpaceCreateWithName(kCGColorSpaceSRGB) : CGColorSpaceCreateDeviceRGB();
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

BOOL ipa_can_present_overlay_texture(CAMetalLayer *layer) {
    @synchronized (CAMetalLayer.class) {
        IPAMetalLayerState *state = objc_getAssociatedObject(layer,&layerKey);
        IPAMetalTexture *texture = state.lastTexture;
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

@interface IPAMetalDrawable : IPAMetalObject
@property(nonatomic, strong) CAMetalLayer *layer;
@property(nonatomic, strong) IPAMetalTexture *texture;
@property(nonatomic, strong) IPAMetalLayerState *state, *pool;
@property(nonatomic) NSUInteger drawableID;
@property(atomic) CFTimeInterval presentedTime;
@end
@implementation IPAMetalDrawable {
    NSMutableArray<MTLDrawablePresentedHandler> *_presentedHandlers;
}
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)handler {
    @synchronized (self) {
        if (!_state || !handler) unsupported("MTLDrawable addPresentedHandler after present or nil callback");
        if (!_presentedHandlers) _presentedHandlers = [NSMutableArray new];
        [_presentedHandlers addObject:[handler copy]];
    }
}
- (void)presentAt:(CFTimeInterval)time relativeToPrevious:(BOOL)relative {
    if (!isfinite(time) || time < 0) unsupported("MTLDrawable presentation time or duration");
    NSArray *handlers;
    @synchronized (self) {
        if (!_state) unsupported("CAMetalDrawable present twice");
        @synchronized (_state) {
            // MTLCommandBuffer.h: minimum duration is measured from this
            // layer's preceding presentation, not from encode or commit.
            // With the frame rate limit removed, intervals are counted from the
            // time that frame was due, so that a late wakeup does not lengthen
            // every following one.
            CFTimeInterval previous = ipa_frame_duration(1) < 1 ? _state.lastTarget : _state.lastPresentation;
            CFTimeInterval deadline = relative ? (_state.lastPresentation ? previous + time : 0) : time;
            CFTimeInterval now = CACurrentMediaTime();
            _state.lastTarget = deadline > now - 0.002 ? deadline : now;
            CFTimeInterval remaining;
            while ((remaining = deadline - CACurrentMediaTime()) > 0) {
                double seconds = fmin(remaining, 3600.0);
                time_t whole = (time_t)seconds;
                struct timespec duration = {whole, (long)((seconds - whole) * 1e9)};
                if (nanosleep(&duration, NULL) && errno != EINTR) unsupported("MTLDrawable timed presentation sleep");
            }
            uint64_t bits;
            BOOL upper;
            CAMetalLayer *selected = nil;
            @synchronized (CAMetalLayer.class) { upper = managedPresentation && baseLayer != _layer; }
            bits = ipa_bridge(IPAMetalPresent, _state.handle, _texture.handle, upper);
            @synchronized (CAMetalLayer.class) {
                // The main thread selected another layer during the call.
                if (managedPresentation && (baseLayer == _layer) == upper) selected = baseLayer;
                // The layer shows its last drawable until the next one, also when
                // it was presented before the windows were first composed.
                _state.lastTexture = _texture;
                _state.snapshot = nil;
                if (upper && !_state.redrawQueued) {
                    IPAMetalLayerState *state = _state;
                    CAMetalLayer *layer = _layer;
                    state.redrawQueued = YES;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        @synchronized (CAMetalLayer.class) { state.redrawQueued = NO; }
                        ipa_overlay_frame_changed(layer);
                    });
                }
            }
            if (selected) presentBase(selected);
            CFTimeInterval presented;
            memcpy(&presented, &bits, sizeof(presented));
            self.presentedTime = _state.lastPresentation = presented;
        }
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
    if (pool.idleTextures.count < 3) [pool.idleTextures addObject:texture];
    [pool.available unlock];
}
@end

@class IPAMetalQueue;
@interface IPAMetalCommandBuffer : IPAMetalObject
@property(nonatomic, strong) IPAMetalQueue *commandQueue;
@property(atomic) MTLCommandBufferStatus status;
@property(nonatomic) BOOL encoding;
@property(nonatomic, strong) NSMutableArray<NSString *> *encoderGroups;
@property(nonatomic) BOOL retainedReferences, hasQueueSlot;
@property(nonatomic) MTLCommandBufferErrorOption errorOptions;
@property(nonatomic, readonly) CFTimeInterval kernelStartTime, kernelEndTime, GPUStartTime, GPUEndTime;
- (void)record:(IPAMetalCommand)command first:(id)first second:(id)second;
- (void)keepEncodingData:(id)data;
- (const IPAMetalDraw *)storeDraw:(const IPAMetalDraw *)draw;
- (void)recordDraw:(const IPAMetalDraw *)draw;
- (IPAMetalBuffer *)storeBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
- (void)recordMarker:(enum IPAMetalCommandKind)kind label:(NSString *)label;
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
- (void)attachColor:(IPAMetalTexture *)texture at:(NSUInteger)index;
- (void)flipPointCoordinates:(BOOL)flip;
- (void)invertY;
- (void)attachDepth:(IPAMetalTexture *)texture;
- (void)splitDepth:(IPAMetalTexture *)depth into:(IPAMetalTexture *)stencil;
@end
@implementation IPAMetalRenderEncoder {
    // A Depth32Float attachment drawn through a separate Stencil8 one (below).
    IPAMetalTexture *_splitDepth, *_splitStencil;
    IPAMetalDraw _draw;
    // Bound objects: per stage 31 buffers, 128 textures and 16 samplers (180
    // slots apart), then attachments from 400 and the depth state at 409.
    __strong id _objects[410];
    IPAMetalPipeline *_pipeline;
    BOOL _hasTarget;
    MTLStoreAction _stores[10];
    IPAMetalTexture *_resolveTextures[10];
    uint32_t _resolveLevels[10], _resolveSlices[10];
    BOOL _counting;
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
        if (i >= 8) unsupported("MTLRenderCommandEncoder multisample depth or stencil resolve");
        IPAMetalTexture *source = _objects[400+i], *target = _resolveTextures[i];
        if (!source || !target) unsupported("MTLRenderCommandEncoder missing multisample resolve attachment");
        IPAMetalCommand cmd = {.kind=IPAMetalResolveColor,
            .resolve={source.handle,target.handle,_resolveLevels[i],_resolveSlices[i]}};
        [self.owner record:cmd first:source second:target];
    }
    if (_splitDepth && _splitDepth.sampleCount != 1 && _stores[8] == MTLStoreActionStore)
        unsupported("MTLRenderCommandEncoder stores the depth of a multisample pass with a separate Stencil8 texture");
    if (_splitDepth && (_stores[8] == MTLStoreActionStore || _stores[8] == MTLStoreActionStoreAndMultisampleResolve))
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
- (instancetype)init {
    if ((self = [super init])) {
        _draw.viewport[5] = 1;
    }
    return self;
}
- (void)bindObject:(id)object at:(NSUInteger)slot {
    if (_objects[slot] == object) return;
    _objects[slot] = object;
    if (object) [self.owner keepEncodingData:object];
}
- (void)setTargetSize:(IPAMetalTexture *)texture {
    if (!_hasTarget) {
        _draw.viewport[2] = _draw.scissor[2] = (uint32_t)texture.width;
        _draw.viewport[3] = _draw.scissor[3] = (uint32_t)texture.height;
        _hasTarget = YES;
    }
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
- (void)attachColor:(IPAMetalTexture *)texture at:(NSUInteger)index {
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
        buffer.device != self.device || offset > buffer.length))) unsupported("MTLRenderCommandEncoder buffer binding");
    [self bindObject:buffer at:s*180 + i];
    _draw.stages[s].buffers[i] = (IPAMetalBufferBinding){buffer.handle,offset};
}
- (void)setVertexBuffer:(IPAMetalBuffer *)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:0]; }
- (void)setFragmentBuffer:(IPAMetalBuffer *)b offset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:b offset:o index:i stage:1]; }
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:_objects[i] offset:o index:i stage:0]; }
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { [self bindBuffer:_objects[180+i] offset:o index:i stage:1]; }
- (void)bindBytes:(const void *)bytes length:(NSUInteger)n index:(NSUInteger)i stage:(unsigned)s {
    if (!n || !bytes) unsupported("MTLRenderCommandEncoder setBytes length or address");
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
}
- (void)setVertexTexture:(IPAMetalTexture *)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:0]; }
- (void)setFragmentTexture:(IPAMetalTexture *)t atIndex:(NSUInteger)i { [self bindTexture:t index:i stage:1]; }
- (void)bindSampler:(IPAMetalSampler *)v index:(NSUInteger)i stage:(unsigned)s {
    if (!self.owner || i >= 16 || (v && (![v isKindOfClass:IPAMetalSampler.class] || v.device != self.device)))
        unsupported("MTLRenderCommandEncoder sampler binding");
    [self bindObject:v at:s*180 + 159 + i];
    _draw.stages[s].samplers[i] = v.handle;
}
- (void)setVertexSamplerState:(IPAMetalSampler *)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:0]; }
- (void)setFragmentSamplerState:(IPAMetalSampler *)s atIndex:(NSUInteger)i { [self bindSampler:s index:i stage:1]; }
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
    double values[] = {v.originX,v.originY,v.width,v.height,v.znear,v.zfar};
    if (_draw.y_invert) values[1] = _draw.y_invert - v.originY, values[3] = -v.height;
    memcpy(_draw.viewport, values, sizeof(values));
}
// MTLRenderCommandEncoder.h: count is at most maxViewportCount, which is 1
// here; a single viewport is setViewport:.
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (count != 1 || !viewports) unsupported("MTLRenderCommandEncoder more than one viewport");
    [self setViewport:viewports[0]];
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (count != 1 || !rects) unsupported("MTLRenderCommandEncoder more than one scissor rectangle");
    [self setScissorRect:rects[0]];
}
- (void)setScissorRect:(MTLScissorRect)r {
    if (r.x > INT32_MAX || r.y > INT32_MAX || r.width > INT32_MAX-r.x || r.height > INT32_MAX-r.y)
        unsupported("MTLRenderCommandEncoder scissor range");
    if (_draw.y_invert) {
        if (r.y + r.height > _draw.y_invert) unsupported("MTLRenderCommandEncoder scissor outside a yInvert target");
        r.y = _draw.y_invert - r.y - r.height;
    }
    _draw.scissor[0] = (uint32_t)r.x; _draw.scissor[1] = (uint32_t)r.y;
    _draw.scissor[2] = (uint32_t)r.width; _draw.scissor[3] = (uint32_t)r.height;
}
- (void)setDepthStencilState:(IPAMetalDepthStencil *)state {
    if (state && (![state isKindOfClass:IPAMetalDepthStencil.class] || state.device != self.device))
        unsupported("MTLRenderCommandEncoder depth stencil state");
    [self bindObject:state at:409];
    _draw.depth_state = state.handle;
}
- (void)setStencilReferenceValue:(uint32_t)value { _draw.stencil_ref = value; }
// D3D12 (before OMSetFrontAndBackStencilRef) has one reference for both faces.
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back {
    if (front != back) unsupported("MTLRenderCommandEncoder different front and back stencil reference values");
    _draw.stencil_ref = front;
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
- (void)recordPrimitive:(MTLPrimitiveType)p first:(NSUInteger)first count:(NSUInteger)count instances:(NSUInteger)instances
          baseInstance:(NSUInteger)base index:(IPAMetalBuffer *)indices type:(MTLIndexType)type
                offset:(NSUInteger)offset baseVertex:(NSInteger)vertex {
    _draw.indirect_buffer = _draw.indirect_offset = 0;
    if (!self.owner || !_pipeline || !_hasTarget || first > UINT32_MAX || count > UINT32_MAX ||
        instances > UINT32_MAX || base > UINT32_MAX || vertex < INT32_MIN || vertex > INT32_MAX ||
        p > MTLPrimitiveTypeTriangleStrip || (indices && (![indices isKindOfClass:IPAMetalBuffer.class] ||
        indices.device != self.device || type > MTLIndexTypeUInt32 || offset > indices.length ||
        count > (indices.length-offset)/(type == MTLIndexTypeUInt16 ? 2 : 4))))
        unsupported("MTLRenderCommandEncoder draw state or range");
    _draw.primitive = (uint32_t)p; _draw.first = (uint32_t)first; _draw.count = (uint32_t)count;
    _draw.instances = (uint32_t)instances; _draw.base_instance = (uint32_t)base;
    _draw.index_buffer = indices.handle; _draw.index_offset = offset;
    _draw.index_type = (uint32_t)type; _draw.base_vertex = (int32_t)vertex;
    if (indices) [self.owner keepEncodingData:indices];
    [self.owner recordDraw:[self.owner storeDraw:&_draw]];
}
- (void)recordIndirect:(MTLPrimitiveType)p index:(IPAMetalBuffer *)indices type:(MTLIndexType)type offset:(NSUInteger)offset
             arguments:(IPAMetalBuffer *)arguments at:(NSUInteger)at {
    NSUInteger size = indices ? sizeof(MTLDrawIndexedPrimitivesIndirectArguments) : sizeof(MTLDrawPrimitivesIndirectArguments);
    if (!self.owner || !_pipeline || !_hasTarget || p > MTLPrimitiveTypeTriangleStrip || ![arguments isKindOfClass:IPAMetalBuffer.class] ||
        arguments.device != self.device || at % 4 || at > arguments.length || size > arguments.length - at ||
        (indices && (![indices isKindOfClass:IPAMetalBuffer.class] || indices.device != self.device || type > MTLIndexTypeUInt32 || offset > indices.length)))
        unsupported("MTLRenderCommandEncoder indirect draw state or range");
    _draw.primitive = (uint32_t)p;
    _draw.first = _draw.count = _draw.instances = _draw.base_instance = 0;
    _draw.base_vertex = 0;
    _draw.index_buffer = indices.handle; _draw.index_offset = offset; _draw.index_type = (uint32_t)type;
    _draw.indirect_buffer = arguments.handle; _draw.indirect_offset = at;
    [self.owner keepEncodingData:arguments];
    if (indices) [self.owner keepEncodingData:indices];
    [self.owner recordDraw:[self.owner storeDraw:&_draw]];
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
        buffer.device != self.device || o > buffer.length))) unsupported("MTLComputeCommandEncoder buffer binding");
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
    if (!bytes || !n || n > 4096) unsupported("MTLComputeCommandEncoder setBytes size or address");
    id b = [self.device newBufferWithBytes:bytes length:n options:MTLResourceStorageModeShared];
    if (!b) unsupported("MTLComputeCommandEncoder setBytes allocation");
    [self.owner keepEncodingData:b];
    [self setBuffer:b offset:0 atIndex:i];
}
- (void)setTexture:(IPAMetalTexture *)texture atIndex:(NSUInteger)i {
    if (!self.owner || i >= 128 || (texture && (![texture isKindOfClass:IPAMetalTexture.class] ||
        texture.device != self.device))) unsupported("MTLComputeCommandEncoder texture binding");
    _objects[@(31+i)] = texture;
    _dispatch.bindings.textures[i] = texture.handle;
}
- (void)setSamplerState:(IPAMetalSampler *)sampler atIndex:(NSUInteger)i {
    if (!self.owner || i >= 16 || (sampler && (![sampler isKindOfClass:IPAMetalSampler.class] ||
        sampler.device != self.device))) unsupported("MTLComputeCommandEncoder sampler binding");
    _objects[@(159+i)] = sampler;
    _dispatch.bindings.samplers[i] = sampler.handle;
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
    [self recordDispatch:[_pipeline variantForGroup:group partial:partial memory:_threadgroupMemory]];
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
    [self recordDispatch:[_pipeline variantForGroup:group partial:NO memory:_threadgroupMemory]];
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
@end
@implementation IPAMetalQueue {
    NSMutableArray<IPAMetalBuffer *> *_byteBlocks;
    dispatch_queue_t _submissionQueue, _completionQueue; // as the client set them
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
static BOOL ipaSubmittedWorkRetired(void) {
    os_unfair_lock_lock(&submittedLock);
    const BOOL retired = !submitted.count;
    os_unfair_lock_unlock(&submittedLock);
    return retired;
}
@interface IPAMetalCommandBuffer (Retire)
- (void)waitUntilRetired;
@end
static void ipaWaitForSubmittedWork(void) {
    os_unfair_lock_lock(&submittedLock);
    NSArray<IPAMetalCommandBuffer *> *pending = submitted.allObjects;
    os_unfair_lock_unlock(&submittedLock);
    for (IPAMetalCommandBuffer *buffer in pending) [buffer waitUntilRetired];
}
@implementation IPAMetalCommandBuffer {
    NSMutableData *_commands;
    NSMutableArray *_resources;
    NSMutableArray<void (^)(void)> *_drawables;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers, *_completedHandlers;
    NSMutableArray<NSMutableData *> *_drawBlocks;
    NSUInteger _drawsInBlock;
    NSMutableArray<IPAMetalBuffer *> *_byteBlocks;
    NSUInteger _bytesInBlock;
    NSCondition *_finished;
    BOOL _scheduledHandlersDone, _completedHandlersDone;
    BOOL _retired; // the host retired the ticket (GPU done, downloads written)
    NSUInteger _groupDepth;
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
        _drawables = [NSMutableArray new];
        _scheduledHandlers = [NSMutableArray new];
        _completedHandlers = [NSMutableArray new];
        _finished = [NSCondition new];
    }
    return self;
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
- (void)recordDraw:(const IPAMetalDraw *)draw {
    IPAMetalCommand command = {.kind=IPAMetalRasterDraw,.draw_address=(uintptr_t)draw};
    [_commands appendBytes:&command length:sizeof(command)];
}
// Draw packets keep their address until the buffer has completed.
- (const IPAMetalDraw *)storeDraw:(const IPAMetalDraw *)draw {
    enum { drawsPerBlock = 32 };
    if (!_drawBlocks) _drawBlocks = [NSMutableArray new];
    if (!_drawBlocks.count || _drawsInBlock == drawsPerBlock) {
        [_drawBlocks addObject:[NSMutableData dataWithLength:drawsPerBlock * sizeof(IPAMetalDraw)]];
        _drawsInBlock = 0;
    }
    IPAMetalDraw *copy = (IPAMetalDraw *)_drawBlocks.lastObject.mutableBytes + _drawsInBlock++;
    *copy = *draw;
    return copy;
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
    ++_groupDepth;
}
- (void)popDebugGroup {
    if (self.status >= MTLCommandBufferStatusCommitted || !_groupDepth)
        unsupported("MTLCommandBuffer popDebugGroup state or empty stack");
    [self recordBufferGroup:IPAMetalEndGroup label:nil];
    --_groupDepth;
}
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
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    if (_encoding || _status >= MTLCommandBufferStatusCommitted)
        unsupported("MTLCommandBuffer blitCommandEncoder state");
    IPAMetalBlitEncoder *encoder = [IPAMetalBlitEncoder new];
    encoder.owner = self;
    encoder.device = self.device;
    _encoding = YES;
    return (id)encoder;
}
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    [self presentDrawable:drawable atTime:0];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time {
    if (self.status >= MTLCommandBufferStatusCommitted || ![(id)drawable isKindOfClass:IPAMetalDrawable.class])
        unsupported("MTLCommandBuffer presentDrawable state or drawable");
    [_drawables addObject:^{ [drawable presentAtTime:time]; }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    if (self.status >= MTLCommandBufferStatusCommitted || ![(id)drawable isKindOfClass:IPAMetalDrawable.class])
        unsupported("MTLCommandBuffer timed present state or drawable");
    [_drawables addObject:^{ [drawable presentAfterMinimumDuration:duration]; }];
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)pass {
    if (_encoding || _status >= MTLCommandBufferStatusCommitted)
        unsupported("MTLCommandBuffer renderCommandEncoderWithDescriptor state");
    if (!pass || pass.renderTargetArrayLength > 1) unsupported("MTLRenderPassDescriptor layered rendering");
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
    // (GL_DITHER, on by default) has no D3D12 counterpart; formats of eight or
    // more bits per channel are stored without it here (below).
    BOOL (^flag)(id, const char *) = ^BOOL(id object, const char *name) {
        SEL selector = sel_registerName(name);
        return [object respondsToSelector:selector] && ((BOOL (*)(id, SEL))objc_msgSend)(object, selector);
    };
    [encoder flipPointCoordinates:flag(pass, "pointCoordYFlipEnabled")];
    const BOOL dither = flag(pass, "isDitherEnabled");
    BOOL attached = NO, inverted = NO;
    // Metal allows separate depth and stencil textures; a D3D12 pass has one
    // depth/stencil view. A Stencil8 texture is stored with a depth plane
    // (host texture_format 253), so the pass draws there: the depth texture
    // is copied in for MTLLoadActionLoad and back for MTLStoreActionStore.
    const BOOL separate = pass.depthAttachment.texture && pass.stencilAttachment.texture &&
        pass.depthAttachment.texture != pass.stencilAttachment.texture;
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
            if (attached && flag(a, "yInvert") != inverted)
                unsupported("MTLRenderPassDescriptor colour attachments with and without yInvert");
            inverted = flag(a, "yInvert");
            attached = i < 8;
        }
        // MTLPixelFormat 40..43: B5G6R5, A1BGR5, ABGR4, BGR5A1.
        if (dither && i < 8 && texture.pixelFormat >= 40 && texture.pixelFormat <= 43)
            unsupported("MTLRenderPassDescriptor ditherEnabled with a packed 16-bit colour attachment");
        // SPI writeSwizzleEnabled (MTLTextureDescriptorInternal): writes go
        // through the swizzle too; D3D12 render target views do not swizzle.
        // A depth-only format stores one channel, red: a swizzle that keeps red
        // writes the same depth (AppleMetalGLRenderer gives GL depth textures
        // red, red, red, one).
        const MTLPixelFormat format = texture.pixelFormat;
        const BOOL depthOnly = format == MTLPixelFormatDepth16Unorm || format == MTLPixelFormatDepth32Float;
        if (texture.writeSwizzled && !(depthOnly && texture.swizzle.red == MTLTextureSwizzleRed)) {
            const MTLTextureSwizzleChannels s = texture.swizzle;
            char reason[160];
            snprintf(reason, sizeof reason, "render target with writeSwizzleEnabled, swizzle %u%u%u%u, format %lu",
                     s.red, s.green, s.blue, s.alpha, (unsigned long)texture.pixelFormat);
            unsupported(reason);
        }
        [encoder configureStore:a at:i];
        texture = [texture attachmentAtLevel:a.level slice:a.slice depthPlane:a.depthPlane];
        if (i < 8) {
            [encoder attachColor:texture at:i];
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
            combined = [stencil attachmentAtLevel:s.level slice:s.slice depthPlane:s.depthPlane];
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
    if (inverted) [encoder invertY];
    _encoding = YES;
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
- (void)commit {
    @synchronized (self.commandQueue) {
        if (_encoding || self.status >= MTLCommandBufferStatusCommitted) unsupported("MTLCommandBuffer commit state");
        while (_groupDepth) [self popDebugGroup];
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
            dispatch_async(self.commandQueue.submitter, ^{ @autoreleasepool { [next executeCommittedBuffer]; } });
        }
    }
}
- (void)executeCommittedBuffer {
    _kernelStartTime = CACurrentMediaTime();
    uint64_t ticket = ipa_bridge(IPAMetalSchedule, self.commandQueue.handle, (uintptr_t)_commands.bytes,
                                 _commands.length / sizeof(IPAMetalCommand));
    _kernelEndTime = CACurrentMediaTime();
    self.status = MTLCommandBufferStatusScheduled;
    for (MTLCommandBufferHandler handler in _scheduledHandlers) handler((id)self);
    [_scheduledHandlers removeAllObjects];
    [_finished lock];
    _scheduledHandlersDone = YES;
    [_finished broadcast];
    [_finished unlock];
    // The next buffer can be encoded while the GPU runs this one, unless it may
    // read shared memory that this one writes (its ticket has downloads): then
    // this submission waits for the GPU here. Only such tickets write guest
    // memory when retired, so retiring them ahead of earlier tickets keeps the
    // memory order. The wait cannot go through the completion queue: a client
    // completion queue may target the submission queue (QuartzCore).
    if (ticket & IPAMetalTicketWritesShared) [self retireTicket:ticket];
    dispatch_async(self.commandQueue.completer, ^{ @autoreleasepool { [self finishTicket:ticket]; } });
}
- (void)retireTicket:(uint64_t)ticket {
    CFTimeInterval times[2];
    ipa_bridge(IPAMetalComplete, ticket, (uintptr_t)times, 0);
    _GPUStartTime = times[0];
    _GPUEndTime = times[1];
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
- (void)finishTicket:(uint64_t)ticket {
    if (!_retired) [self retireTicket:ticket];
    if (_byteBlocks.count) [self.commandQueue returnByteBlocks:_byteBlocks];
    _byteBlocks = nil;
    for (void (^present)(void) in _drawables) present();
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
    for (MTLCommandBufferHandler handler in _completedHandlers) handler((id)self);
    [_completedHandlers removeAllObjects];
    [_resources removeAllObjects];
    [_drawables removeAllObjects];
    _drawBlocks = nil;
    [_finished lock];
    _completedHandlersDone = YES;
    [_finished broadcast];
    [_finished unlock];
}
- (void)dealloc { if (_hasQueueSlot) dispatch_semaphore_signal(_commandQueue.slots); }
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
@end

static void validateResourceOptions(MTLResourceOptions options) {
    MTLStorageMode storage = (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
    if ((storage != MTLStorageModeShared && storage != MTLStorageModePrivate) ||
        (options & ~(MTLResourceStorageModeMask | MTLResourceCPUCacheModeMask | MTLResourceHazardTrackingModeMask)) ||
        (options & MTLResourceCPUCacheModeMask) > MTLResourceCPUCacheModeWriteCombined ||
        (options & MTLResourceHazardTrackingModeMask) > MTLResourceHazardTrackingModeTracked)
        unsupported("Metal resource options");
}

@interface IPAMetalHeap : IPAMetalAllocationObject
@property(nonatomic) MTLResourceOptions resourceOptions;
@end
@implementation IPAMetalHeap
- (MTLHeapType)type { return MTLHeapTypeAutomatic; }
- (MTLStorageMode)storageMode { return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (_resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift; }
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
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    [self checkOptions:options];
    return [(IPAMetalDevice *)self.device makeBuffer:NULL length:length options:options heap:self];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    [self checkOptions:desc.resourceOptions];
    return [(IPAMetalDevice *)self.device makeTexture:desc heap:self];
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

@implementation IPAMetalDevice {
    dispatch_once_t _limitsOnce;
    NSString *_adapterName;
    NSUInteger _bufferLimit, _sharedBytes, _dedicatedBytes;
    uint64_t _registryID;
}
// The D3D12 adapter is created on first use. Devices in a non-graphics task
// can be registered with Metal without opening a D3D12 command queue.
- (void)loadAdapterInfo {
    dispatch_once(&_limitsOnce, ^{
        char name[512];
        _registryID = ipa_bridge(IPAMetalDeviceName, (uintptr_t)name, sizeof(name), 0);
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
// This cache carries no M2 driver, so its family string is not known here.
- (NSString *)vendorName { return @"Apple"; }
- (NSString *)familyName {
    if (ipa_metal_apple_family() != 1009) unsupported("MTLDevice familyName for the M2 iPad profile");
    return @"A17 Pro";
}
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
// Depth and stencil attachments are not resolved (endEncoding stops on that
// store action), as on GPUs without the feature.
- (BOOL)supportsMSAADepthResolve { return NO; }
- (BOOL)supportsMSAAStencilResolve { return NO; }
// What the encoders and translators implement: base vertex/instance (b0,
// space3), setDepthClipMode:, dispatchThreads: with partial groups,
// single-sample framebuffer fetch and cube array textures. Not implemented:
// layered render passes, more than one viewport, tessellation (no
// tessellation factor buffers), read-write cube arguments, vertex
// amplification, and vertex fetch at offsets the D3D12 input assembler rejects.
- (BOOL)supportsBaseVertexInstanceDrawing { return YES; }
- (BOOL)supportsDepthClipMode { return YES; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supportsProgrammableBlending { return YES; }
- (BOOL)supportsTextureCubeArray { return YES; }
- (BOOL)supportsLayeredRendering { return NO; }
- (NSUInteger)maxViewportCount { return 1; }
- (BOOL)supportsTessellation { return NO; }
- (NSUInteger)maxTessellationFactor { return 0; }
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
// 21D61 MTLAddDevice calls these driver hooks before inserting the device.
// Fixed dimensional limits are implemented by the getters below. Adapter
// memory limits are resolved lazily. The reference initWorkarounds is empty.
- (void)initLimits { }
- (void)initFeatureQueries { _appleFamily = ipa_metal_apple_family(); }
- (void)initWorkarounds { }
// The profile sets the hardware family ceiling. Feature-specific getters
// below still reflect restrictions of the implemented renderer.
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
// Apple GPUs have these; the implemented renderer does not: no tile shading
// (tile functions, imageblocks), and no extended-range XR10 pixel formats in
// the format table. Precompiled (AIR) functions translate SIMD-group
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
- (BOOL)supportsExtendedXR10Formats { return NO; }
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
// Use the host staging row-pitch requirement (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT).
- (NSUInteger)iosurfaceTextureAlignmentBytes { return 256; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 256; }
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
        if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL
            userInfo:@{NSLocalizedDescriptionKey:@"Render pipeline requires vertex and optional fragment functions"}];
        return nil;
    }
    if (d.alphaToOneEnabled || d.vertexFunction.patchType != MTLPatchTypeNone)
        unsupported("MTLRenderPipelineDescriptor alpha-to-one or patch function");
    if ([d respondsToSelector:@selector(vertexLinkedFunctions)] &&
        [d respondsToSelector:@selector(fragmentLinkedFunctions)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
        if (d.vertexLinkedFunctions.functions.count || d.fragmentLinkedFunctions.functions.count)
            unsupported("MTLRenderPipelineDescriptor linked functions");
#pragma clang diagnostic pop
    }
    IPAMetalPipelineInfo info = {};
    IPAMetalFunction *vertex = [(IPAMetalFunction *)d.vertexFunction translatedFor:nil group:MTLSizeMake(1,1,1) partial:NO error:error];
    if (!vertex) return nil;
    IPAMetalFunction *fragment = [(IPAMetalFunction *)d.fragmentFunction linkedTo:vertex samples:d.rasterSampleCount error:error];
    if (d.fragmentFunction && !fragment) return nil;
    info.vertex = vertex.handle;
    info.fragment = fragment.handle;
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
    pipeline.vertexFunction = d.vertexFunction;
    pipeline.fragmentFunction = (id)fragment;
    return (id)pipeline;
}
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(IPAMetalFunction *)fn error:(NSError **)error {
    if (![fn isKindOfClass:IPAMetalFunction.class] || fn.device != (id)self || fn.functionType != MTLFunctionTypeKernel) {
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
    MTLStageInputOutputDescriptor *inputs = desc.stageInputDescriptor;
    if (inputs) for (NSUInteger i = 0; i < 31; ++i)
        if (inputs.attributes[i].format != MTLAttributeFormatInvalid)
            unsupported("MTLComputePipelineDescriptor stage input attribute");
    if (desc.supportIndirectCommandBuffers) unsupported("MTLComputePipelineDescriptor indirect command buffers");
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
    if (url.fileURL) {
        NSFileHandle *file = [NSFileHandle fileHandleForReadingFromURL:url error:error];
        if (!file) return nil;
        uint64_t handle = ipa_bridge(IPAMetalOpenLibraryFile, file.fileDescriptor, 0, 0);
        [file closeFile];
        return [self libraryWithHandle:handle bytes:nil error:error];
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
    if (!binaryArchivesMiss(d.binaryArchives, options, error)) return nil;
    id<MTLRenderPipelineState> state = [self newRenderPipelineStateWithDescriptor:d error:error];
    if (state && arguments) {
        IPAMetalRenderReflection *result = [IPAMetalRenderReflection new];
        result.vertexList = reflectedArguments(d.vertexFunction);
        result.fragmentList = reflectedArguments(d.fragmentFunction);
        // The translation the pipeline made (cached by the function).
        IPAMetalFunction *vertex = [(IPAMetalFunction *)d.vertexFunction translatedFor:nil group:MTLSizeMake(1,1,1) partial:NO error:NULL];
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
    if (options.preserveInvariance) unsupported("MTLCompileOptions preserveInvariance");
    // A nil options object compiles with MTLCompileOptions' defaults.
    MTLCompileOptions *effective = options ?: [MTLCompileOptions new];
    // The device's own compiler makes AIR (MetalFrontend.m), which loads as a
    // precompiled library.
    if (!getenv("IPA_METAL_SOURCE_TRANSLATOR")) {
        NSData *compiled = ipa_metal_frontend_library(source, effective, error);
        return compiled ? [self libraryWithBytes:compiled error:error] : nil;
    }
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
    if (!d || !d.normalizedCoordinates) unsupported("MTLSamplerDescriptor unnormalized coordinates");
    if (d.supportArgumentBuffers) unsupported("MTLSamplerDescriptor supportArgumentBuffers");
    IPAMetalSamplerInfo info = {(uint32_t)d.minFilter, (uint32_t)d.magFilter, (uint32_t)d.mipFilter,
        (uint32_t)d.maxAnisotropy, {(uint32_t)d.sAddressMode, (uint32_t)d.tAddressMode, (uint32_t)d.rAddressMode},
        (uint32_t)d.borderColor, (uint32_t)d.compareFunction, d.lodMinClamp, d.lodMaxClamp};
    IPAMetalSampler *state = [IPAMetalSampler new];
    state.handle = ipa_bridge(IPAMetalNewSampler, (uintptr_t)&info, 0, 0);
    state.descriptor = info;
    state.device = (id)self;
    state.label = d.label;
    return (id)state;
}
- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d {
    if (!d) unsupported("MTLDepthStencilDescriptor nil");
    IPAMetalDepthInfo info = {(uint32_t)d.depthCompareFunction, d.depthWriteEnabled,
        stencilFace(d.frontFaceStencil), stencilFace(d.backFaceStencil)};
    IPAMetalDepthStencil *state = [IPAMetalDepthStencil new];
    state.handle = ipa_bridge(IPAMetalNewDepthStencil, (uintptr_t)&info, 0, 0);
    state.device = (id)self;
    state.label = d.label;
    return (id)state;
}
- (id<MTLBuffer>)makeBuffer:(const void *)initial length:(NSUInteger)length options:(MTLResourceOptions)options heap:(IPAMetalHeap *)heap {
    MTLStorageMode storage = (options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift;
    validateResourceOptions(options);
    if (!length || length > self.maxBufferLength) return nil;
    IPAMetalBuffer *buffer = [IPAMetalBuffer new];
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
        void *contents = calloc(1, length);
        if (!contents) return nil;
        buffer.contents = contents;
        if (initial) memcpy(contents, initial, length);
    }
    if (!buffer.handle) buffer.handle = heap ? ipa_bridge(IPAMetalHeapBuffer, heap.handle, length, (uintptr_t)buffer.contents) :
                           ipa_bridge(IPAMetalNewBuffer, length, (uintptr_t)buffer.contents, (uintptr_t)initial);
    if (!buffer.handle) return nil;
    buffer.device = (id)self;
    buffer.heap = (id)heap;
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
// MTLDevice.h: the buffer uses the client's page-aligned memory in place. A
// shared buffer here is that guest memory, uploaded to the GPU when commands
// that read it are committed and written back when GPU writes complete.
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *pointer, NSUInteger length))deallocator {
    validateResourceOptions(options);
    if ((options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift != MTLStorageModeShared)
        unsupported("MTLDevice newBufferWithBytesNoCopy storage mode other than shared");
    if (!pointer || ((uintptr_t)pointer & (getpagesize() - 1)))
        unsupported("MTLDevice newBufferWithBytesNoCopy pointer that is not page aligned");
    if (!length || length > self.maxBufferLength) return nil;
    IPAMetalBuffer *buffer = [IPAMetalBuffer new];
    buffer.handle = ipa_bridge(IPAMetalNewBuffer, length, (uintptr_t)pointer, 0);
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
    if (!desc || desc.type != MTLHeapTypeAutomatic) unsupported("MTLHeapDescriptor type (placement/sparse)");
    validateResourceOptions(desc.resourceOptions);
    IPAMetalHeap *heap = [IPAMetalHeap new];
    heap.handle = ipa_bridge(IPAMetalNewHeap, desc.size, 0, 0);
    if (!heap.handle) return nil;
    heap.device = (id)self;
    heap.resourceOptions = desc.resourceOptions;
    return (id)heap;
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
// MTLDevice.h: the IOSurface is the storage, not an initial image copy.
// Retain it until all texture references have gone away; the host synchronizes
// CPU pixels at submission and GPU writes before command-buffer completion.
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane {
    if (!surface || plane || IOSurfaceGetPlaneCount(surface) || desc.textureType != MTLTextureType2D ||
        desc.mipmapLevelCount != 1 || desc.arrayLength != 1 || desc.sampleCount != 1 ||
        desc.width > IOSurfaceGetWidth(surface) || desc.height > IOSurfaceGetHeight(surface) ||
        desc.storageMode == MTLStorageModeMemoryless)
        unsupported([[NSString stringWithFormat:@"Metal IOSurface texture plane=%lu count=%lu type=%lu size=%lux%lu surface=%lux%lu levels=%lu arrays=%lu samples=%lu storage=%lu",
            (unsigned long)plane, (unsigned long)(surface ? IOSurfaceGetPlaneCount(surface) : 0),
            (unsigned long)desc.textureType, (unsigned long)desc.width, (unsigned long)desc.height,
            (unsigned long)(surface ? IOSurfaceGetWidth(surface) : 0), (unsigned long)(surface ? IOSurfaceGetHeight(surface) : 0),
            (unsigned long)desc.mipmapLevelCount, (unsigned long)desc.arrayLength, (unsigned long)desc.sampleCount,
            (unsigned long)desc.storageMode] UTF8String]);
    IPAMetalTexture *texture = (id)[self makeTexture:desc heap:nil];
    if (!texture) return nil;
    texture.surfaceOwner = (__bridge id)surface;
    ipa_bridge(IPAMetalAttachSurface, texture.handle, (uintptr_t)IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface));
    return (id)texture;
}
- (id<MTLTexture>)makeTexture:(MTLTextureDescriptor *)desc heap:(IPAMetalHeap *)heap {
    IPAMetalTextureDescriptor info = [self textureInfo:desc];
    IPAMetalTexture *texture = [IPAMetalTexture new];
    texture.handle = heap ? ipa_bridge(IPAMetalHeapTexture, heap.handle, (uintptr_t)&info, 0) :
                            ipa_bridge(IPAMetalCreateTexture, (uintptr_t)&info, 0, 0);
    if (!texture.handle) return nil;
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
    SEL writeSwizzle = sel_registerName("writeSwizzleEnabled");
    texture.writeSwizzleEnabled = [desc respondsToSelector:writeSwizzle] && ((BOOL (*)(id, SEL))objc_msgSend)(desc, writeSwizzle);
    texture.usage = desc.usage;
    texture.pixelFormat = desc.pixelFormat;
    texture.storageMode = desc.storageMode;
    return (id)texture;
}
@end

static id<CAMetalDrawable> nextDrawable(CAMetalLayer *layer, SEL selector) {
    id<MTLDevice> device = layer.device;
    if (!device) return nil;
    if (![(id)device isKindOfClass:IPAMetalDevice.class]) unsupported("CAMetalLayer nextDrawable unbridged device");
    CGSize size = layer.drawableSize;
    if (size.width <= 0 || size.height <= 0) return nil;
    if (!isfinite(size.width) || !isfinite(size.height) || size.width > UINT32_MAX || size.height > UINT32_MAX)
        unsupported("CAMetalLayer drawableSize");
    IPAMetalLayerState *state;
    @synchronized (layer) {
        state = objc_getAssociatedObject(layer, &layerKey);
        if (!state) {
            state = [IPAMetalLayerState new];
            state.handle = ipa_bridge(IPAMetalNewLayer, 0, 0, 0);
            state.available = [NSCondition new];
            objc_setAssociatedObject(layer, &layerKey, state, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
    }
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
                return nil;
            }
        }
    }
    ++state.outstanding;
    drawable.drawableID = ++state.nextID;
    [state.available unlock];
    drawable.state = state;
    drawable.layer = layer;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:layer.pixelFormat
                                 width:(NSUInteger)size.width height:(NSUInteger)size.height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget;
    if (!layer.framebufferOnly) desc.usage |= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    IPAMetalTexture *texture = nil;
    [state.available lock];
    IPAMetalTexture *displayed = state.lastTexture, *composing = state.composing;
    for (NSUInteger i = state.idleTextures.count; i > 0; --i) {
        IPAMetalTexture *idle = state.idleTextures[i-1];
        if (idle.width != desc.width || idle.height != desc.height || idle.pixelFormat != desc.pixelFormat || idle.usage != desc.usage) {
            [state.idleTextures removeObjectAtIndex:i-1];
        } else if (idle != displayed && idle != composing) {
            texture = idle;
            [state.idleTextures removeObjectAtIndex:i-1];
            break;
        }
    }
    [state.available unlock];
    drawable.texture = texture ?: (id)[device newTextureWithDescriptor:desc];
    drawable.pool = state;
    drawable.texture.framebufferOnly = layer.framebufferOnly;
    drawable.texture.drawable = YES;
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
