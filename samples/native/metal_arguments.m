// 21D61 Metal MTLCompileOptionsInternal (0x187aa2098/0x187aa20a8).
// Exercise the device frontend, including changing includes between builds.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

@interface MTLCompileOptions (PrivateArguments)
@property(nonatomic,copy) NSString *additionalCompilerArguments;
@end

@protocol FunctionDirectory
- (NSArray<NSString *> *)externFunctionNames;
- (NSArray<NSString *> *)importedLibraries;
- (NSArray *)arguments;
- (MTLType *)returnType;
- (MTLType *)dataTypeDescription;
@end

// A single compiler reply can contain ordinary stages, visible functions
// and stitchable functions. Only the last carry air.stitching_info.
static int checkFunctions(id<MTLDevice> device) {
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                        "#if USER_VALUE != 25\n#error wrong macro\n#endif\n"
                        "[[visible]] float4 timesTwo(float4 v) {return v * 2.0f;}\n"
                        "[[stitchable]] float4 addOne(float4 inputValue) {return inputValue + 1.0f;}\n"
                        "kernel void run(device float4 *out [[buffer(0)]]) { out[0] = float4(25); }\n";
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.additionalCompilerArguments = @"-DUSER_VALUE=25";
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block id<MTLLibrary> library;
    [device newLibraryWithSource:source options:options completionHandler:^(id<MTLLibrary> lib, NSError *error) {
        library = lib;
        if (!lib) fprintf(stderr,"compile failure mixed: %s\n",error.localizedDescription.UTF8String);
        dispatch_semaphore_signal(done);
    }];
    options.additionalCompilerArguments = @"-DUSER_VALUE=26";
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC))) return 8;
    if (library.functionNames.count != 3 || [(id<FunctionDirectory>)library externFunctionNames].count) return 9;
    id<MTLFunction> visible = [library newFunctionWithName:@"timesTwo"];
    id<MTLFunction> stitch = [library newFunctionWithName:@"addOne"];
    id<MTLFunction> kernel = [library newFunctionWithName:@"run"];
    if (visible.functionType != MTLFunctionTypeVisible || stitch.functionType != MTLFunctionTypeVisible ||
        kernel.functionType != MTLFunctionTypeKernel) return 10;
    NSError *error = nil;
    if ([device newComputePipelineStateWithFunction:visible error:&error] || !error) return 11;
    if ([(id<FunctionDirectory>)visible returnType].dataType != MTLDataTypeFloat4) return 12;
    if ([(id<FunctionDirectory>)visible importedLibraries] || [(id<FunctionDirectory>)stitch importedLibraries]) return 14;
    NSArray *bindings = [(id<FunctionDirectory>)stitch arguments];
    if (bindings.count != 1 || ![[bindings.firstObject name] isEqualToString:@"inputValue"] ||
        [(id<FunctionDirectory>)bindings.firstObject dataTypeDescription].dataType != MTLDataTypeFloat4) return 13;
    puts("async options, mixed function types, result and stitching arguments verified");
    return 0;
}

static int compile(id<MTLDevice> device, NSString *source, NSString *args, NSString *function) {
    NSError *error = nil;
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.additionalCompilerArguments = args;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:options error:&error];
    if (!function) return library || ![error.domain isEqualToString:MTLLibraryErrorDomain] ||
        error.code != MTLLibraryErrorCompileFailure;
    if (library && [library newFunctionWithName:function]) {
        printf("compiled %s\n",function.UTF8String);
        return 0;
    }
    fprintf(stderr,"compile failure %s: %s\n",function.UTF8String,error.localizedDescription.UTF8String ?: "missing function");
    return 1;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 1;
        NSString *source = @"#include <metal_stdlib>\n#include <CIKernelMetalLib.h>\n"
                            "kernel void fromSystem(device uint *out [[buffer(0)]]) { out[0] = 7; }\n";
        if (compile(device,source,nil,nil)) return 2;
        if (compile(device,source,@"-I/System/Library/Frameworks/CoreImage.framework/Headers",@"fromSystem")) return 3;
        if (compile(device,source,nil,nil)) return 4;
        NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:@"local headers"];
        if (![NSFileManager.defaultManager createDirectoryAtPath:path withIntermediateDirectories:YES
                                                    attributes:nil error:NULL]) return 5;
        NSString *args = [NSString stringWithFormat:@"-DUSER_VALUE=25 -I\"%@\"",path];
        NSString *local = @"#include <metal_stdlib>\n#include <user_header.h>\n"
                           "#if USER_VALUE != 25\n#error wrong macro\n#endif\n"
                           "kernel void FN(device uint *out [[buffer(0)]]) { out[0]=USER_VALUE; }\n";
        for (NSString *name in @[@"firstValue",@"secondValue"]) {
            NSString *header = [NSString stringWithFormat:@"#define FN %@\n",name];
            if (![header writeToFile:[path stringByAppendingPathComponent:@"user_header.h"] atomically:YES
                            encoding:NSUTF8StringEncoding error:NULL]) return 6;
            if (compile(device,local,args,name)) return 7;
        }
        puts("Metal include search, macro, changed header and missing-header errors verified");
        return checkFunctions(device);
    }
    return 0;
}
