// The device's own Metal compiler frontend, in process.
//
// 21D61 Metal.framework compiles source either through MTLCompilerService or,
// with MonolithicCompilerConnection (0x187a77c50, BuildRequestInternal
// 0x187a77e20), in process: CompilerPluginInterface (0x187a78718) dlopens
// MTLCompiler.framework and calls MTLCodeGenServiceCreate() and
// MTLCodeGenServiceBuildRequest(service, plugin -1, type, bytes, length,
// ^(status, data, length, log)). This file does the same, with the request
// that MTLLibraryBuilder::newLibraryWithSource (0x187aa8058..0x187aa9448)
// builds, and turns the AIR modules of the reply into a metallib that the
// device's precompiled-library path (AIR -> DXIL) loads.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <os/lock.h>
#include <string.h>

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
static void unsupported(NSString *what) __attribute__((noreturn));
static void unsupported(NSString *what) {
    ipa_bridge(2, (uintptr_t)[@"Metal frontend: " stringByAppendingString:what].UTF8String, 0, 0);
    __builtin_trap();
}

typedef void (^IPAFrontendReply)(uint32_t status, const void *data, size_t length, const char *log);
typedef void *(*IPAServiceCreate)(void);
typedef void (*IPAServiceBuild)(void *, int, uint32_t, const void *, size_t, IPAFrontendReply);

// The option string, in MTLLibraryBuilder's order (0x187aa8e18..0x187aa9378):
// -D macros, math mode, threadgroup limit, -Os, -std, the driver mode and the
// working directory. Options this code cannot express stop the process.
// The guest system is 21D61 (iOS 17.3), newer than every property used here.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
static NSString *compilerOptions(MTLCompileOptions *options) {
    if (options.libraryType != MTLLibraryTypeExecutable) unsupported(@"MTLCompileOptions libraryType");
    if (options.libraries.count) unsupported(@"MTLCompileOptions libraries");
    if (options.installName) unsupported(@"MTLCompileOptions installName");
    if (options.preserveInvariance) unsupported(@"MTLCompileOptions preserveInvariance");
    if (options.allowReferencingUndefinedSymbols)
        unsupported(@"MTLCompileOptions allowReferencingUndefinedSymbols");
    NSMutableString *line = [NSMutableString string];
    for (NSString *name in options.preprocessorMacros) {
        id value = options.preprocessorMacros[name];
        NSString *text = [value isKindOfClass:NSNumber.class] ? [value stringValue] :
                         [value isKindOfClass:NSString.class] ? value : nil;
        if (![name isKindOfClass:NSString.class] || !text) unsupported(@"MTLCompileOptions preprocessor macro value");
        [line appendFormat:@"-D%@=%@ ", name, text];
    }
    [line appendString:options.fastMathEnabled ? @"-ffast-math " : @"-fno-fast-math "];
    if (options.maxTotalThreadsPerThreadgroup)
        [line appendFormat:@"-fmax-total-threads-per-threadgroup=%lu ", (unsigned long)options.maxTotalThreadsPerThreadgroup];
    if (options.optimizationLevel == MTLLibraryOptimizationLevelSize) [line appendString:@"-Os "];
    const unsigned version = (unsigned)options.languageVersion, major = version >> 16, minor = version & 0xffff;
    [line appendFormat:major > 2 ? @"-std=metal%u.%u " : @"-std=ios-metal%u.%u ", major, minor];
    [line appendString:@"--driver-mode=metal -x metal "];
    NSString *directory = NSBundle.mainBundle.resourcePath;
    if (!directory) unsupported(@"main bundle resource path for -working-directory");
    [line appendFormat:@"-working-directory \"%@\" ", directory];
    return line;
}
#pragma clang diagnostic pop

static NSData *requestBytes(NSString *source, NSString *options) {
    NSData *text = [source dataUsingEncoding:NSUTF8StringEncoding], *flags = [options dataUsingEncoding:NSUTF8StringEncoding];
    const uint32_t sourceSize = (uint32_t)text.length + 1, optionSize = (uint32_t)flags.length + 1;
    const size_t optionsAt = (0x10 + sourceSize + 3) & ~(size_t)3;
    NSMutableData *request = [NSMutableData dataWithLength:optionsAt + optionSize];
    uint8_t *bytes = request.mutableBytes;
    // Header: source size, linked-library bytes, option size, flags.
    const uint32_t header[4] = {sourceSize, 0, optionSize, 0};
    memcpy(bytes, header, sizeof header);
    memcpy(bytes + 0x10, text.bytes, text.length);
    memcpy(bytes + optionsAt, flags.bytes, flags.length);
    return request;
}

static void put32(NSMutableData *d, uint32_t v) { [d appendBytes:&v length:4]; }
static void put64(NSMutableData *d, uint64_t v) { [d appendBytes:&v length:8]; }
static void putTag(NSMutableData *d, const char tag[4], const void *data, uint16_t length) {
    [d appendBytes:tag length:4];
    [d appendBytes:&length length:2];
    [d appendBytes:data length:length];
}

// Reply: a 0x68-byte header of (offset, size) pairs; at 0x10 the function
// table, at 0x28 the AIR modules. Table: two version pairs, a u32 count, then
// per function u32 type (0 vertex, 1 fragment, 2 kernel), u32 0, u64, u64
// offset of the module in the AIR section, u32 0xfc and the NUL-terminated
// name. Each module is a u32 length and a bitcode-wrapped AIR module.
// One function of a metallib: NAME, TYPE (MTLFunctionType - 1), HASH (SHA-256
// of the module), MDSZ, OFFT (module offset in the code section) and ENDT.
static void appendFunction(NSMutableData *entries, NSMutableData *modules, const char *name, size_t nameLength,
                           uint8_t stage, const uint8_t *module, uint32_t size) {
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(module, size, hash);
    NSMutableData *entry = [NSMutableData data];
    putTag(entry, "NAME", name, (uint16_t)(nameLength + 1));
    putTag(entry, "TYPE", &stage, 1);
    putTag(entry, "HASH", hash, sizeof hash);
    const uint64_t moduleSize = size;
    putTag(entry, "MDSZ", &moduleSize, 8);
    const uint64_t offsets[3] = {0, 0, modules.length};
    putTag(entry, "OFFT", offsets, sizeof offsets);
    [entry appendBytes:"ENDT" length:4];
    put32(entries, (uint32_t)entry.length + 4);
    [entries appendData:entry];
    [modules appendBytes:module length:size];
}
static NSData *metallib(NSData *entries, NSData *modules, uint32_t count);

static NSData *metallibFromReply(const uint8_t *reply, size_t length) {
    uint32_t table[4];
    if (length < 0x68) unsupported(@"reply header");
    memcpy(&table[0], reply + 0x10, 8);
    memcpy(&table[2], reply + 0x28, 8);
    const uint32_t infoAt = table[0], infoSize = table[1], codeAt = table[2], codeSize = table[3];
    if (infoAt > length || infoSize > length - infoAt || infoSize < 12 || codeAt > length || codeSize > length - codeAt)
        unsupported(@"reply section ranges");
    const uint8_t *info = reply + infoAt, *code = reply + codeAt;
    uint32_t count;
    memcpy(&count, info + 8, 4);
    NSMutableData *entries = [NSMutableData data], *modules = [NSMutableData data];
    size_t at = 12;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t type, zero, marker;
        uint64_t offset;
        if (at + 28 > infoSize) unsupported(@"reply function table");
        memcpy(&type, info + at, 4);
        memcpy(&zero, info + at + 4, 4);
        memcpy(&offset, info + at + 16, 8);
        memcpy(&marker, info + at + 24, 4);
        const char *name = (const char *)info + at + 28;
        const size_t nameLength = strnlen(name, infoSize - at - 28);
        if (at + 28 + nameLength >= infoSize) unsupported(@"reply function name");
        if (type > 2 || zero || marker != 0xfc)
            unsupported([NSString stringWithFormat:@"function %s: type %u, fields %u %#x", name, type, zero, marker]);
        at += 28 + nameLength + 1;
        uint32_t size, wrapper;
        if (offset > codeSize || codeSize - offset < 8) unsupported(@"reply module offset");
        memcpy(&size, code + offset, 4);
        memcpy(&wrapper, code + offset + 4, 4);
        if (size > codeSize - offset - 4 || wrapper != 0x0b17c0de) unsupported(@"reply module");
        appendFunction(entries, modules, name, nameLength, (uint8_t)type, code + offset + 4, size);
    }
    return metallib(entries, modules, count);
}

// MTLB header: file size, then (offset, size) of the function list, public
// and private metadata (none) and the AIR modules.
static NSData *metallib(NSData *entries, NSData *modules, uint32_t count) {
    const uint64_t list = 88, code_ = list + 4 + entries.length;
    NSMutableData *library = [NSMutableData dataWithBytes:"MTLB" length:4];
    [library increaseLengthBy:12];
    put64(library, code_ + modules.length);
    put64(library, list); put64(library, entries.length);
    put64(library, code_); put64(library, 0);
    put64(library, code_); put64(library, 0);
    put64(library, code_); put64(library, modules.length);
    put32(library, count);
    [library appendData:entries];
    [library appendData:modules];
    return library;
}

// OpenGL ES shaders. AppleMetalGLRenderer hands -[MTLDevice
// newFunctionWithGLESIR:inputsDescription:functionType:] the GL IR that
// libGLProgrammability made (a u32 length, then the module); 21D61 Metal keeps
// it as MTLLibraryDataWithGLIR (_newFunctionWithGLIR 0x187aa40e8, function
// "#main") and the compiler service turns it into AIR in
// MTLCompilerObject::readModuleFromBinaryRequest (0x1c763a804):
// moduleFromOpenGLBitcode(gles, context, ir, length, inputs, length, &error,
// &errorLength), a branch to OGLCodeGenService::GenerateIR. The result is an
// AIR module with !air.vertex or !air.fragment, which the precompiled-library
// path translates. Neither function is exported: the entry is found at its
// 21D61 distance from MTLCodeGenServiceBuildRequest, and its instructions are
// checked before the call.
typedef void *(*IPAModuleFromGL)(bool, void *, const void *, size_t, const void *, size_t, void **, size_t *);
NSData *ipa_metal_gles_library(const void *ir, id inputs, MTLFunctionType type) {
    static IPAModuleFromGL fromGL;
    static void *(*contextCreate)(void);
    static void (*contextDispose)(void *);
    static void *(*writeBitcode)(void *);
    static const uint8_t *(*bufferStart)(void *);
    static size_t (*bufferSize)(void *);
    static void (*disposeBuffer)(void *), (*disposeModule)(void *);
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *compiler = dlopen("/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler", RTLD_NOW);
        void *llvm = dlopen("/usr/lib/libLLVM.dylib", RTLD_NOW);
        const uint8_t *anchor = compiler ? dlsym(compiler, "MTLCodeGenServiceBuildRequest") : NULL;
        if (!anchor || !llvm) unsupported(@"MTLCompiler.framework or libLLVM for GLES IR");
        // 0x1c7695bc0 - 0x1c76359dc: "b GenerateIR" (0x1c7695a44), which starts with pacibsp.
        const uint32_t *entry = (const uint32_t *)(anchor + 0x601e4);
        if (entry[0] != 0x17ffffa1u || *(const uint32_t *)((const uint8_t *)entry - 0x17c) != 0xd503237fu)
            unsupported(@"21D61 MTLCompiler moduleFromOpenGLBitcode not at its known place");
        fromGL = (IPAModuleFromGL)entry;
        contextCreate = dlsym(llvm, "LLVMContextCreate");
        contextDispose = dlsym(llvm, "LLVMContextDispose");
        writeBitcode = dlsym(llvm, "LLVMWriteBitcodeToMemoryBuffer");
        bufferStart = dlsym(llvm, "LLVMGetBufferStart");
        bufferSize = dlsym(llvm, "LLVMGetBufferSize");
        disposeBuffer = dlsym(llvm, "LLVMDisposeMemoryBuffer");
        disposeModule = dlsym(llvm, "LLVMDisposeModule");
        if (!contextCreate || !contextDispose || !writeBitcode || !bufferStart || !bufferSize || !disposeBuffer || !disposeModule)
            unsupported(@"libLLVM C API for GLES IR");
    });
    if (type != MTLFunctionTypeVertex && type != MTLFunctionTypeFragment)
        unsupported([NSString stringWithFormat:@"GLES IR function type %lu", (unsigned long)type]);
    if (inputs && ![inputs isKindOfClass:NSData.class])
        unsupported([@"GLES IR inputsDescription of class " stringByAppendingString:NSStringFromClass([inputs class])]);
    uint32_t length;
    memcpy(&length, ir, 4);
    NSData *description = inputs;
    os_unfair_lock_lock(&lock);
    void *context = contextCreate();
    void *message = NULL;
    size_t messageLength = 0;
    void *module = fromGL(true, context, (const uint8_t *)ir + 4, length, description.bytes, description.length,
                          &message, &messageLength);
    NSData *library = nil;
    if (module) {
        void *buffer = writeBitcode(module);
        const uint8_t *bytes = bufferStart(buffer);
        const size_t size = bufferSize(buffer);
        uint32_t wrapper = 0;
        if (size >= 4) memcpy(&wrapper, bytes, 4);
        if (wrapper == 0x0b17c0de && size <= UINT32_MAX) {
            NSMutableData *entries = [NSMutableData data], *modules = [NSMutableData data];
            appendFunction(entries, modules, "#main", 5, (uint8_t)(type - 1), bytes, (uint32_t)size);
            library = metallib(entries, modules, 1);
        }
        disposeBuffer(buffer);
        disposeModule(module);
    }
    contextDispose(context);
    os_unfair_lock_unlock(&lock);
    if (!module)
        unsupported([NSString stringWithFormat:@"GLES IR to AIR failed: %.*s", (int)messageLength,
                                               message ? (const char *)message : "(no message)"]);
    if (!library) unsupported(@"GLES AIR module without a bitcode wrapper");
    return library;
}

static NSString *hexDigest(NSData *data) {
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, hash);
    NSMutableString *text = [NSMutableString string];
    for (size_t i = 0; i < sizeof hash; ++i) [text appendFormat:@"%02x", hash[i]];
    return text;
}

// Returns a metallib for the source, or nil with a compile error.
NSData *ipa_metal_frontend_library(NSString *source, MTLCompileOptions *options, NSError **error) {
    static void *service;
    static IPAServiceBuild build;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *compiler = dlopen("/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler", RTLD_NOW);
        IPAServiceCreate create = compiler ? (IPAServiceCreate)dlsym(compiler, "MTLCodeGenServiceCreate") : NULL;
        build = compiler ? (IPAServiceBuild)dlsym(compiler, "MTLCodeGenServiceBuildRequest") : NULL;
        if (!create || !build) unsupported(@"MTLCompiler.framework MTLCodeGenService entry points");
        service = create();
    });
    NSData *request = requestBytes(source, compilerOptions(options));
    // The compiled library depends only on the request and on how this file
    // writes the metallib, which kFormat names: change it with that code.
    static const char kFormat[] = "IPAMetalFrontend 1";
    NSMutableData *key = [NSMutableData dataWithBytes:kFormat length:sizeof kFormat];
    [key appendData:request];
    NSURL *caches = [NSFileManager.defaultManager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL *file = [[caches URLByAppendingPathComponent:@"IPAMetalFrontend" isDirectory:YES]
                   URLByAppendingPathComponent:[hexDigest(key) stringByAppendingString:@".metallib"]];
    NSData *cached = file ? [NSData dataWithContentsOfURL:file] : nil;
    if (cached) return cached;
    __block NSData *library = nil;
    __block NSString *log = nil;
    __block uint32_t result = UINT32_MAX;
    os_unfair_lock_lock(&lock);
    build(service, -1, 3, request.bytes, request.length, ^(uint32_t status, const void *data, size_t length, const char *text) {
        result = status;
        if (text) log = @(text);
        if (!status) library = metallibFromReply(data, length);
    });
    os_unfair_lock_unlock(&lock);
    if (result == UINT32_MAX) unsupported(@"MTLCodeGenServiceBuildRequest returned without a reply");
    if (!library) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey:log ?: [NSString stringWithFormat:@"Compilation failed (status %u)", result]}];
        return nil;
    }
    if (file) {
        [NSFileManager.defaultManager createDirectoryAtURL:file.URLByDeletingLastPathComponent
                               withIntermediateDirectories:YES attributes:nil error:NULL];
        [library writeToURL:file atomically:YES];
    }
    return library;
}
