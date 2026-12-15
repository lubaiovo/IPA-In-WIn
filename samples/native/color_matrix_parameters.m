#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

// 21D61 QuartzCore NSValue category metadata names this 20-float structure.
// No renderer output is inferred from this parameter round-trip probe.
typedef struct CAColorMatrix {
    float m11,m12,m13,m14,m15;
    float m21,m22,m23,m24,m25;
    float m31,m32,m33,m34,m35;
    float m41,m42,m43,m44,m45;
} CAColorMatrix;
@interface NSValue (MatrixProbe)
+ (NSValue *)valueWithCAColorMatrix:(CAColorMatrix)matrix;
- (CAColorMatrix)CAColorMatrixValue;
@end

static void printMatrix(const char *name, CAColorMatrix matrix) {
    const float *p = (const float *)&matrix;
    printf("matrix %s", name);
    for (int i = 0; i < 20; ++i) printf(" %a", (double)p[i]);
    printf("\n");
}

static int inspectFilter(NSString *type) {
    Class cls = NSClassFromString(@"CAFilter");
    SEL create = NSSelectorFromString(@"filterWithType:");
    if (!cls || !class_getClassMethod(cls, create)) return 10;
    id filter = ((id (*)(id,SEL,id))objc_msgSend)(cls,create,type);
    if (!filter) return 11;
    printf("filter type=%s class=%s\n",type.UTF8String,object_getClassName(filter));
    SEL inputKeys = NSSelectorFromString(@"inputKeys");
    if ([filter respondsToSelector:inputKeys]) {
        id keys = ((id (*)(id,SEL))objc_msgSend)(filter,inputKeys);
        printf("inputKeys %s\n",[[keys description] UTF8String]);
    }
    for (NSString *key in @[@"inputColorMatrix",@"inputPremultipliedValues"]) {
        SEL schema = NSSelectorFromString(@"CAMLTypeForKey:");
        Method method = class_getInstanceMethod(cls,schema);
        if (!method || strcmp(method_getTypeEncoding(method),"@24@0:8@16")) return 15;
        id kind = ((id (*)(id,SEL,id))objc_msgSend)(filter,schema,key);
        printf("schema key=%s class=%s value=%s\n",key.UTF8String,object_getClassName(kind),[[kind description] UTF8String]);
        id value = [filter valueForKey:key];
        printf("before-setDefaults key=%s stored=%d class=%s\n",key.UTF8String,value!=nil,object_getClassName(value));
    }
    SEL defaults = NSSelectorFromString(@"setDefaults");
    Method defaultsMethod = class_getInstanceMethod(cls,defaults);
    if (!defaultsMethod || strcmp(method_getTypeEncoding(defaultsMethod),"v16@0:8")) return 16;
    ((void (*)(id,SEL))objc_msgSend)(filter,defaults);
    id value = [filter valueForKey:@"inputColorMatrix"];
    printf("after-setDefaults key=inputColorMatrix stored=%d class=%s\n",value!=nil,object_getClassName(value));
    if (value) printMatrix("after-setDefaults",[value CAColorMatrixValue]);
    id premultiplied = [filter valueForKey:@"inputPremultipliedValues"];
    printf("after-setDefaults key=inputPremultipliedValues stored=%d class=%s value=%s\n",premultiplied!=nil,object_getClassName(premultiplied),[[premultiplied description] UTF8String]);
    CAColorMatrix custom;
    float *p = (float *)&custom;
    for (int i = 0; i < 20; ++i) p[i] = (float)(i - 9) / 8.0f;
    NSValue *boxed = [NSValue valueWithCAColorMatrix:custom];
    printf("boxed class=%s encoding=%s size=%zu\n",object_getClassName(boxed),boxed.objCType,sizeof(custom));
    CAColorMatrix unboxed = boxed.CAColorMatrixValue;
    if (memcmp(&custom,&unboxed,sizeof(custom))) return 12;
    [filter setValue:boxed forKey:@"inputColorMatrix"];
    CAColorMatrix received = [[filter valueForKey:@"inputColorMatrix"] CAColorMatrixValue];
    printMatrix("roundtrip",received);
    if (memcmp(&custom,&received,sizeof(custom))) return 13;
    for (NSNumber *flag in @[@YES,@NO,@YES]) {
        [filter setValue:flag forKey:@"inputPremultipliedValues"];
        id read = [filter valueForKey:@"inputPremultipliedValues"];
        printf("flag set=%d get=%d stored=%d\n",flag.boolValue,[read boolValue],read != nil);
        if (![read isKindOfClass:NSNumber.class] || flag.boolValue != [read boolValue]) return 14;
    }
    return 0;
}

int main(void) {
    setvbuf(stdout,NULL,_IONBF,0);
    @autoreleasepool {
        @try {
            Method get = class_getInstanceMethod(NSValue.class,@selector(CAColorMatrixValue));
            Method box = class_getClassMethod(NSValue.class,@selector(valueWithCAColorMatrix:));
            if (!get || !box) return 2;
            printf("method get=%s box=%s\n",method_getTypeEncoding(get),method_getTypeEncoding(box));
            if (strcmp(method_getTypeEncoding(get),"{CAColorMatrix=ffffffffffffffffffff}16@0:8") ||
                strcmp(method_getTypeEncoding(box),"@96@0:8{CAColorMatrix=ffffffffffffffffffff}16")) return 5;
            const CAColorMatrix *identity = dlsym(RTLD_DEFAULT,"CAColorMatrixIdentity");
            if (!identity) return 3;
            printMatrix("identity",*identity);
            const float *p = (const float *)identity;
            for (int i=0;i<20;++i) if(p[i] != ((i==0||i==6||i==12||i==18)?1.0f:0.0f)) return 4;
            int result = inspectFilter(@"colorMatrix");
            if (result) return result;
            puts("PASS colorMatrix parameter encoding identity and roundtrip; pixel semantics untested");
        } @catch (NSException *error) {
            printf("EXCEPTION %s %s\n",error.name.UTF8String,error.reason.UTF8String);
            return 20;
        }
    }
    return 0;
}
