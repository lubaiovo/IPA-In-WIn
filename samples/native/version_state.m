// Two independent builds of a tiny application. The Python harness packages
// these as local IPAs and launches Studio's extracted copies on fresh devices.
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(...) do { if (!(__VA_ARGS__)) { fprintf(stderr, "state check failed at line %d\n", __LINE__); return 1; } } while (0)

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 4);
        NSString *identifier = [NSString stringWithUTF8String:argv[1]];
        NSString *before = [NSString stringWithUTF8String:argv[2]];
        NSString *after = [NSString stringWithUTF8String:argv[3]];
        BOOL fresh = [before isEqualToString:@"-"];
        NSBundle *bundle = NSBundle.mainBundle;
        CHECK([bundle.bundleIdentifier isEqualToString:identifier]);
        CHECK([[bundle objectForInfoDictionaryKey:@"CFBundleVersion"] intValue] == BUILD_NUMBER);
        NSString *resource = [bundle pathForResource:@"version" ofType:@"txt"];
        CHECK(resource && [[NSString stringWithContentsOfFile:resource encoding:NSUTF8StringEncoding error:nil]
                           intValue] == BUILD_NUMBER);
        NSString *home = NSHomeDirectory();
        CHECK([home isEqualToString:[NSString stringWithUTF8String:getenv("HOME")]]);
        NSFileManager *fm = NSFileManager.defaultManager;
        for (NSString *folder in @[@"Documents", @"Library/Preferences", @"Library/Caches", @"tmp"]) {
            BOOL directory = NO;
            CHECK([fm fileExistsAtPath:[home stringByAppendingPathComponent:folder] isDirectory:&directory] && directory);
        }
        NSString *path = [home stringByAppendingPathComponent:@"Documents/版本记录.txt"];
        NSUserDefaults *prefs = NSUserDefaults.standardUserDefaults;
        NSString *pref = [prefs stringForKey:@"checkpoint"];
        NSDictionary *key = @{(id)kSecClass:(id)kSecClassGenericPassword,
                              (id)kSecAttrService:@"dev.ipaworkbench.fixture",
                              (id)kSecAttrAccount:@"checkpoint"};
        NSMutableDictionary *query = [key mutableCopy];
        query[(id)kSecReturnData] = @YES;
        CFTypeRef result = NULL;
        OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &result);
        NSData *item = CFBridgingRelease(result);
        if (fresh) {
            CHECK(![fm fileExistsAtPath:path] && !pref && status == errSecItemNotFound && !item);
        } else {
            NSData *expected = [before dataUsingEncoding:NSUTF8StringEncoding];
            CHECK([[NSData dataWithContentsOfFile:path] isEqualToData:expected]);
            CHECK([pref isEqualToString:before]);
            CHECK(status == errSecSuccess && [item isEqualToData:expected]);
        }
        if (![after isEqualToString:@"-"]) {
            NSData *next = [after dataUsingEncoding:NSUTF8StringEncoding];
            CHECK([next writeToFile:path atomically:YES]);
            [prefs setObject:after forKey:@"checkpoint"];
            if (fresh) {
                NSMutableDictionary *entry = [key mutableCopy];
                entry[(id)kSecValueData] = next;
                CHECK(SecItemAdd((__bridge CFDictionaryRef)entry, NULL) == errSecSuccess);
            } else {
                NSDictionary *change = @{(id)kSecValueData:next};
                CHECK(SecItemUpdate((__bridge CFDictionaryRef)key, (__bridge CFDictionaryRef)change) == errSecSuccess);
            }
        }
        // Leave the standard defaults write to cfprefsd on normal exit.
        printf("build=%d home=%s verified\n", BUILD_NUMBER, home.lastPathComponent.UTF8String);
        return 0;
    }
}
