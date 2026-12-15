#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
int main(void) { @autoreleasepool {
    puts("capture start"); fflush(stdout);
    AVCaptureSession *session = [AVCaptureSession new];
    printf("session %d running %d inputs %lu\n", session != nil, session.isRunning, (unsigned long)session.inputs.count); fflush(stdout);
    AVCaptureVideoPreviewLayer *preview = [AVCaptureVideoPreviewLayer layerWithSession:session];
    printf("preview %d attached %d connection %d\n", preview != nil, preview.session == session, preview.connection != nil); fflush(stdout);
    if (!session || !preview || preview.session != session || preview.connection || session.isRunning) return 1;
    preview.session = nil;
    if (preview.session) return 2;
    return 0;
} }
