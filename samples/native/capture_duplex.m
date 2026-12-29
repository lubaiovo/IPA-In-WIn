// Full duplex, driven by tests/verify_capture.py with the runner's 1 kHz tone.
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <mach/mach.h>

static void wait_ms(unsigned ms) {
    uint64_t until = clock_gettime_nsec_np(CLOCK_MONOTONIC) + ms * 1000000ULL;
    while (clock_gettime_nsec_np(CLOCK_MONOTONIC) < until)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, .01, false);
}

// Not the main queue: the probe runs in one of its blocks.
static NSOperationQueue *notices(void) {
    static NSOperationQueue *queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = [NSOperationQueue new]; queue.maxConcurrentOperationCount = 1; });
    return queue;
}

typedef struct {
    unsigned calls, frames, gaps, bad, last, min, max, audible, crossings, measured;
    unsigned breaks, first, latest, periods; // the unbroken stretch the tone is measured in
    bool negative;
    double sample;
    uint64_t host;
} Stats;

typedef struct {
    AudioUnit unit;
    Stats in, out;
    unsigned channels, rate;
    int16_t samples[8192 * 2];
    OSStatus error, outputError;
    unsigned notified, changed;
    bool stranger; // a listener got another unit than the App's
    bool pull;     // the output callback fetches the input
} Probe;

static void count(Stats *s, unsigned frames, double sample, uint64_t host, bool valid) {
    if (!valid || (s->calls && (sample <= s->sample || host <= s->host))) ++s->bad;
    if (s->calls && fabs(sample - s->sample - s->last) > .51) ++s->gaps;
    s->sample = sample;
    s->host = host;
    if (!s->calls || frames < s->min) s->min = frames;
    if (frames > s->max) s->max = frames;
    s->last = frames;
    s->calls++;
    s->frames += frames;
}

// Estimate the tone from buffer to buffer, for some hold little more than a
// period. A gap or silence ends the stretch.
static void finish(Stats *s) {
    if (s->periods >= 2) {
        s->crossings += s->periods - 1;
        s->measured += s->latest - s->first;
    }
    s->periods = 0;
    s->negative = false;
}

// After count(). Use a small hysteresis to reject noise around zero.
static void measure(Stats *s, const int16_t *pcm, const float *fp, unsigned stride, unsigned frames) {
    if (s->breaks != s->gaps + s->bad) {
        finish(s);
        s->breaks = s->gaps + s->bad;
    }
    unsigned heard = 0;
    for (unsigned i = 0, at = s->frames - frames; i < frames; ++i, ++at) {
        float v = fp ? fp[i * stride] : pcm[i * stride] / 32768.f;
        if (fabsf(v) > .001f) ++heard;
        if (v < -.001f) s->negative = true;
        if (s->negative && v > .001f) {
            s->negative = false;
            if (!s->periods++) s->first = at;
            s->latest = at;
        }
    }
    s->audible += heard;
    if (!heard) finish(s);
}

static OSStatus capture(void *context, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *t,
                        UInt32 bus, UInt32 frames, AudioBufferList *unused) {
    Probe *p = context;
    count(&p->in, frames, t->mSampleTime, t->mHostTime, (t->mFlags & 3) == 3);
    if (frames > 8192) return p->error = kAudioUnitErr_TooManyFramesToProcess;
    AudioBufferList list = {1, {{p->channels, frames * p->channels * 2, p->samples}}};
    OSStatus status = AudioUnitRender(p->unit, flags, t, 1, frames, &list);
    if (status) return p->error = status;
    if (list.mBuffers[0].mDataByteSize != frames * p->channels * 2 || !list.mBuffers[0].mData)
        return p->error = kAudio_ParamError;
    measure(&p->in, list.mBuffers[0].mData, NULL, p->channels, frames);
    return noErr;
}

static OSStatus play(void *context, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *t,
                     UInt32 bus, UInt32 frames, AudioBufferList *list) {
    Probe *p = context;
    unsigned start = p->out.frames;
    count(&p->out, frames, t->mSampleTime, t->mHostTime, (t->mFlags & 3) == 3);
    if (!list || list->mNumberBuffers != 1 || !list->mBuffers[0].mData ||
        list->mBuffers[0].mDataByteSize < frames * p->channels * 2) return p->outputError = kAudio_ParamError;
    int16_t *data = list->mBuffers[0].mData;
    for (unsigned i = 0; i < frames; ++i) {
        int16_t value = ((start + i) * 880 / p->rate) & 1 ? 3000 : -3000;
        for (unsigned c = 0; c < p->channels; ++c) *data++ = value;
    }
    AudioUnitRenderActionFlags mine = 0;
    if (p->pull) capture(p, &mine, t, 1, frames, NULL);
    return noErr;
}

static OSStatus notified(void *context, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *t,
                         UInt32 bus, UInt32 frames, AudioBufferList *list) {
    ++((Probe *)context)->notified;
    return noErr;
}

static void changed(void *context, AudioUnit unit, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement bus) {
    Probe *p = context;
    ++p->changed;
    p->stranger |= unit != p->unit;
}

// The rest of a line, which is printed at once: the runner writes to the same log.
static const char *show(Stats in, Stats out, double rate) {
    static char text[256];
    finish(&in);
    snprintf(text, sizeof(text), "in=%u/%u/%u-%u out=%u/%u/%u-%u bad=%u/%u gap=%u/%u audible=%u hz=%.1f",
        in.calls, in.frames, in.min, in.max, out.calls, out.frames, out.min, out.max,
        in.bad, out.bad, in.gaps, out.gaps, in.audible, in.measured ? in.crossings * rate / in.measured : 0);
    return text;
}

static BOOL session(AVAudioSession *s, NSString *mode, unsigned options, unsigned rate, unsigned ms) {
    NSError *error = nil;
    BOOL ok = [s setCategory:AVAudioSessionCategoryPlayAndRecord mode:mode options:options error:&error] &&
              [s setPreferredSampleRate:rate error:&error] && [s setPreferredIOBufferDuration:ms / 1000. error:&error] &&
              [s setActive:YES error:&error];
    printf("session mode=%s opts=%u req=%u/%u ok=%d code=%ld actual=%s/%lu/%.0f/%.3f\n",
           mode.UTF8String, options, rate, ms, ok, (long)error.code, s.mode.UTF8String,
           (unsigned long)s.categoryOptions, s.sampleRate, s.IOBufferDuration * 1000);
    return ok;
}

// The service refuses a category without input to whoever records at the moment, with AVAudioSessionErrorInsufficientPriority
// (21D61 MediaExperience cmsSetAudioCategory 0x199601e2c).
static void switch_to_playback(AVAudioSession *s, const char *when) {
    NSError *error = nil;
    BOOL ok = [s setCategory:AVAudioSessionCategoryPlayback error:&error];
    printf("%s playback=%d code=%ld\n", when, ok, (long)error.code);
}

// Late: everything else is set before the input is enabled.
// Pull: the output callback asks for as many frames of input as it has to fill, as a graph does that joins the two. The
// unit hands out only the exact size that has arrived in that cycle, and kAudioUnitErr_CannotDoInCurrentContext otherwise
// (21D61 libEmbeddedSystemAUs AUIOHelper::AudioInputProc 0x1fd908c90).
enum { Route = 1, Next = 2, Late = 4, Pull = 8 };

static void unit(AVAudioSession *s, OSType type, unsigned rate, unsigned channels, unsigned ms, unsigned how) {
    const BOOL route = how & Route, next = how & Next, late = how & Late, pull = how & Pull;
    const BOOL voice = type == kAudioUnitSubType_VoiceProcessingIO;
    if (!session(s, voice ? AVAudioSessionModeVoiceChat : AVAudioSessionModeDefault,
                 AVAudioSessionCategoryOptionDefaultToSpeaker, rate, ms)) return;
    AudioComponentDescription desc = {kAudioUnitType_Output, type, kAudioUnitManufacturer_Apple};
    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    if (component && next) component = AudioComponentFindNext(component, &desc);
    UInt32 version = 0, enabled = 1, bypass = UINT32_MAX, size = sizeof(bypass);
    if (component) AudioComponentGetVersion(component, &version);
    Probe *p = calloc(1, sizeof(*p));
    p->rate = rate;
    p->channels = channels;
    p->pull = pull;
    OSStatus status = component ? AudioComponentInstanceNew(component, &p->unit) : kAudio_ParamError;
    AudioUnit u = p->unit;
    const char *step = "new";
    unsigned bytes = 2 * channels;
    AudioStreamBasicDescription f = {rate, kAudioFormatLinearPCM, kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
                                     bytes, 1, bytes, channels, 16, 0}, input = {}, output = {};
    AURenderCallbackStruct receive = {capture, p}, send = {play, p};
#define TRY(name, call) if (!status) { step = name; status = (call); }
#define SET(name, prop, scope, bus, value) TRY(name, AudioUnitSetProperty(u, prop, scope, bus, &value, sizeof(value)))
    if (!late) SET("enableIn", kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, enabled);
    SET("enableOut", kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, enabled);
    SET("formatIn", kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, f);
    SET("formatOut", kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, f);
    if (!pull) SET("capture", kAudioOutputUnitProperty_SetInputCallback, kAudioUnitScope_Global, 1, receive);
    SET("render", kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, send);
    if (late) {
        TRY("notify", AudioUnitAddRenderNotify(u, notified, p));
        TRY("listen", AudioUnitAddPropertyListener(u, kAudioOutputUnitProperty_IsRunning, changed, p));
        SET("enableIn", kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, enabled);
    }
    TRY("init", AudioUnitInitialize(u));
    if (!status && voice) {
        TRY("bypass", AudioUnitGetProperty(u, kAUVoiceIOProperty_BypassVoiceProcessing, kAudioUnitScope_Global, 0, &bypass, &size));
    }
    size = sizeof(input);
    TRY("readIn", AudioUnitGetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 1, &input, &size));
    size = sizeof(output);
    TRY("readOut", AudioUnitGetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &output, &size));
    TRY("start", AudioOutputUnitStart(u));
    if (!status) {
        wait_ms(voice ? 1500 : 550);
        if (route) {
            TRY("pause", AudioOutputUnitStop(u));
            unsigned before = p->in.calls;
            wait_ms(150);
            printf("pause callbacks=%u\n", p->in.calls - before);
            TRY("resume", AudioOutputUnitStart(u));
            wait_ms(450);
            switch_to_playback(s, "switch recording");
            wait_ms(100);
            AudioOutputUnitStop(u);
            switch_to_playback(s, "switch stopped");
            wait_ms(400);
            session(s, AVAudioSessionModeDefault, 0, rate, ms);
            TRY("restart", AudioOutputUnitStart(u));
            wait_ms(550);
        }
        TRY("stop", AudioOutputUnitStop(u));
        if (late) {
            OSStatus again = AudioUnitSetProperty(u, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &enabled, sizeof(enabled));
            printf("late notified=%u changed=%u stranger=%d initialized=%d\n", p->notified, p->changed, p->stranger, (int)again);
        }
    }
    if (u) {
        AudioUnitUninitialize(u);
        AudioComponentInstanceDispose(u);
    }
    printf("duplex kind=%s v=%x req=%u/%u/%u step=%s status=%d render=%d rate=%.0f/%.0f bypass=%d %s\n",
           voice ? "vpio" : "rio", (unsigned)version, rate, channels, ms, step, (int)status,
           (int)(p->error ?: p->outputError), input.mSampleRate, output.mSampleRate, (int)bypass,
           show(p->in, p->out, input.mSampleRate));
    free(p);
    [s setActive:NO error:NULL];
#undef SET
#undef TRY
}

// Only a speaker: what a cycle costs its thread, and how many threads the App has while it plays.
typedef struct {
    unsigned calls, frames;
    uint64_t cpu, first, last;
} Play;

static OSStatus play_only(void *context, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *t,
                          UInt32 bus, UInt32 frames, AudioBufferList *list) {
    Play *p = context;
    p->last = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    if (++p->calls == 20) p->first = p->last; // past the start
    int16_t *data = list->mBuffers[0].mData;
    for (unsigned i = 0; i < frames; ++i, ++p->frames) data[i] = (p->frames * 880 / 48000) & 1 ? 3000 : -3000;
    return noErr;
}

static void play_alone(AVAudioSession *s) {
    NSError *error = nil;
    BOOL ok = [s setCategory:AVAudioSessionCategoryPlayback error:&error] && [s setPreferredSampleRate:48000 error:&error] &&
              [s setPreferredIOBufferDuration:.01 error:&error] && [s setActive:YES error:&error];
    AudioComponentDescription desc = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO, kAudioUnitManufacturer_Apple};
    AudioStreamBasicDescription f = {48000, kAudioFormatLinearPCM, kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
                                     2, 1, 2, 1, 16, 0};
    Play *p = calloc(1, sizeof(*p));
    AURenderCallbackStruct render = {play_only, p};
    AudioUnit u = NULL;
    OSStatus status = AudioComponentInstanceNew(AudioComponentFindNext(NULL, &desc), &u);
    if (!status) status = AudioUnitSetProperty(u, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &f, sizeof(f));
    if (!status) status = AudioUnitSetProperty(u, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &render, sizeof(render));
    if (!status) status = AudioUnitInitialize(u);
    if (!status) status = AudioOutputUnitStart(u);
    wait_ms(5000);
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t alive = 0;
    task_threads(mach_task_self(), &threads, &alive);
    for (unsigned i = 0; i < alive; ++i) mach_port_deallocate(mach_task_self(), threads[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)threads, alive * sizeof(*threads));
    if (u) AudioOutputUnitStop(u);
    printf("alone ok=%d status=%d calls=%u frames=%u threads=%u cpu_us=%.1f\n", ok, (int)status, p->calls,
           p->calls ? p->frames / p->calls : 0, (unsigned)alive, p->calls > 20 ? (p->last - p->first) / 1000. / (p->calls - 20) : 0);
    if (u) AudioComponentInstanceDispose(u);
    free(p);
}

// The engine connects its mixer to the output at 44.1 kHz unless told otherwise. Voice processing runs the hardware at
// the App's rate (21D61 AudioToolboxCore 0x1a614eb98), so starting it changes the format at the output; the engine then
// stops itself and tells the App, which has to start it again (AVAudioEngine.h, AVAudioEngineConfigurationChangeNotification;
// AVFAudio 0x1a12d0304).
// Joined: the input goes to the mixer, so the output callback pulls it (see Pull). Otherwise it only has a tap and arrives
// by the input callback (AVFAudio AVAudioEngineGraph::InputAvailable 0x1a12228e4) while the App plays something else, the
// way a call is made. VoiceFormat: the format of the voice up to the output, as Apple's AVEchoTouch does.
enum { Voice = 1, Joined = 2, VoiceFormat = 4 };

static void engine(AVAudioSession *s, unsigned how) {
    const BOOL voice = how & Voice;
    if (!session(s, voice ? AVAudioSessionModeVideoChat : AVAudioSessionModeDefault,
                 AVAudioSessionCategoryOptionDefaultToSpeaker, 48000, 10)) return;
    AVAudioEngine *e = [AVAudioEngine new];
    AVAudioInputNode *input = e.inputNode;
    __block NSError *error = nil;
    __block BOOL ok = !voice || [input setVoiceProcessingEnabled:YES error:&error];
    AVAudioFormat *format = [input outputFormatForBus:0];
    printf("processing ok=%d code=%ld enabled=%d channels=%u rate=%.0f\n", ok, (long)error.code,
           input.voiceProcessingEnabled, (unsigned)format.channelCount, format.sampleRate);
    if (!ok || !format.channelCount || !format.sampleRate) return;
    if (how & Joined) {
        [e connect:input to:e.mainMixerNode format:format];
    } else {
        AVAudioFormat *mono = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:format.sampleRate channels:1];
        const double rate = format.sampleRate;
        __block unsigned long at = 0;
        AVAudioSourceNode *other = [[AVAudioSourceNode alloc] initWithFormat:mono
            renderBlock:^OSStatus(BOOL *silence, const AudioTimeStamp *t, AVAudioFrameCount frames, AudioBufferList *list) {
            float *data = list->mBuffers[0].mData;
            for (unsigned i = 0; i < frames; ++i, ++at) data[i] = (unsigned long)(at * 880 / rate) & 1 ? .1f : -.1f;
            return noErr;
        }];
        [e attachNode:other];
        [e connect:other to:e.mainMixerNode format:mono];
    }
    if (how & VoiceFormat) [e connect:e.mainMixerNode to:e.outputNode format:format];
    __block Stats in = {}, out = {};
    __block unsigned changes = 0;
    id observer = [NSNotificationCenter.defaultCenter addObserverForName:AVAudioEngineConfigurationChangeNotification
        object:e queue:notices() usingBlock:^(NSNotification *note) {
        ++changes;
        if (e.running) return;
        in = out = (Stats){};
        ok = [e startAndReturnError:&error];
    }];
    [input installTapOnBus:0 bufferSize:1024 format:nil block:^(AVAudioPCMBuffer *buf, AVAudioTime *time) {
        count(&in, buf.frameLength, time.sampleTime, time.hostTime, time.sampleTimeValid && time.hostTimeValid);
        if (buf.floatChannelData) measure(&in, NULL, buf.floatChannelData[0], buf.stride, buf.frameLength);
    }];
    [e.mainMixerNode installTapOnBus:0 bufferSize:1024 format:nil block:^(AVAudioPCMBuffer *buf, AVAudioTime *time) {
        count(&out, buf.frameLength, time.sampleTime, time.hostTime, time.sampleTimeValid && time.hostTimeValid);
    }];
    ok = [e startAndReturnError:&error];
    if (ok) wait_ms(1800);
    printf("engine changes=%u running=%d\n", changes, e.running);
    [NSNotificationCenter.defaultCenter removeObserver:observer];
    [e stop];
    [input removeTapOnBus:0];
    [e.mainMixerNode removeTapOnBus:0];
    printf("engine duplex ok=%d code=%ld rate=%.0f %s\n", ok, (long)error.code, format.sampleRate, show(in, out, format.sampleRate));
}

// Exercise session changes separately so a failed duplex Start does not
// hide capture lifecycle errors. The host posts power and close events.
static void events(AVAudioSession *s) {
    NSError *error = nil;
    if (![s setCategory:AVAudioSessionCategoryRecord error:&error] || ![s setActive:YES error:&error]) {
        printf("events failed session=%ld\n", (long)error.code);
        return;
    }
    NSURL *url = [[NSURL fileURLWithPath:NSTemporaryDirectory()] URLByAppendingPathComponent:@"route.caf"];
    static AVAudioRecorder *recorder;
    recorder = [[AVAudioRecorder alloc] initWithURL:url settings:@{AVFormatIDKey: @(kAudioFormatLinearPCM),
        AVSampleRateKey: @48000, AVNumberOfChannelsKey: @1} error:&error];
    recorder.meteringEnabled = YES;
    if (![recorder record]) {
        printf("events failed record=0 initError=%ld\n", (long)error.code);
        return;
    }
    wait_ms(700);
    [recorder pause];
    double paused = recorder.currentTime;
    wait_ms(200);
    printf("events pause=%d stable=%d\n", !recorder.recording, recorder.currentTime == paused);
    BOOL resumed = [recorder record];
    wait_ms(500);
    [recorder updateMeters];
    printf("events resume=%d level=%.1f\n", resumed, [recorder averagePowerForChannel:0]);
    switch_to_playback(s, "events recording");
    [recorder stop];
    switch_to_playback(s, "events stopped");
    wait_ms(500);
    if (![s setCategory:AVAudioSessionCategoryRecord error:&error] || ![s setActive:YES error:&error]) {
        printf("events failed restore=%ld\n", (long)error.code);
        return;
    }
    printf("events holding=%d\n", [recorder record]);
}

void capture_duplex(AVAudioSession *s, const char *which) {
    if (!strcmp(which, "route") || !strcmp(which, "events")) {
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserverForName:AVAudioSessionRouteChangeNotification object:s queue:notices()
                        usingBlock:^(NSNotification *note) {
            printf("events routeReason=%ld\n", (long)[note.userInfo[AVAudioSessionRouteChangeReasonKey] integerValue]);
        }];
        [center addObserverForName:AVAudioSessionInterruptionNotification object:s queue:notices()
                        usingBlock:^(NSNotification *note) {
            printf("events interruption=%ld\n", (long)[note.userInfo[AVAudioSessionInterruptionTypeKey] integerValue]);
        }];
    }
    if (!strcmp(which, "events")) {
        events(s);
        return;
    }
    if (!strcmp(which, "alone")) {
        play_alone(s);
    } else if (!strcmp(which, "modes")) {
        for (NSString *mode in @[AVAudioSessionModeDefault, AVAudioSessionModeVoiceChat, AVAudioSessionModeVideoChat,
                                 AVAudioSessionModeGameChat]) {
            for (unsigned options = 0; options < 4; ++options) {
                session(s, mode, (options & 1 ? AVAudioSessionCategoryOptionMixWithOthers : 0) |
                        (options & 2 ? AVAudioSessionCategoryOptionDefaultToSpeaker : 0), 48000, 10);
                [s setActive:NO error:NULL];
            }
        }
    } else if (!strcmp(which, "engine")) engine(s, Voice | Joined);
    else if (!strcmp(which, "echo")) engine(s, Voice | Joined | VoiceFormat);
    else if (!strcmp(which, "call")) engine(s, Voice | VoiceFormat);
    else if (!strcmp(which, "tap")) engine(s, Joined);
    else if (!strcmp(which, "vpio")) unit(s, kAudioUnitSubType_VoiceProcessingIO, 48000, 1, 10, 0);
    else if (!strcmp(which, "route")) unit(s, kAudioUnitSubType_RemoteIO, 48000, 1, 10, Route);
    else if (!strcmp(which, "rio-pull")) unit(s, kAudioUnitSubType_RemoteIO, 48000, 1, 10, Pull);
    else if (!strcmp(which, "vpio-pull")) unit(s, kAudioUnitSubType_VoiceProcessingIO, 48000, 1, 10, Pull);
    else if (!strcmp(which, "late")) unit(s, kAudioUnitSubType_RemoteIO, 48000, 1, 10, Late);
    else {
        const unsigned rates[] = {48000, 44100, 16000};
        for (unsigned r = 0; r < 3; r++)
            for (unsigned c = 1; c <= 2; c++)
                for (unsigned ms = 5; ms <= 20; ms *= 2)
                    unit(s, kAudioUnitSubType_RemoteIO, rates[r], c, ms, strcmp(which, "next") ? 0 : Next);
    }
    [s setActive:NO error:NULL];
    wait_ms(500);
    puts("duplex done");
    exit(0);
}
