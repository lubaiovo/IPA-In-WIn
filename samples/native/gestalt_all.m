// Every question that MobileGestalt knows. An App that identifies the phone asks many of them in a row (Taobao does, a
// few seconds after its start), and one that needs a part of the kernel which is missing here stops it.
// The keys are the 22 characters of a base64 digest in the library's own strings.
#import <Foundation/Foundation.h>
#include <ctype.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <string.h>

extern CFTypeRef MGCopyAnswer(CFStringRef question);
extern bool MGGetBoolAnswer(CFStringRef question);

static BOOL digest(const char* text) {
    if (strlen(text) != 22) return NO;
    for (; *text; ++text)
        if (!isalnum((unsigned char)*text) && *text != '+' && *text != '/') return NO;
    return YES;
}

int main(void) {
    @autoreleasepool {
        const struct mach_header_64* library = NULL;
        for (uint32_t i = 0; i < _dyld_image_count(); ++i)
            if (!strcmp(_dyld_get_image_name(i), "/usr/lib/libMobileGestalt.dylib")) library = (const void*)_dyld_get_image_header(i);
        unsigned long size = 0;
        const char* at = library ? (const char*)getsectiondata(library, "__TEXT", "__cstring", &size) : NULL;
        const char* from = getenv("GESTALT_FROM");
        const int first = from ? atoi(from) : 0;
        int count = 0, answered = 0;
        for (const char* end = at + size; at && at < end; at += strlen(at) + 1) {
            if (!digest(at) || count++ < first) continue;
            @autoreleasepool {
                if (getenv("GESTALT_LOG")) printf("ask %d %s\n", count - 1, at), fflush(stdout);
                CFTypeRef answer = MGCopyAnswer((__bridge CFStringRef)@(at));
                if (answer) ++answered;
                if (answer && getenv("GESTALT_LOG")) {
                    NSString* text = [(__bridge id)answer description];
                    printf("  = %s\n", [text substringToIndex:MIN(text.length, 100)].UTF8String);
                }
                if (answer) CFRelease(answer);
            }
        }
        printf("gestalt: %d questions, %d answered\n", count, answered);
        // UIKit asks for these at every picture it loads until it has an answer.
        printf("main screen:");
        for (NSString* name in @[@"width", @"height", @"scale", @"pitch", @"class"]) {
            id value = CFBridgingRelease(MGCopyAnswer((__bridge CFStringRef)[@"main-screen-" stringByAppendingString:name]));
            printf(" %s", [value description].UTF8String ?: "none");
        }
        printf("\n");
        // UIKit gates touch coalescing on this answer even on a 60 Hz display.
        printf("touch delivery 120 Hz: %d\n", MGGetBoolAnswer(CFSTR("TouchDelivery120Hz")));
        fflush(stdout);
        return count < 1000;
    }
}
