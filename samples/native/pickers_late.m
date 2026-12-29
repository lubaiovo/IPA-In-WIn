// An App that links neither PhotosUI nor DocumentManager, like most: they come after its first window, and a picker is
// presented in the same turn of the run loop. Also a type of file that only the App knows, from its Info.plist.
#import <UIKit/UIKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>

#define SAY(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

@interface Root : UIViewController <UIDocumentPickerDelegate>
@property (nonatomic) int step;
@end

@implementation Root
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    if (!self.step) [self next];
}

- (void)next {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{ [self go:++self.step]; });
}

- (void)documentsOfType:(NSString *)type {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    UIDocumentPickerViewController *files = [[UIDocumentPickerViewController alloc] initWithDocumentTypes:@[type] inMode:UIDocumentPickerModeImport];
#pragma clang diagnostic pop
    files.delegate = self;
    [self presentViewController:files animated:NO completion:nil];
}

- (void)go:(int)step {
    if (step == 1) {
        SAY("at first: photos=%d documents=%d", objc_lookUpClass("PHPickerViewController") != nil, objc_lookUpClass("UIDocumentBrowserViewController") != nil);
        SAY("a framework with classes: %d", dlopen("/System/Library/Frameworks/MapKit.framework/MapKit", RTLD_NOW) != NULL);
        [self next];
    } else if (step == 2) [self documentsOfType:@"dev.ipaworkbench.note"];
    else if (step == 3) [self documentsOfType:@"dev.ipaworkbench.bundle"];
    else if (step == 4) [self documentsOfType:@"dev.ipaworkbench.nowhere"];
    else if (step == 5) {
        SAY("PhotosUI: %d", dlopen("/System/Library/Frameworks/PhotosUI.framework/PhotosUI", RTLD_NOW) != NULL);
        id configuration = [objc_getClass("PHPickerConfiguration") new];
        id picker = ((id (*)(id, SEL, id))objc_msgSend)([objc_getClass("PHPickerViewController") alloc], sel_registerName("initWithConfiguration:"), configuration);
        [picker setValue:self forKey:@"delegate"];
        [self presentViewController:picker animated:NO completion:nil];
    } else {
        SAY("late pickers done");
        exit(0);
    }
}

- (void)picker:(UIViewController *)picker didFinishPicking:(NSArray *)results {
    SAY("%d: %lu photos", self.step, (unsigned long)results.count);
    [picker dismissViewControllerAnimated:NO completion:^{ [self next]; }];
}
- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    SAY("%d: %s", self.step, urls.firstObject.lastPathComponent.UTF8String);
    [self next];
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)picker { SAY("%d: cancelled", self.step); [self next]; }
@end

@interface Delegate : UIResponder <UIApplicationDelegate>
@property (nonatomic) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [Root new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
