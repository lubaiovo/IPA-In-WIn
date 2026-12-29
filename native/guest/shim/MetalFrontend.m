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

// 21D61 MTLCompileOptionsInternal 0x187aa2098 (NSString getter).
@interface MTLCompileOptions (IPACompilerArguments)
- (NSString *)additionalCompilerArguments;
@end

// The option string, in MTLLibraryBuilder's order (0x187aa8e18..0x187aa9378):
// -D macros, math mode, threadgroup limit, invariance, -Os, -std, driver mode, extra
// arguments and working directory. Options this code cannot express stop the process.
// (-fimplicit-invariant-position, a workaround of the device object, is off in 21D61:
// 0x1879ddc40 clears it and nothing sets it.)
// The guest system is 21D61 (iOS 17.3), newer than every property used here.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
static NSString *compilerOptions(MTLCompileOptions *options, NSString *extra) {
    if (options.libraryType != MTLLibraryTypeExecutable) unsupported(@"MTLCompileOptions libraryType");
    if (options.libraries.count) unsupported(@"MTLCompileOptions libraries");
    if (options.installName) unsupported(@"MTLCompileOptions installName");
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
    if (options.preserveInvariance) [line appendString:@"-fpreserve-invariance "];
    if (options.optimizationLevel == MTLLibraryOptimizationLevelSize) [line appendString:@"-Os "];
    const unsigned version = (unsigned)options.languageVersion, major = version >> 16, minor = version & 0xffff;
    [line appendFormat:major > 2 ? @"-std=metal%u.%u " : @"-std=ios-metal%u.%u ", major, minor];
    [line appendString:@"--driver-mode=metal -x metal "];
    // MTLLibraryBuilder 0x187aa89b8..89dc and 0x187aa92ac..92ec
    // copies the UTF-8 string followed by one space. The device's compiler
    // parses its own quoting and resolves paths in the guest filesystem.
    if (extra) [line appendFormat:@"%@ ", extra];
    NSString *directory = NSBundle.mainBundle.resourcePath;
    if (!directory) unsupported(@"main bundle resource path for -working-directory");
    [line appendFormat:@"-working-directory \"%@\" ", directory];
    return line;
}
#pragma clang diagnostic pop

// The last option MTLLibraryBuilder adds (0x187aa931c..0x187aa9378): a folder for
// clang modules, com.apple.metalfe in the App's folder of Library/Caches
// (getCacheMainFolder 0x1879d8884, which creates it). It turns modules on, and then
// the compiler loads metal_stdlib from the modules built into the system
// (GPUCompiler.framework, prebuilt_implicit_modules) instead of parsing all of its
// headers for every library: 0.27 s instead of 2.7 s each.
static NSString *moduleCacheOption(void) {
    static NSString *option;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *folder = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).lastObject;
        NSString *name = NSBundle.mainBundle.bundleIdentifier;
        if (name) folder = [folder stringByAppendingPathComponent:name];
        folder = [folder stringByAppendingPathComponent:@"com.apple.metalfe"];
        const BOOL made = folder && [NSFileManager.defaultManager createDirectoryAtPath:folder withIntermediateDirectories:YES attributes:nil error:nil];
        option = made ? [NSString stringWithFormat:@"-fmodules-cache-path=\"%@\" ", folder] : @"";
    });
    return option;
}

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
// per function seven u32 fields and the NUL-terminated name. Each module
// is a u32 length and a bitcode-wrapped AIR module.
// One function of a metallib: NAME, TYPE (archive encoding), HASH (SHA-256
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

static NSData *metallibFromReply(const uint8_t *reply, size_t length, BOOL *patch) {
    // 21D61 Metal processFunctions (0x187aa6ba4, table 0x187b24ec0):
    // reply 0..6 => MTLFunctionType 1,2,3,5,6,7,8. Archive TYPE has
    // separate codes for visible (4) and extern (5), see 0x1879b4568.
    static const uint8_t archiveType[] = {0, 1, 2, 4, 6, 7, 8};
    uint32_t table[4];
    if (length < 0x68) unsupported(@"reply header");
    // SerializedLibraryInfo (0x187aba830, 0x18799d6dc) passes the string
    // array at +0x50 to MTLCachedLibraryData::importedLibraries. Don't
    // silently lose dependencies while writing a standalone archive.
    uint32_t imports, importsSize, importsCount;
    memcpy(&imports, reply + 0x50, 4);
    memcpy(&importsSize, reply + 0x54, 4);
    if (importsSize) {
        if (imports > length || importsSize > length - imports || importsSize < 4)
            unsupported(@"reply import range");
        memcpy(&importsCount, reply + imports, 4);
        if (importsCount) unsupported(@"reply with imported libraries");
    }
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
        uint32_t type, offset, flags, marker;
        if (at + 28 > infoSize) unsupported(@"reply function table");
        memcpy(&type, info + at, 4);
        // +4 is the source line and +8/+12 are metadata offsets.
        memcpy(&offset, info + at + 16, 4);
        memcpy(&flags, info + at + 20, 4);
        memcpy(&marker, info + at + 24, 4);
        const char *name = (const char *)info + at + 28;
        const size_t nameLength = strnlen(name, infoSize - at - 28);
        if (at + 28 + nameLength >= infoSize) unsupported(@"reply function name");
        // The low two bits of the last word are MTLPatchType (21D61
        // compiler reply: ordinary 0xfc, triangle with three points 0xd).
        // Don't strip the marker while reconstructing an ordinary metallib.
        if (!type && !flags && ((marker & 3) == MTLPatchTypeTriangle || (marker & 3) == MTLPatchTypeQuad)) {
            *patch = YES;
            return nil;
        }
        // 21D61 sets 0x21 on a vertex function returning a render target
        // array index (a viewport index alone leaves flags zero). The AIR
        // module carries the output itself; air_to_dxil emits the semantic.
        const BOOL layered = type == 0 && flags == 0x21;
        if (type >= sizeof archiveType || (flags && !layered) || marker != 0xfc || nameLength >= UINT16_MAX)
            unsupported([NSString stringWithFormat:@"function %s: type %u, flags %u %#x", name, type, flags, marker]);
        at += 28 + nameLength + 1;
        uint32_t size, wrapper;
        if (offset > codeSize || codeSize - offset < 8) unsupported(@"reply module offset");
        memcpy(&size, code + offset, 4);
        memcpy(&wrapper, code + offset + 4, 4);
        if (size > codeSize - offset - 4 || wrapper != 0x0b17c0de) unsupported(@"reply module");
        appendFunction(entries, modules, name, nameLength, archiveType[type], code + offset + 4, size);
    }
    return metallib(entries, modules, count);
}

// The reply to a request of type 5 (or 13 to 15) holds a whole metallib in the
// place of the AIR modules (0x187aa709c..0x187aa71dc).
static NSData *metallibInReply(const uint8_t *reply, size_t length) {
    uint32_t at, size;
    if (length < 0x68) unsupported(@"reply header");
    memcpy(&at, reply + 0x28, 4);
    memcpy(&size, reply + 0x2c, 4);
    if (at > length || size > length - at || size < 88 || memcmp(reply + at, "MTLB", 4)) unsupported(@"reply without a metallib");
    return [NSData dataWithBytes:reply + at length:size];
}

// MTLB header: file size, then (offset, size) of the function list, public
// and private metadata (none) and the AIR modules.
static NSData *metallib(NSData *entries, NSData *modules, uint32_t count) {
    // The header extension after the function list has its own ENDT,
    // even when there is no ILST (21D61 Metal 0x1879ba698).
    const uint64_t list = 88, code_ = list + 4 + entries.length + 4;
    NSMutableData *library = [NSMutableData dataWithBytes:"MTLB" length:4];
    [library increaseLengthBy:12];
    put64(library, code_ + modules.length);
    put64(library, list); put64(library, entries.length);
    put64(library, code_); put64(library, 0);
    put64(library, code_); put64(library, 0);
    put64(library, code_); put64(library, modules.length);
    put32(library, count);
    [library appendData:entries];
    [library appendBytes:"ENDT" length:4];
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

// Whether every extra compiler argument only defines or undefines a macro or
// silences warnings. 21D61 CoreImage always sets such ones for the kernels it
// compiles from source (0x19843973c..0x198439744: "-w
// -D__CIKERNEL_METAL_VERSION__=300 -D_BUILDING_CORE_IMAGE_LIB_
// -D__BUILDING_RUNTIME_COMPILE_HEADER__"). A word of any other kind, a
// detached "-D NAME" or a quoted space included, says no.
static BOOL argumentsNameNoFiles(NSString *extra) {
    for (NSString *word in [extra componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]) {
        if (!word.length || [word isEqualToString:@"-w"]) continue;
        if (word.length < 3 || !([word hasPrefix:@"-D"] || [word hasPrefix:@"-U"])) return NO;
    }
    return YES;
}

// One request to the compiler: type 3 is source, 5 Core Image kernels (the
// MTLLibraryRequestData of 0x187aa8058 and 0x187aaac24). 21D61 keys its library
// cache with the SHA-256 of the whole request (0x187aa93c0..0x187aa93e8, looked
// up at 0x187aa72f4); so does the file here, if the request is complete.
// `identity` is the request without what changes no result.
static NSData *compiledLibrary(uint32_t type, NSData *identity, NSData *request, BOOL complete, BOOL *patch, NSError **error) {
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
    static const char kSource[] = "IPAMetalFrontend 2", kFilters[] = "IPAMetalFrontend filters 1";
    NSMutableData *key = type == 3 ? [NSMutableData dataWithBytes:kSource length:sizeof kSource]
                                   : [NSMutableData dataWithBytes:kFilters length:sizeof kFilters];
    [key appendData:identity];
    NSURL *caches = [NSFileManager.defaultManager URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL *file = !complete ? nil : [[caches URLByAppendingPathComponent:@"IPAMetalFrontend" isDirectory:YES]
                   URLByAppendingPathComponent:[hexDigest(key) stringByAppendingString:@".metallib"]];
    NSData *cached = file ? [NSData dataWithContentsOfURL:file] : nil;
    if (cached) return cached;
    __block NSData *library = nil;
    __block NSString *log = nil;
    __block uint32_t result = UINT32_MAX;
    os_unfair_lock_lock(&lock);
    build(service, -1, type, request.bytes, request.length, ^(uint32_t status, const void *data, size_t length, const char *text) {
        result = status;
        if (text) log = @(text);
        if (!status) library = type == 3 ? metallibFromReply(data, length, patch) : metallibInReply(data, length);
    });
    os_unfair_lock_unlock(&lock);
    if (result == UINT32_MAX) unsupported(@"MTLCodeGenServiceBuildRequest returned without a reply");
    if (patch && *patch) return nil; // preserve the checked source for layout specialization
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

// Returns a metallib, or nil with either a patch declaration or a compile error.
NSData *ipa_metal_frontend_library(NSString *source, MTLCompileOptions *options, BOOL *patch, NSError **error) {
    *patch = NO;
    NSString *extra = [options respondsToSelector:@selector(additionalCompilerArguments)]
        ? [options.additionalCompilerArguments copy] : nil;
    if (extra && ![extra isKindOfClass:NSString.class]) unsupported(@"MTLCompileOptions additionalCompilerArguments");
    // Stricter than the device: with arguments that can name files (-I,
    // -include, etc.) the result depends on bytes absent from the request.
    // Those requests neither reuse nor populate the disk cache.
    NSString *flags = compilerOptions(options, extra);
    return compiledLibrary(3, requestBytes(source, flags), requestBytes(source, [flags stringByAppendingString:moduleCacheOption()]),
                           argumentsNameNoFiles(extra), patch, error);
}

// 21D61 MTLImageFilterFunctionInfoSPI as MTLLibraryBuilder::newLibraryWithCIFilters
// (0x187aaa2b4) reads it: a flag, and `count` connections of three numbers.
struct IPAImageFilterFunction {
    uint8_t flag;
    uint64_t count;
    const uint64_t (*connections)[3];
};
// The request of the same function, 0x187aaa898..0x187aaab9c: u32 function
// count, offset of the functions, module count, offset of the modules, flags;
// the names; per function u32 flag, module, connection count and the
// connections; per module u32 offset and size; the modules, 8-byte aligned.
NSData *ipa_metal_filter_library(NSArray<NSString *> *names, NSArray<NSData *> *modules,
                                 const struct IPAImageFilterFunction *info, NSError **error) {
    NSMutableData *text = [NSMutableData new], *functions = [NSMutableData new], *table = [NSMutableData new], *code = [NSMutableData new];
    NSMutableArray<NSData *> *kept = [NSMutableArray new];
    for (NSUInteger i = 0; i < names.count; ++i) {
        const char *name = names[i].UTF8String;
        [text appendBytes:name length:strlen(name) + 1];
        // The device shares a module between functions of one library data.
        NSUInteger module = [kept indexOfObject:modules[i]];
        if (module == NSNotFound) {
            module = kept.count;
            [kept addObject:modules[i]];
        }
        put32(functions, info[i].flag);
        put32(functions, (uint32_t)module);
        put32(functions, (uint32_t)info[i].count);
        for (uint64_t k = 0; k < info[i].count; ++k)
            for (int n = 0; n < 3; ++n) put32(functions, (uint32_t)info[i].connections[k][n]);
    }
    text.length = (text.length + 7) & ~(NSUInteger)7;
    const uint32_t functionsAt = 0x14 + (uint32_t)text.length;
    const uint32_t tableAt = (functionsAt + (uint32_t)functions.length + 7) & ~7u;
    const uint32_t codeAt = (tableAt + 8 * (uint32_t)kept.count + 7) & ~7u;
    for (NSData *module in kept) {
        put32(table, codeAt + (uint32_t)code.length);
        put32(table, (uint32_t)module.length);
        [code appendData:module];
        code.length = (code.length + 7) & ~(NSUInteger)7;
    }
    const uint32_t header[5] = {(uint32_t)names.count, functionsAt, (uint32_t)kept.count, tableAt, 0};
    NSMutableData *request = [NSMutableData dataWithBytes:header length:sizeof header];
    [request appendData:text];
    [request appendData:functions];
    request.length = tableAt;
    [request appendData:table];
    request.length = codeAt;
    [request appendData:code];
    return compiledLibrary(5, request, request, YES, NULL, error);
}
