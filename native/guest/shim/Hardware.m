// Hardware that this device does not have: motion sensors and a haptic actuator.
//
// 21D61 CoreMotion takes the answer from tables of the known iPhones, by the product-id of the device tree
// (0x194cfb55c). Of an iPhone 14 Pro Max it says that all sensors are there, of a model without a device tree that only the gyro
// is, and then no sample ever comes. An App that asks first, as Apple's documentation wants, shows a game steered by tilting that
// cannot be steered. CoreMotion knows a platform without sensors too (0x194cfc150); each class method below asks for that
// first and answers NO. This is that answer. The start methods are quiet then (-[CMMotionManager
// startDeviceMotionUpdatesPrivateUsingReferenceFrame:toQueue:withHandler:] 0x194d2fbc8) and the data properties are nil.
//
// CoreHaptics asks +[AVHapticPlayer supportsHaptics] and supportsAudio once (0x1b8c0b378) for capabilitiesForHardware. The haptic
// server in audiomxd has no output device here, so an engine cannot be made, and the App got the unexplained error '!cat'.
// With both answers NO -initAndReturnError: gives CHHapticErrorCodeNotSupported, -4809 (0x1b8c4308c).
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

static NSUInteger none(id self, SEL command) { return 0; } // NO, and an empty set of reference frames

static void missing(const char *name, BOOL classMethod, const char *selector) {
    Class owner = objc_lookUpClass(name);
    if (!owner) return; // the framework is not loaded: both come with UIKit
    Method method = (classMethod ? class_getClassMethod : class_getInstanceMethod)(owner, sel_registerName(selector));
    const char *types = method ? method_getTypeEncoding(method) : "";
    if (!strcmp(types, "B16@0:8") || !strcmp(types, "Q16@0:8")) {
        method_setImplementation(method, (IMP)none);
        return;
    }
    NSString *text = [NSString stringWithFormat:@"%c[%s %s]", classMethod ? '+' : '-', name, selector];
    ipa_bridge(2, (uintptr_t)text.UTF8String, 0, 0);
}

void ipa_install_hardware(void) {
    missing("CMMotionManager", NO, "isAccelerometerAvailable");
    missing("CMMotionManager", NO, "isGyroAvailable");
    missing("CMMotionManager", NO, "isMagnetometerAvailable");
    missing("CMMotionManager", NO, "isDeviceMotionAvailable");
    missing("CMMotionManager", YES, "availableAttitudeReferenceFrames");
    missing("CMPedometer", YES, "isStepCountingAvailable");
    missing("CMPedometer", YES, "isDistanceAvailable");
    missing("CMPedometer", YES, "isFloorCountingAvailable");
    missing("CMPedometer", YES, "isPaceAvailable");
    missing("CMPedometer", YES, "isCadenceAvailable");
    missing("CMPedometer", YES, "isPedometerEventTrackingAvailable");
    missing("CMStepCounter", YES, "isStepCountingAvailable");
    missing("CMMotionActivityManager", YES, "isActivityAvailable");
    missing("CMAltimeter", YES, "isRelativeAltitudeAvailable");
    missing("CMAltimeter", YES, "isAbsoluteAltitudeAvailable");
    missing("CMSensorRecorder", YES, "isAccelerometerRecordingAvailable");
    missing("AVHapticPlayer", YES, "supportsHaptics");
    missing("AVHapticPlayer", YES, "supportsAudio");
}
