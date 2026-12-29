#import <AVFAudio/AVFAudio.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);

// AVAudioSession is process-wide. Preserve its real sharedInstance object;
// replace the methods whose playback policies belong to the host endpoint.
static NSString *category = @"AVAudioSessionCategorySoloAmbient";
static NSUInteger category_options;
static double preferred_rate, preferred_duration;
static double device_rate;
static BOOL active;

// To record is the business of the audio service, which has the microphone and asks for the permission (--microphone).
// From the first category that records on, or the first use of an input, it learns of every change, so that it also
// leaves the microphone again, and it answers for the rate and the buffers.
static BOOL may_record, served; // served: under @synchronized(session)
static Class session_class;
static BOOL (*service_category)(id, SEL, NSString *, NSString *, NSUInteger, NSError **);
static BOOL (*service_category_policy)(id, SEL, NSString *, NSString *, NSUInteger, NSUInteger, NSError **);
static BOOL (*service_active)(id, SEL, BOOL, NSUInteger, NSError **);
static BOOL (*service_set_rate)(id, SEL, double, NSError **), (*service_set_duration)(id, SEL, double, NSError **);
static double (*service_rate)(id, SEL), (*service_preferred_rate)(id, SEL);
static double (*service_duration)(id, SEL), (*service_preferred_duration)(id, SEL);

static BOOL records(NSString *value) {
    return may_record && ([value isEqualToString:AVAudioSessionCategoryRecord] ||
                          [value isEqualToString:AVAudioSessionCategoryPlayAndRecord]);
}

static double endpoint_rate(void) {
    return (double)ipa_bridge(IPAAudioRate, 0, 0, 0);
}

static BOOL session_error(NSError **error, NSInteger code) {
    if (error) *error = [NSError errorWithDomain:NSOSStatusErrorDomain code:code userInfo:nil];
    return NO;
}

static NSString *get_category(id self, SEL cmd) {
    @synchronized(self) { return category; }
}

static NSUInteger get_category_options(id self, SEL cmd) {
    @synchronized(self) { return category_options; }
}

static BOOL is_served(id self) {
    @synchronized(self) { return served; }
}

// What the App has set before the service began to manage the session.
static void catch_up(id self) {
    double rate, duration;
    BOOL enabled;
    @synchronized(self) { rate = preferred_rate, duration = preferred_duration, enabled = active; }
    NSError *error = nil;
    if ((rate && !service_set_rate(self, @selector(setPreferredSampleRate:error:), rate, &error)) ||
        (duration && !service_set_duration(self, @selector(setPreferredIOBufferDuration:error:), duration, &error)) ||
        (enabled && !service_active(self, @selector(setActive:withOptions:error:), YES, 0, &error)))
        fprintf(stderr, "[audio] the audio service refuses the earlier session: %ld\n", (long)error.code);
}

// policy < 0: the methods without one.
static BOOL set_served_category(id self, BOOL first, NSString *value, NSString *mode, NSInteger policy,
                                NSUInteger options, NSError **error) {
    // Not under the lock: it asks the service, which may ask the session in turn.
    const BOOL set = policy < 0 ? service_category(self, @selector(setCategory:mode:options:error:), value, mode, options, error) :
        service_category_policy(self, @selector(setCategory:mode:routeSharingPolicy:options:error:), value, mode,
                                (NSUInteger)policy, options, error);
    @synchronized(self) {
        if (set) {
            category = [value copy];
            category_options = options;
            served = YES;
        }
    }
    if (set && first) catch_up(self);
    return set;
}

static BOOL set_category_policy(id self, SEL cmd, NSString *value, NSString *mode, NSUInteger policy,
                                NSUInteger options, NSError **error) {
    const BOOL serve = is_served(self);
    if (serve || records(value)) return set_served_category(self, !serve, value, mode, (NSInteger)policy, options, error);
    return service_category_policy(self, cmd, value, mode, policy, options, error);
}

static BOOL set_category_mode(id self, SEL cmd, NSString *value, NSString *mode, NSUInteger options, NSError **error) {
    const BOOL serve = is_served(self);
    if (serve || records(value)) return set_served_category(self, !serve, value, mode, -1, options, error);
    if (![value isEqualToString:AVAudioSessionCategoryAmbient] &&
        ![value isEqualToString:AVAudioSessionCategorySoloAmbient] &&
        ![value isEqualToString:AVAudioSessionCategoryPlayback])
        return session_error(error, AVAudioSessionErrorCodeIncompatibleCategory);
    if (![mode isEqualToString:AVAudioSessionModeDefault] ||
        (options & ~AVAudioSessionCategoryOptionMixWithOthers))
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) {
        category = [value copy];
        category_options = options;
    }
    return YES;
}

static BOOL set_category_options(id self, SEL cmd, NSString *value, NSUInteger options, NSError **error) {
    return set_category_mode(self, cmd, value, AVAudioSessionModeDefault, options, error);
}

static BOOL set_category(id self, SEL cmd, NSString *value, NSError **error) {
    return set_category_options(self, cmd, value, 0, error);
}

static BOOL set_active_options(id self, SEL cmd, BOOL enabled, NSUInteger options, NSError **error) {
    if (is_served(self) && !service_active(self, @selector(setActive:withOptions:error:), enabled, options, error)) return NO;
    if (options & ~AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation)
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) {
        if (enabled) {
            double rate = endpoint_rate();
            if (rate <= 0) return session_error(error, AVAudioSessionErrorCodeResourceNotAvailable);
            device_rate = rate;
        }
        active = enabled;
    }
    return YES;
}

static BOOL set_active(id self, SEL cmd, BOOL enabled, NSError **error) {
    return set_active_options(self, cmd, enabled, 0, error);
}

static double get_rate(id self, SEL cmd) {
    if (is_served(self)) return service_rate(self, @selector(sampleRate));
    @synchronized(self) {
        if (!active || !device_rate) device_rate = endpoint_rate();
        return device_rate;
    }
}

static BOOL set_preferred_rate(id self, SEL cmd, double rate, NSError **error) {
    if (is_served(self)) return service_set_rate(self, cmd, rate, error);
    if (!isfinite(rate) || rate < 8000 || rate > 192000)
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) { preferred_rate = rate; }
    return YES;
}

static double get_preferred_rate(id self, SEL cmd) {
    if (is_served(self)) return service_preferred_rate(self, cmd);
    @synchronized(self) { return preferred_rate; }
}

static BOOL set_preferred_duration(id self, SEL cmd, double duration, NSError **error) {
    if (is_served(self)) return service_set_duration(self, cmd, duration, error);
    if (!isfinite(duration) || duration <= 0)
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) { preferred_duration = duration; }
    return YES;
}

static double get_preferred_duration(id self, SEL cmd) {
    if (is_served(self)) return service_preferred_duration(self, cmd);
    @synchronized(self) { return preferred_duration; }
}

static double get_duration(id self, SEL cmd) {
    if (is_served(self)) return service_duration(self, cmd);
    double rate = get_rate(self, cmd);
    return rate > 0 ? (double)IPA_AUDIO_PREFERRED_FRAMES / rate : 0;
}

// AudioOutput.m
bool ipa_audio_input(void) { return may_record; }

bool ipa_audio_session_served(void) {
    return may_record && is_served([session_class sharedInstance]);
}

// An input is enabled whose session may not record. The service decides what comes of that, as on a device, so it has
// to know the category too.
bool ipa_audio_session_serve(void) {
    if (!may_record) return false;
    id self = [session_class sharedInstance];
    NSString *value;
    NSUInteger options;
    @synchronized(self) {
        if (served) return true;
        value = category, options = category_options;
    }
    NSError *error = nil;
    if (set_served_category(self, YES, value, AVAudioSessionModeDefault, -1, options, &error)) return true;
    fprintf(stderr, "[audio] the audio service refuses the category: %ld\n", (long)error.code);
    return false;
}

void ipa_install_audio_session(void) {
    Class session = session_class = objc_lookUpClass("AVAudioSession");
    if (!session) return;
    static const struct { const char *name; IMP replacement; } overrides[] = {
        {"category", (IMP)get_category},
        {"categoryOptions", (IMP)get_category_options},
        {"setCategory:error:", (IMP)set_category},
        {"setCategory:withOptions:error:", (IMP)set_category_options},
        {"setCategory:mode:options:error:", (IMP)set_category_mode},
        {"setCategory:mode:routeSharingPolicy:options:error:", (IMP)set_category_policy},
        {"setActive:error:", (IMP)set_active},
        {"setActive:withOptions:error:", (IMP)set_active_options},
        {"sampleRate", (IMP)get_rate},
        {"setPreferredSampleRate:error:", (IMP)set_preferred_rate},
        {"preferredSampleRate", (IMP)get_preferred_rate},
        {"setPreferredIOBufferDuration:error:", (IMP)set_preferred_duration},
        {"preferredIOBufferDuration", (IMP)get_preferred_duration},
        {"IOBufferDuration", (IMP)get_duration},
    };
    // IPA_AUDIO_INPUT: the runner has an input device, whether or not the App may listen. Older ones have it only with
    // a microphone the App may ask for.
    may_record = getenv("IPA_AUDIO_INPUT") || getenv("IPA_MICROPHONE");
    static const struct { const char *name; void *original; } originals[] = {
        {"setCategory:mode:options:error:", &service_category},
        {"setCategory:mode:routeSharingPolicy:options:error:", &service_category_policy},
        {"setActive:withOptions:error:", &service_active},
        {"sampleRate", &service_rate},
        {"setPreferredSampleRate:error:", &service_set_rate},
        {"preferredSampleRate", &service_preferred_rate},
        {"setPreferredIOBufferDuration:error:", &service_set_duration},
        {"preferredIOBufferDuration", &service_preferred_duration},
        {"IOBufferDuration", &service_duration},
    };
    for (unsigned i = 0; i < sizeof(originals) / sizeof(originals[0]); ++i) {
        const IMP original = class_getMethodImplementation(session, sel_registerName(originals[i].name));
        memcpy(originals[i].original, &original, sizeof(original));
    }
    for (unsigned i = 0; i < sizeof(overrides) / sizeof(overrides[0]); ++i) {
        Method method = class_getInstanceMethod(session, sel_registerName(overrides[i].name));
        if (method) method_setImplementation(method, overrides[i].replacement);
    }
}
