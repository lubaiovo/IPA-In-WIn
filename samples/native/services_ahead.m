// An App that asks a daemon of the system for something a second after its launch. On a device audiomxd runs before
// any App does; here it starts with the App once the App has asked for it in an earlier launch (service_history.h).
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#include <mach/mach_time.h>
#include <stdio.h>

static double ms(uint64_t ticks) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    return (double)ticks * base.numer / base.denom / 1e6;
}

@interface AheadDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

@implementation AheadDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.systemTealColor;
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        const uint64_t begin = mach_absolute_time();
        AVAudioSession* session = AVAudioSession.sharedInstance;
        NSError* error = nil;
        const BOOL set = [session setCategory:AVAudioSessionCategoryAmbient error:&error];
        const double rate = session.sampleRate;
        printf("audio session: category %d, %.0f Hz, %.0f ms\n", set, rate, ms(mach_absolute_time() - begin));
        printf(set && rate > 0 ? "services asked\n" : "services FAILED\n");
        fflush(stdout);
        exit(set && rate > 0 ? 0 : 1);
    });
    return YES;
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(AheadDelegate.class)); }
}
