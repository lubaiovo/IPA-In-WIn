#import <AVFoundation/AVFoundation.h>
#include <dlfcn.h>
#include <stdio.h>

// One bounded FigCaptureSessionRemoteCreate attempt for the 21D61 protocol probe.
// This deliberately does not retry, synthesize a reply, or attach a preview.
int main(void) { @autoreleasepool {
    printf("class=%s\n", NSStringFromClass(AVCaptureSession.class).UTF8String);
    int (*create)(CFAllocatorRef, CFTypeRef *) = dlsym(RTLD_DEFAULT, "FigCaptureSessionRemoteCreate");
    if (!create) { puts(dlerror()); return 2; }
    CFTypeRef session = NULL;
    int err = create(kCFAllocatorDefault, &session);
    printf("FigCaptureSessionRemoteCreate: err=%d pointer=%p\n", err, session);
    fflush(stdout);
    if (session) CFRelease(session);
    return 0;
} }
