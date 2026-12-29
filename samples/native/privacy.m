// What an App learns about each thing that a device asks its user for: the state before, and the answer to a request.
#import <AVFoundation/AVFoundation.h>
#import <AppTrackingTransparency/AppTrackingTransparency.h>
#import <Contacts/Contacts.h>
#import <EventKit/EventKit.h>
#import <MediaPlayer/MediaPlayer.h>
#import <Photos/Photos.h>
#import <Speech/Speech.h>
#include <stdio.h>

static dispatch_semaphore_t answered;
static void said(const char *what, long before, long answer, CFAbsoluteTime began, long after) {
    printf("%s: %ld, asked %ld, then %ld%s\n", what, before, answer, after, CFAbsoluteTimeGetCurrent() - began < 5 ? "" : ", late");
    fflush(stdout);
    dispatch_semaphore_signal(answered);
}

int main(void) {
    @autoreleasepool {
        answered = dispatch_semaphore_create(0);
        const char *names[] = {"photos", "add photos", "camera", "microphone", "contacts", "calendar", "reminders", "tracking", "music", "speech"};
        for (int i = 0; i < 10; ++i) {
            const CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
            const char *name = names[i];
            if (i < 2) {
                const PHAccessLevel level = i ? PHAccessLevelAddOnly : PHAccessLevelReadWrite;
                const long before = [PHPhotoLibrary authorizationStatusForAccessLevel:level];
                [PHPhotoLibrary requestAuthorizationForAccessLevel:level handler:^(PHAuthorizationStatus status) {
                    said(name, before, status, began, [PHPhotoLibrary authorizationStatusForAccessLevel:level]);
                }];
            } else if (i < 4) {
                AVMediaType type = i == 2 ? AVMediaTypeVideo : AVMediaTypeAudio;
                const long before = [AVCaptureDevice authorizationStatusForMediaType:type];
                [AVCaptureDevice requestAccessForMediaType:type completionHandler:^(BOOL granted) {
                    said(name, before, granted, began, [AVCaptureDevice authorizationStatusForMediaType:type]);
                }];
            } else if (i == 4) {
                const long before = [CNContactStore authorizationStatusForEntityType:CNEntityTypeContacts];
                [[CNContactStore new] requestAccessForEntityType:CNEntityTypeContacts completionHandler:^(BOOL granted, NSError *error) {
                    said(name, before, granted, began, [CNContactStore authorizationStatusForEntityType:CNEntityTypeContacts]);
                }];
            } else if (i < 7) {
                const EKEntityType type = i == 5 ? EKEntityTypeEvent : EKEntityTypeReminder;
                const long before = [EKEventStore authorizationStatusForEntityType:type];
                EKEventStore *store = [EKEventStore new];
                [store requestAccessToEntityType:type completion:^(BOOL granted, NSError *error) {
                    said(name, before, granted, began, [EKEventStore authorizationStatusForEntityType:type]);
                    (void)store;
                }];
            } else if (i == 7) {
                const long before = ATTrackingManager.trackingAuthorizationStatus;
                [ATTrackingManager requestTrackingAuthorizationWithCompletionHandler:^(ATTrackingManagerAuthorizationStatus status) {
                    said(name, before, status, began, ATTrackingManager.trackingAuthorizationStatus);
                }];
            } else if (i == 8) {
                const long before = MPMediaLibrary.authorizationStatus;
                [MPMediaLibrary requestAuthorization:^(MPMediaLibraryAuthorizationStatus status) {
                    said(name, before, status, began, MPMediaLibrary.authorizationStatus);
                }];
            } else {
                const long before = SFSpeechRecognizer.authorizationStatus;
                [SFSpeechRecognizer requestAuthorization:^(SFSpeechRecognizerAuthorizationStatus status) {
                    said(name, before, status, began, SFSpeechRecognizer.authorizationStatus);
                }];
            }
            if (dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC))) printf("%s: no answer\n", name);
        }
        printf("privacy done\n");
        return 0;
    }
}
