#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef BUSY_TOUCH
#include <dlfcn.h>
#include <pthread.h>
// 21D61 UIApplication _enqueueHIDEvent: (0x18adf95f4). Observe the actual
// event on its way to UIKit while the main thread is inside touchesMoved:.
@interface UIApplication (InputProbe)
- (void)_enqueueHIDEvent:(CFTypeRef)event;
@end
@interface InputApplication : UIApplication
@end
static dispatch_semaphore_t releaseSeen;
static CFArrayRef (*eventChildren)(CFTypeRef);
static CFIndex (*eventInteger)(CFTypeRef,uint32_t);
static uint32_t (*eventType)(CFTypeRef);
@implementation InputApplication
- (void)_enqueueHIDEvent:(CFTypeRef)event {
    BOOL release = NO;
    if (releaseSeen && event && eventType(event) == 11) {
        CFArrayRef children = eventChildren(event);
        if (children && CFArrayGetCount(children) == 1) {
            CFTypeRef finger = CFArrayGetValueAtIndex(children,0);
            // IOHIDEventFieldDefs.h: UIKit checks IsBuiltIn on the hand,
            // independently of DigitizerIsDisplayIntegrated.
            if (!eventInteger(event,4)) {
                fprintf(stderr,"touch came from an external digitizer\n");
                exit(21);
            }
            // IOHIDEventTypes.h digitizer event mask and touch fields.
            release = eventType(finger) == 11 && (eventInteger(finger,(11u<<16)+7) & 2) &&
                !eventInteger(finger,(11u<<16)+9) && !pthread_main_np();
        }
    }
    [super _enqueueHIDEvent:event];
    if (release) dispatch_semaphore_signal(releaseSeen);
}
@end
#endif

@interface TouchTarget : UIView
@end
@implementation TouchTarget {
    UITouch *_contact;
    BOOL _moved;
#ifdef BUSY_TOUCH
    BOOL _cancelled;
#endif
}
- (void)check:(UITouch *)touch event:(UIEvent *)event phase:(UITouchPhase)phase x:(CGFloat)x y:(CGFloat)y {
    CGPoint location = [touch locationInView:self];
    if (touch.phase != phase || touch.view != self || touch.window != self.window ||
        ![[event touchesForWindow:self.window] containsObject:touch] ||
        fabs(location.x-x) > 1 || fabs(location.y-y) > 1) {
        fprintf(stderr,"unexpected touch phase=%ld location=(%.2f,%.2f)\n",(long)touch.phase,location.x,location.y);
        exit(9);
    }
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
#ifdef BUSY_TOUCH
    if (_contact) exit(18);
#endif
    _contact = touches.anyObject;
    [self check:_contact event:event phase:UITouchPhaseBegan x:25 y:40];
#ifdef PRESS_FRAMES
    self.backgroundColor = UIColor.blueColor;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC/3),dispatch_get_main_queue(),^{
        self.backgroundColor = UIColor.magentaColor;
    });
#endif
#ifdef BUSY_TOUCH
    if (_cancelled) { puts("second contact began"); fflush(stdout); return; }
#endif
    puts("mouse began"); fflush(stdout);
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *touch = touches.anyObject;
    if (touch != _contact) exit(10);
#ifdef CONTINUOUS_DRAG
    // The renderer may coalesce intermediate mouse moves. Every delivered
    // sample still belongs to this contact and stays on its straight path.
    CGPoint at = [touch locationInView:self];
    if (at.x < 24 || at.x > 41 || fabs((at.x-25)*26 - (at.y-40)*15) > 44) exit(12);
    [self check:touch event:event phase:UITouchPhaseMoved x:at.x y:at.y];
#else
    [self check:touch event:event phase:UITouchPhaseMoved x:40 y:66];
#endif
    _moved = YES;
#ifdef BUSY_TOUCH
    puts(_cancelled ? "second contact moved" : "mouse moved"); fflush(stdout);
    if (dispatch_semaphore_wait(releaseSeen, dispatch_time(DISPATCH_TIME_NOW, 2*NSEC_PER_SEC))) {
        fprintf(stderr,"release waited for the busy main thread\n");
        exit(14);
    }
    puts("release entered UIKit while main thread occupied"); fflush(stdout);
#else
    puts("mouse moved"); fflush(stdout);
#endif
}
#ifdef BUSY_TOUCH
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    UITouch *touch = touches.anyObject;
    if (_cancelled || !_moved || touch != _contact) exit(19);
    [self check:touch event:event phase:UITouchPhaseCancelled x:40 y:66];
    _cancelled = YES;
    _contact = nil;
    _moved = NO;
    puts("mouse cancelled in target view"); fflush(stdout);
}
#endif
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
#ifdef BUSY_TOUCH
    if (!_cancelled) exit(20);
#endif
    UITouch *touch = touches.anyObject;
    if (!_moved || touch != _contact) exit(11);
    [self check:touch event:event phase:UITouchPhaseEnded x:40 y:66];
    self.backgroundColor = UIColor.greenColor;
    puts("mouse ended in target view"); fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{ exit(0); });
}
@end

@interface MouseDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation MouseDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    vc.view.backgroundColor = UIColor.blackColor;
    TouchTarget *target = [[TouchTarget alloc] initWithFrame:CGRectMake(20,60,120,120)];
    target.backgroundColor = UIColor.redColor;
    [vc.view addSubview:target];
    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    printf("mouse scene ready orientation=%ld\n", (long)self.window.windowScene.interfaceOrientation);
    fflush(stdout);
}
@end

int main(int argc,char **argv) {
#ifdef BUSY_TOUCH
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit",RTLD_LAZY);
    if (!io) return 16;
    eventChildren = dlsym(io,"IOHIDEventGetChildren");
    eventInteger = dlsym(io,"IOHIDEventGetIntegerValue");
    eventType = dlsym(io,"IOHIDEventGetType");
    if (!eventChildren || !eventInteger || !eventType) return 17;
    releaseSeen = dispatch_semaphore_create(0);
    @autoreleasepool { return UIApplicationMain(argc,argv,NSStringFromClass(InputApplication.class),NSStringFromClass(MouseDelegate.class)); }
#else
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(MouseDelegate.class)); }
#endif
}
