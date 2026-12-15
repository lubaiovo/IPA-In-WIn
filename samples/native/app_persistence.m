// What an app keeps across launches: NSUserDefaults (Unity PlayerPrefs and
// cocos2d UserDefault sit on it), files in Documents and Library/Caches, and
// a keychain item (guest-account tokens). Each launch prints what it reads,
// then writes the next values. Run twice with the same device state: the
// second launch must read launch 1 from each store.
#import <Security/Security.h>
#import <UIKit/UIKit.h>

static NSString *const kAccount = @"guest-account";
static NSString *const kService = @"dev.ipaworkbench.persistence";

static NSInteger readKeychain(void) {
    NSDictionary *query = @{(__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
                            (__bridge id)kSecAttrService: kService, (__bridge id)kSecAttrAccount: kAccount,
                            (__bridge id)kSecReturnData: @YES};
    CFTypeRef data = NULL;
    OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &data);
    if (status != errSecSuccess) {
        printf("keychain read status %d\n", (int)status);
        return 0;
    }
    NSString *text = [[NSString alloc] initWithData:(__bridge_transfer NSData *)data encoding:NSUTF8StringEncoding];
    return text.integerValue;
}

static void writeKeychain(NSInteger value) {
    NSDictionary *match = @{(__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
                            (__bridge id)kSecAttrService: kService, (__bridge id)kSecAttrAccount: kAccount};
    SecItemDelete((__bridge CFDictionaryRef)match);
    NSMutableDictionary *item = [match mutableCopy];
    item[(__bridge id)kSecValueData] = [[NSString stringWithFormat:@"%ld", (long)value] dataUsingEncoding:NSUTF8StringEncoding];
    printf("keychain write status %d\n", (int)SecItemAdd((__bridge CFDictionaryRef)item, NULL));
}

static NSInteger readFile(NSURL *url) {
    NSString *text = [NSString stringWithContentsOfURL:url encoding:NSUTF8StringEncoding error:nil];
    return text.integerValue;
}

static void writeFile(NSURL *url, NSInteger value) {
    NSError *error = nil;
    BOOL written = [[NSString stringWithFormat:@"%ld", (long)value] writeToURL:url atomically:YES
                                                                     encoding:NSUTF8StringEncoding error:&error];
    printf("file %s written %d\n", url.lastPathComponent.UTF8String, written);
}

@interface PersistenceDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation PersistenceDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    NSFileManager *files = NSFileManager.defaultManager;
    NSURL *documents = [files URLsForDirectory:NSDocumentDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL *caches = [files URLsForDirectory:NSCachesDirectory inDomains:NSUserDomainMask].firstObject;
    NSURL *save = [documents URLByAppendingPathComponent:@"save.txt"];
    NSURL *cache = [caches URLByAppendingPathComponent:@"cache.txt"];
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;

    NSInteger launch = [defaults integerForKey:@"launches"];
    printf("read defaults %ld documents %ld caches %ld keychain %ld\n", (long)launch, (long)readFile(save),
           (long)readFile(cache), (long)readKeychain());

    [defaults setInteger:launch + 1 forKey:@"launches"];
    printf("defaults synchronize %d\n", [defaults synchronize]);
    writeFile(save, readFile(save) + 1);
    writeFile(cache, readFile(cache) + 1);
    writeKeychain(readKeychain() + 1);
    fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{ exit(0); });
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(PersistenceDelegate.class));
    }
}
