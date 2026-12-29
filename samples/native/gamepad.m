// Observe a controller using only the application-facing framework.
#import <CoreHaptics/CoreHaptics.h>
#import <GameController/GameController.h>
#import <UIKit/UIKit.h>

static CHHapticEngine *engine;
static id<CHHapticPatternPlayer> player;

// B = a transient, X = one second at 0.6 on the left handle, Y = six seconds at full strength on both.
static void rumble(GCController *controller, NSString *locality, BOOL transient, float strength, double seconds) {
    NSError *error = nil;
    if (engine) [engine stopWithCompletionHandler:nil];
    engine = [controller.haptics createEngineWithLocality:locality];
    engine.stoppedHandler = ^(CHHapticEngineStoppedReason reason) {
        printf("gamepad engine stopped reason=%ld\n", (long)reason);
        fflush(stdout);
    };
    BOOL started = [engine startAndReturnError:&error];
    CHHapticEvent *event = [[CHHapticEvent alloc]
        initWithEventType:transient ? CHHapticEventTypeHapticTransient : CHHapticEventTypeHapticContinuous
        parameters:@[[[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity
                                                                   value:strength]]
        relativeTime:0 duration:seconds];
    CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[event] parameters:@[] error:&error];
    player = [engine createPlayerWithPattern:pattern error:&error];
    BOOL playing = [player startAtTime:0 error:&error];
    printf("gamepad engine=%d started=%d playing=%d error=%s\n", engine != nil, started, playing,
           error.description.UTF8String ?: "none");
    fflush(stdout);
}

// A controller has no player until the App gives it one (GCController.h). As games do: the lowest free one.
static void place(GCController *controller) {
    if (controller.playerIndex != GCControllerPlayerIndexUnset) return;
    NSMutableIndexSet *taken = [NSMutableIndexSet indexSet];
    for (GCController *other in GCController.controllers)
        if (other.playerIndex != GCControllerPlayerIndexUnset) [taken addIndex:other.playerIndex];
    NSUInteger index = 0;
    while ([taken containsIndex:index]) ++index;
    controller.playerIndex = index;
    printf("gamepad unset, now %ld\n", (long)controller.playerIndex);
}

static void listControllers(const char *reason) {
    // The array has no order. The test gives each pad another battery level, rising with the slot.
    for (GCController *controller in [GCController.controllers sortedArrayUsingComparator:^(GCController *a, GCController *b) {
             return [@(a.battery.batteryLevel) compare:@(b.battery.batteryLevel)];
         }]) place(controller);
    NSArray<GCController *> *devices = GCController.controllers;
    printf("gamepad %s controllers=%lu\n", reason, (unsigned long)devices.count);
    for (GCController *controller in devices) {
        GCExtendedGamepad *pad = controller.extendedGamepad;
        long index = controller.playerIndex;
        printf("gamepad index=%ld category=%s battery=%.3f status=%ld haptics=%d\n",
               index, controller.productCategory.UTF8String, controller.battery ? controller.battery.batteryLevel : -1.f,
               controller.battery ? (long)controller.battery.batteryState : -1, controller.haptics != nil);
        __weak GCController *weakController = controller;
        printf("gamepad vendor=%s extended=%d snapshot=%d\n",
               controller.vendorName.UTF8String ?: "(null)", pad != nil, controller.isSnapshot);
        printf("gamepad localities=%s\n", [[[controller.haptics.supportedLocalities allObjects]
               sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@","].UTF8String ?: "(null)");
        // With the left of the direction pad held.
        __weak GCExtendedGamepad *weakPad = pad;
        void (^hold)(GCControllerButtonInput *, void (^)(void)) = ^(GCControllerButtonInput *with, void (^action)(void)) {
            with.pressedChangedHandler = ^(GCControllerButtonInput *button, float value, BOOL pressed) {
                if (pressed && weakPad.dpad.left.pressed) action();
            };
        };
        hold(pad.buttonB, ^{ rumble(weakController, GCHapticsLocalityDefault, YES, 1, 0); });
        hold(pad.buttonX, ^{ rumble(weakController, GCHapticsLocalityLeftHandle, NO, .6f, 1); });
        hold(pad.buttonY, ^{ rumble(weakController, GCHapticsLocalityDefault, NO, 1, 6); });
        hold(pad.leftShoulder, ^{ exit(0); }); // in the middle of a pattern
        pad.buttonA.pressedChangedHandler = ^(GCControllerButtonInput *button, float value, BOOL pressed) {
            printf("gamepad pad=%ld down=%d battery=%.3f\n", index, pressed,
                   weakController.battery.batteryLevel);
            printf("gamepad A %.3f pressed=%d\n", value, pressed);
            fflush(stdout);
        };
        pad.leftThumbstick.valueChangedHandler = ^(GCControllerDirectionPad *stick, float x, float y) {
            printf("gamepad left %.3f %.3f\n", x, y);
            fflush(stdout);
        };
        pad.valueChangedHandler = ^(GCExtendedGamepad *p, GCControllerElement *element) {
            printf("gamepad state A=%d BXY=%d%d%d dpad=%.0f,%.0f right=%.3f,%.3f "
                   "triggers=%.3f,%.3f shoulders=%d%d sticks=%d%d menu=%d%d\n",
                   p.buttonA.pressed, p.buttonB.pressed, p.buttonX.pressed, p.buttonY.pressed,
                   p.dpad.xAxis.value, p.dpad.yAxis.value,
                   p.rightThumbstick.xAxis.value, p.rightThumbstick.yAxis.value,
                   p.leftTrigger.value, p.rightTrigger.value, p.leftShoulder.pressed, p.rightShoulder.pressed,
                   p.leftThumbstickButton.pressed, p.rightThumbstickButton.pressed,
                   p.buttonMenu.pressed, p.buttonOptions.pressed);
            fflush(stdout);
        };
    }
    fflush(stdout);
}

@interface PadDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation PadDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.systemIndigoColor;
    [self.window makeKeyAndVisible];
    listControllers("launch");
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        listControllers("first");
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        for (NSString *name in @[GCControllerDidConnectNotification, GCControllerDidDisconnectNotification]) {
            [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) {
                GCController *pad = note.object;
                BOOL connect = [name isEqual:GCControllerDidConnectNotification];
                if (connect) place(pad);
                printf("gamepad notification %s index=%ld listed=%d main=%d\n", connect ? "connect" : "disconnect",
                       (long)pad.playerIndex, [GCController.controllers containsObject:pad], NSThread.isMainThread);
                listControllers(connect ? "connect" : "disconnect");
            }];
        }
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(PadDelegate.class));
    }
}
