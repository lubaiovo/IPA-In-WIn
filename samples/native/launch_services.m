// Run with tests/probe_native_lsd.py: the probe declares its own URL scheme and UTI.
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <stdio.h>

@interface NSObject (LSProbe)
+ (id)bundleProxyForIdentifier:(NSString *)identifier;
- (NSString *)bundleIdentifier;
- (NSURL *)bundleURL;
@end

@interface LSDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation LSDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_async(dispatch_get_main_queue(), ^{
        puts("LS queries"); fflush(stdout);
        BOOL own = [app canOpenURL:[NSURL URLWithString:@"wb-ls-own://probe"]];
        BOOL unknown = [app canOpenURL:[NSURL URLWithString:@"wb-ls-unknown://probe"]];
        printf("LS own=%d unknown=%d\n", own, unknown); fflush(stdout);
        NSBundle *bundle = NSBundle.mainBundle;
        id proxy = [NSClassFromString(@"LSBundleProxy") bundleProxyForIdentifier:bundle.bundleIdentifier];
        BOOL matched = [[proxy bundleIdentifier] isEqual:bundle.bundleIdentifier] &&
            [[proxy bundleURL].URLByResolvingSymlinksInPath.path isEqual:bundle.bundleURL.URLByResolvingSymlinksInPath.path];
        UTType *type = [UTType typeWithFilenameExtension:@"wblsprobe"];
        NSString *identifier = bundle.infoDictionary[@"UTExportedTypeDeclarations"][0][@"UTTypeIdentifier"];
        BOOL declared = [type.identifier isEqual:identifier] && type.isDeclared;
        printf("LS proxy=%d declared=%d\n", matched, declared); fflush(stdout);
        exit(own && !unknown && matched && declared ? 0 : 1);
    });
    return YES;
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass([LSDelegate class])); }
}
