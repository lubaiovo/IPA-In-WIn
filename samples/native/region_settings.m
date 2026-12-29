// 打印应用能读到的语言、地区、时间和外观设置，每行一项“名字=值”。tests/verify_region_settings.py 核对。
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <time.h>

static void line(const char *name, NSString *value) {
    printf("%s=%s\n", name, value ? value.UTF8String : "(nil)");
}
static NSString *joined(NSArray<NSString *> *values) { return [values componentsJoinedByString:@","]; }

static void report(void) {
    NSLocale *locale = NSLocale.currentLocale;
    NSCalendar *calendar = NSCalendar.currentCalendar;
    NSTimeZone *zone = NSTimeZone.systemTimeZone;
    line("languages", joined(NSLocale.preferredLanguages));
    line("bundle", joined(NSBundle.mainBundle.preferredLocalizations));
    line("locale", locale.localeIdentifier);
    line("country", [locale objectForKey:NSLocaleCountryCode]);
    line("currency", [locale objectForKey:NSLocaleCurrencyCode]);
    line("metric", [[locale objectForKey:NSLocaleUsesMetricSystem] stringValue]);
    line("measurement", [locale objectForKey:NSLocaleMeasurementSystem]);
    line("calendar", calendar.calendarIdentifier);
    line("firstWeekday", @(calendar.firstWeekday).stringValue);
    line("zone", zone.name);
    line("localZone", NSTimeZone.localTimeZone.name);
    line("defaultZone", NSTimeZone.defaultTimeZone.name);
    line("offset", @([zone secondsFromGMTForDate:[NSDate dateWithTimeIntervalSince1970:1700000000]]).stringValue);
    line("zones", @(NSTimeZone.knownTimeZoneNames.count).stringValue);
    line("shanghai", [NSTimeZone timeZoneWithName:@"Asia/Shanghai"].name);
    time_t moment = 1700000000; // 2023-11-14 22:13:20 UTC
    struct tm local;
    char text[64];
    localtime_r(&moment, &local);
    strftime(text, sizeof text, "%Y-%m-%d %H:%M:%S %Z", &local);
    line("libc", @(text));
    NSDateFormatter *formatter = [NSDateFormatter new];
    formatter.dateStyle = NSDateFormatterLongStyle;
    formatter.timeStyle = NSDateFormatterShortStyle;
    line("date", [formatter stringFromDate:[NSDate dateWithTimeIntervalSince1970:moment]]);
    line("hours", [NSDateFormatter dateFormatFromTemplate:@"j" options:0 locale:locale]);
    NSMeasurementFormatter *measure = [NSMeasurementFormatter new];
    measure.numberFormatter.maximumFractionDigits = 0;
    line("temperature", [measure stringFromMeasurement:[[NSMeasurement alloc] initWithDoubleValue:20 unit:NSUnitTemperature.celsius]]);
    line("number", [NSNumberFormatter localizedStringFromNumber:@1234567.5 numberStyle:NSNumberFormatterDecimalStyle]);
    line("system", [[NSBundle bundleForClass:UIView.class] localizedStringForKey:@"Cancel" value:nil table:nil]);
    NSString *english = [[NSLocale localeWithLocaleIdentifier:@"en"] displayNameForKey:NSLocaleIdentifier value:@"zh-Hans"];
    line("name", english);

    UIDevice *device = UIDevice.currentDevice;
    device.batteryMonitoringEnabled = YES;
    line("device", device.name);
    line("model", device.model);
    line("version", device.systemVersion);
    line("battery", [NSString stringWithFormat:@"%.2f/%ld", device.batteryLevel, (long)device.batteryState]);
    line("lowPower", @(NSProcessInfo.processInfo.lowPowerModeEnabled).stringValue);
    UITraitCollection *traits = UIScreen.mainScreen.traitCollection;
    UIWindow *window = UIApplication.sharedApplication.delegate.window;
    line("style", [NSString stringWithFormat:@"%ld/%ld", (long)traits.userInterfaceStyle, (long)window.traitCollection.userInterfaceStyle]);
    line("textSize", UIApplication.sharedApplication.preferredContentSizeCategory);
    line("bodyFont", [NSString stringWithFormat:@"%.1f", [UIFont preferredFontForTextStyle:UIFontTextStyleBody].pointSize]);
    line("bold", @(UIAccessibilityIsBoldTextEnabled()).stringValue);
    line("reduceMotion", @(UIAccessibilityIsReduceMotionEnabled()).stringValue);
    line("contrast", @(UIAccessibilityDarkerSystemColorsEnabled()).stringValue);
    line("direction", @(UIApplication.sharedApplication.userInterfaceLayoutDirection).stringValue);
    line("keyboards", joined([UITextInputMode.activeInputModes valueForKey:@"primaryLanguage"]));
    puts("done");
    fflush(stdout);
}

@interface RegionDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation RegionDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.backgroundColor = UIColor.systemBackgroundColor;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    dispatch_async(dispatch_get_main_queue(), ^{
        report();
        const char *stay = getenv("REGION_STAY_SECONDS");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((stay ? atof(stay) : 0) * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{ exit(0); });
    });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, @"RegionDelegate");
    }
}
