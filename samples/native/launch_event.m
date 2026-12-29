// A notification that starts a job. 21D61 LaunchDaemons/com.apple.TextInput.kbd.plist and com.apple.geod.plist
// subscribe to names of com.apple.notifyd.matching; launchd starts the job for the event when it is not running.
#import <Foundation/Foundation.h>
#include <notify.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char** argv) {
    // notifyd takes the subscriptions from launchd when it starts: a token of our own shows that it answers.
    int token = 0;
    uint64_t state = 0;
    const uint32_t registered = notify_register_check("dev.ipaworkbench.launch-event", &token);
    notify_set_state(token, 617);
    notify_get_state(token, &state);
    printf("notifyd answers %u state %llu\n", registered, (unsigned long long)state);
    sleep(1);
    for (int i = 1; i < argc; ++i) {
        printf("post %s %u\n", argv[i], notify_post(argv[i]));
        fflush(stdout);
    }
    // The publisher asks launchd on its own queue; the job starts behind it.
    sleep(4);
    notify_get_state(token, &state);
    printf("still answers %llu\nlaunch event finished\n", (unsigned long long)state);
    fflush(stdout);
    return 0;
}
