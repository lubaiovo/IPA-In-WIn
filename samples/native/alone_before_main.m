// While dyld runs the initializers of an App, the App has only its main thread. A thread of the system beside them may
// use what is not ready yet: AudioToolbox allocates with the operator new of the App, and that of Unity (MemoryManager,
// WPUnityModule 0x9b031fc) hands out its allocators only after a moment in which another caller reads a null pointer.
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#include <mach/mach.h>
#include <stdio.h>
#include <unistd.h>

static unsigned threads(void) {
    thread_act_array_t list;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) return 0;
    for (unsigned i = 0; i < count; ++i) mach_port_deallocate(mach_task_self(), list[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof(*list));
    return count;
}

static unsigned most;

__attribute__((constructor)) static void initialize(void) {
    for (int i = 0; i < 40; ++i) {
        const unsigned now = threads();
        if (now > most) most = now;
        usleep(5000);
    }
}

@interface AloneDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation AloneDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    AVAudioEngine* engine = [AVAudioEngine new]; // waits for the RemoteIO of the runner
    AudioComponentDescription wanted = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent found = AudioComponentFindNext(NULL, &wanted);
    UInt32 version = 0;
    AudioComponentGetVersion(found, &version);
    const BOOL same = AudioComponentInstanceGetComponent(engine.outputNode.audioUnit) == found;
    printf("threads before main: %u\nRemoteIO version %x, the engine's %s\n", most, version, same ? "is the same" : "is another");
    fflush(stdout);
    exit(0);
}
@end

int main(int argc, char** argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass([AloneDelegate class])); }
}
