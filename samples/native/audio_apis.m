// The sound APIs games use besides RemoteIO: AVAudioPlayer with an in-memory
// WAV, an AudioQueue output queue, an OpenAL source, and AVPlayer with a WAV
// file. Each must advance its playback position; argv[1] selects one
// ("player", "queue", "openal", "avplayer", "engine"),
// and AVAudioEngine playing a PCM buffer. "queue-reset" plays a queue, kills
// audiomxd through launchd and plays again once media services were reset.
#include <dlfcn.h>
#include <unistd.h>
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#define OPENAL_DEPRECATED
#include <OpenAL/al.h>
#include <OpenAL/alc.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

enum { RATE = 44100 };

static void tone(int16_t *out, size_t frames, size_t start) {
    for (size_t i = 0; i < frames; ++i) out[i] = (int16_t)(8000 * sin(2 * M_PI * 440 * (double)(start + i) / RATE));
}

static NSData *wav(double seconds) {
    const uint32_t frames = (uint32_t)(RATE * seconds), bytes = frames * 2;
    NSMutableData *data = [NSMutableData dataWithLength:44 + bytes];
    uint8_t *p = data.mutableBytes;
    const uint32_t riff = 36 + bytes, fmt_size = 16, rate = RATE, byte_rate = RATE * 2;
    const uint16_t pcm = 1, channels = 1, align = 2, bits = 16;
    memcpy(p, "RIFF", 4); memcpy(p + 4, &riff, 4); memcpy(p + 8, "WAVEfmt ", 8);
    memcpy(p + 16, &fmt_size, 4); memcpy(p + 20, &pcm, 2); memcpy(p + 22, &channels, 2);
    memcpy(p + 24, &rate, 4); memcpy(p + 28, &byte_rate, 4); memcpy(p + 32, &align, 2); memcpy(p + 34, &bits, 2);
    memcpy(p + 36, "data", 4); memcpy(p + 40, &bytes, 4);
    tone((int16_t *)(p + 44), frames, 0);
    return data;
}

static int player(void) {
    NSError *error = nil;
    AVAudioPlayer *player = [[AVAudioPlayer alloc] initWithData:wav(2) error:&error];
    if (!player) { printf("AVAudioPlayer: %s\n", error.description.UTF8String); return 1; }
    const BOOL prepared = [player prepareToPlay], played = [player play];
    [NSThread sleepForTimeInterval:0.6];
    const double position = player.currentTime;
    printf("AVAudioPlayer prepared %d play %d playing %d duration %.2f position %.2f\n", prepared, played,
           player.isPlaying, player.duration, position);
    [player stop];
    return !(played && position > 0.2 && position < 1.5);
}

static volatile int queue_callbacks;
static size_t queue_frames;
static void refill(void *user, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    const size_t frames = buffer->mAudioDataBytesCapacity / 2;
    tone(buffer->mAudioData, frames, queue_frames);
    queue_frames += frames;
    buffer->mAudioDataByteSize = (UInt32)(frames * 2);
    AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
    ++queue_callbacks;
}

static int queue(void) {
    AudioStreamBasicDescription format = {RATE, kAudioFormatLinearPCM,
        kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked, 2, 1, 2, 1, 16, 0};
    AudioQueueRef queue = NULL;
    OSStatus status = AudioQueueNewOutput(&format, refill, NULL, NULL, NULL, 0, &queue);
    if (status) { printf("AudioQueueNewOutput: %d\n", (int)status); return 1; }
    for (int i = 0; i < 3; ++i) {
        AudioQueueBufferRef buffer = NULL;
        status = AudioQueueAllocateBuffer(queue, 4096, &buffer);
        if (status) { printf("AudioQueueAllocateBuffer: %d\n", (int)status); return 1; }
        refill(NULL, queue, buffer);
    }
    queue_callbacks = 0;
    status = AudioQueueStart(queue, NULL);
    if (status) { printf("AudioQueueStart: %d\n", (int)status); return 1; }
    [NSThread sleepForTimeInterval:1.0];
    AudioTimeStamp time = {0};
    const OSStatus timed = AudioQueueGetCurrentTime(queue, NULL, &time, NULL);
    printf("AudioQueue callbacks %d sample time %.0f (status %d)\n", queue_callbacks, time.mSampleTime, (int)timed);
    AudioQueueStop(queue, true);
    AudioQueueDispose(queue, true);
    // 1 s of 2048-frame buffers at 44.1 kHz is about 21 callbacks.
    return !(queue_callbacks >= 10 && !timed && time.mSampleTime > RATE / 2);
}

// The local iOS SDK exports libxpc through libSystem but omits xpc/xpc.h.
typedef struct _xpc_object_s *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern void xpc_release(xpc_object_t);

// launchd routine 812 (xpc_connection_kill): signal the job of a service.
static int signal_job(const char *name, int64_t signal) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return -1;
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_uint64(request, "type", 5);
    xpc_dictionary_set_uint64(request, "handle", getpid());
    xpc_dictionary_set_string(request, "name", name);
    xpc_dictionary_set_int64(request, "signal", signal);
    int result = call(812, request, &reply);
    if (reply) xpc_release(reply);
    xpc_release(request);
    return result;
}

// When the media server dies, AVAudioSession posts "were lost", then "were
// reset" once a new one runs; the app then builds its audio objects again.
static int queue_reset(void) {
    if (queue()) return 1;
    __block volatile int lost = 0, reset = 0;
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    id lost_observer = [center addObserverForName:AVAudioSessionMediaServicesWereLostNotification object:nil queue:nil
                                       usingBlock:^(NSNotification *note) { lost = 1; }];
    id reset_observer = [center addObserverForName:AVAudioSessionMediaServicesWereResetNotification object:nil queue:nil
                                        usingBlock:^(NSNotification *note) { reset = 1; }];
    const int killed = signal_job("com.apple.audio.AudioQueueServer", 9);
    // The session posts on the main queue: keep the main run loop turning.
    for (int i = 0; i < 300 && !reset; ++i) [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
    printf("audiomxd killed %d, media services lost %d reset %d\n", killed, lost, reset);
    [center removeObserver:lost_observer];
    [center removeObserver:reset_observer];
    if (killed || !reset) return 1;
    return queue();
}

static int openal(void) {
    ALCdevice *device = alcOpenDevice(NULL);
    if (!device) { printf("alcOpenDevice failed\n"); return 1; }
    ALCcontext *context = alcCreateContext(device, NULL);
    if (!context || !alcMakeContextCurrent(context)) { printf("alcCreateContext failed\n"); return 1; }
    enum { FRAMES = RATE * 2 };
    static int16_t samples[FRAMES];
    tone(samples, FRAMES, 0);
    ALuint buffer = 0, source = 0;
    alGenBuffers(1, &buffer);
    alBufferData(buffer, AL_FORMAT_MONO16, samples, sizeof samples, RATE);
    alGenSources(1, &source);
    alSourcei(source, AL_BUFFER, (ALint)buffer);
    alSourcePlay(source);
    [NSThread sleepForTimeInterval:0.6];
    ALint state = 0, offset = 0;
    alGetSourcei(source, AL_SOURCE_STATE, &state);
    alGetSourcei(source, AL_SAMPLE_OFFSET, &offset);
    const ALenum error = alGetError();
    printf("OpenAL state %#x offset %d error %#x\n", state, offset, error);
    alSourceStop(source);
    alDeleteSources(1, &source);
    alDeleteBuffers(1, &buffer);
    alcMakeContextCurrent(NULL);
    alcDestroyContext(context);
    alcCloseDevice(device);
    return !(state == AL_PLAYING && offset > RATE / 5 && offset < RATE * 3 / 2 && error == AL_NO_ERROR);
}

static int avplayer(void) {
    NSURL *url = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"tone.wav"]];
    if (![wav(3) writeToURL:url atomically:YES]) { printf("cannot write %s\n", url.path.UTF8String); return 1; }
    AVPlayer *player = [AVPlayer playerWithURL:url];
    [player play];
    double position = 0;
    // The playback daemons start on first use here, so allow them time.
    for (int i = 0; i < 600 && position <= 0.3 && player.currentItem.status != AVPlayerItemStatusFailed; ++i) {
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
        position = CMTimeGetSeconds(player.currentTime);
    }
    printf("AVPlayer status %ld item %ld rate %.1f position %.2f error %s\n", (long)player.status,
           (long)player.currentItem.status, player.rate, position,
           player.currentItem.error ? player.currentItem.error.description.UTF8String : "none");
    [player pause];
    return !(player.currentItem.status == AVPlayerItemStatusReadyToPlay && position > 0.3);
}

// AVAudioEngine: a player node scheduling a PCM buffer into the main mixer,
// which feeds the engine's output node (RemoteIO).
static int engine(void) {
    AVAudioEngine *engine = [AVAudioEngine new];
    AVAudioPlayerNode *node = [AVAudioPlayerNode new];
    AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:RATE channels:1];
    AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format frameCapacity:RATE * 2];
    buffer.frameLength = RATE * 2;
    for (AVAudioFrameCount i = 0; i < buffer.frameLength; ++i)
        buffer.floatChannelData[0][i] = (float)(0.25 * sin(2 * M_PI * 440 * (double)i / RATE));
    [engine attachNode:node];
    [engine connect:node to:engine.mainMixerNode format:format];
    NSError *error = nil;
    if (![engine startAndReturnError:&error]) { printf("AVAudioEngine start: %s\n", error.description.UTF8String); return 1; }
    [node scheduleBuffer:buffer completionHandler:nil];
    [node play];
    [NSThread sleepForTimeInterval:0.6];
    AVAudioTime *time = [node playerTimeForNodeTime:node.lastRenderTime];
    const double position = time ? (double)time.sampleTime / time.sampleRate : -1;
    printf("AVAudioEngine running %d output rate %.0f position %.2f\n", engine.isRunning,
           [engine.outputNode outputFormatForBus:0].sampleRate, position);
    [engine stop];
    return !(position > 0.2 && position < 1.5);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *which = argc > 1 ? argv[1] : "";
        int failed = 1;
        if (!strcmp(which, "engine")) failed = engine();
        else if (!strcmp(which, "avplayer")) failed = avplayer();
        else if (!strcmp(which, "player")) failed = player();
        else if (!strcmp(which, "queue")) failed = queue();
        else if (!strcmp(which, "queue-reset")) failed = queue_reset();
        else if (!strcmp(which, "openal")) failed = openal();
        else printf("usage: player | queue | queue-reset | openal | avplayer | engine\n");
        if (!failed) printf("%s verified\n", which);
        return failed;
    }
}
