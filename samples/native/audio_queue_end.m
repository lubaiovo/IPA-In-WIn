// An audio queue that is asked to stop when it has played what it has
// (AudioQueueStop with inImmediate false), as the speech synthesizer asks.
// kAudioQueueProperty_IsRunning must fall to 0 after the last buffer.
#import <AudioToolbox/AudioToolbox.h>
#import <AVFoundation/AVFoundation.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <unistd.h>

static atomic_int returned, ended;
static void played(void* user, AudioQueueRef queue, AudioQueueBufferRef buffer) { ++returned; }
static void running(void* user, AudioQueueRef queue, AudioQueuePropertyID id) {
    UInt32 value = 9, size = sizeof value;
    const OSStatus error = AudioQueueGetProperty(queue, kAudioQueueProperty_IsRunning, &value, &size);
    printf("  running %u error %d\n", (unsigned)value, (int)error);
    if (!error && !value) ended = 1;
}

static int play(double rate, bool real, int channels, bool prime, bool pause) {
    AudioStreamBasicDescription format = {rate, kAudioFormatLinearPCM,
        real ? kAudioFormatFlagsNativeFloatPacked : kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, 0, 1, 0, channels, real ? 32 : 16, 0};
    format.mBytesPerFrame = format.mBytesPerPacket = channels * format.mBitsPerChannel / 8;
    AudioQueueRef queue;
    returned = ended = 0;
    OSStatus error = AudioQueueNewOutput(&format, played, NULL, NULL, NULL, 0, &queue);
    printf("queue %.0f %s %d: %d\n", rate, real ? "float" : "int16", channels, (int)error);
    if (error) return 1;
    AudioQueueAddPropertyListener(queue, kAudioQueueProperty_IsRunning, running, NULL);
    const UInt32 frames = rate / 5;
    for (int b = 0; b < 3; ++b) {
        AudioQueueBufferRef buffer;
        if ((error = AudioQueueAllocateBuffer(queue, frames * format.mBytesPerFrame, &buffer))) return 2;
        for (UInt32 i = 0; i < frames * channels; ++i) {
            const double wave = .3 * sin(6.283185307 * 440 * (i / channels) / rate);
            if (real) ((float*)buffer->mAudioData)[i] = wave; else ((int16_t*)buffer->mAudioData)[i] = wave * 32767;
        }
        buffer->mAudioDataByteSize = frames * format.mBytesPerFrame;
        if ((error = AudioQueueEnqueueBuffer(queue, buffer, 0, NULL))) return 3;
    }
    if (prime) printf("  prime %d\n", (int)AudioQueuePrime(queue, 0, NULL));
    printf("  start %d\n", (int)AudioQueueStart(queue, NULL));
    if (pause) {
        usleep(100000);
        printf("  pause %d\n", (int)AudioQueuePause(queue));
        usleep(200000);
        printf("  start %d\n", (int)AudioQueueStart(queue, NULL));
    }
    printf("  flush %d stop %d\n", (int)AudioQueueFlush(queue), (int)AudioQueueStop(queue, false));
    int waited = 0;
    while (!ended && waited < 5000) usleep(10000), waited += 10;
    AudioTimeStamp now = {0};
    AudioQueueGetCurrentTime(queue, NULL, &now, NULL);
    printf("  %s after %d ms, buffers %d, time %.0f\n", ended ? "ended" : "NOT ended", waited, (int)returned, now.mSampleTime);
    const int bad = !ended || returned != 3;
    AudioQueueDispose(queue, true);
    return bad;
}

// The speech synthesizer's order: every buffer is followed by a start, the
// flush comes when the text is over (before the device runs, for a short
// text), and the queue is stopped only when each buffer has come back.
static int speak(int buffers, int wait_ms, UInt32 last) {
    AudioStreamBasicDescription format = {22050, kAudioFormatLinearPCM, kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
                                          2, 1, 2, 1, 16, 0};
    AudioQueueRef queue;
    returned = ended = 0;
    if (AudioQueueNewOutput(&format, played, NULL, NULL, NULL, 0, &queue)) return 1;
    AudioQueueAddPropertyListener(queue, kAudioQueueProperty_IsRunning, running, NULL);
    printf("speak %d buffers, flush after %d ms, last %u bytes\n", buffers, wait_ms, (unsigned)last);
    for (int b = 0; b < buffers; ++b) {
        AudioQueueBufferRef buffer;
        if (AudioQueueAllocateBuffer(queue, 8820, &buffer)) return 2;
        buffer->mAudioDataByteSize = b == buffers - 1 ? last : 1024;
        for (UInt32 i = 0; i < buffer->mAudioDataByteSize / 2; ++i)
            ((int16_t*)buffer->mAudioData)[i] = 9000 * sin(6.283185307 * 440 * i / 22050);
        if (AudioQueueEnqueueBuffer(queue, buffer, 0, NULL) || AudioQueueStart(queue, NULL)) return 3;
    }
    usleep(wait_ms * 1000);
    printf("  flush %d\n", (int)AudioQueueFlush(queue));
    int waited = 0;
    while (returned < buffers && waited < 6000) usleep(10000), waited += 10;
    printf("  %d of %d buffers came back after %d ms\n", (int)returned, buffers, waited);
    const int bad = returned != buffers;
    AudioQueueStop(queue, true);
    AudioQueueDispose(queue, true);
    return bad;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int bad = 0;
    if (getenv("SPEAK")) { // SPEAK=buffers,wait,last
        int buffers = 0, wait = 0, last = 0;
        sscanf(getenv("SPEAK"), "%d,%d,%d", &buffers, &wait, &last);
        return speak(buffers, wait, last);
    }
    bad |= play(48000, false, 2, false, false);
    bad |= play(22050, true, 1, false, false);
    bad |= play(22050, false, 1, true, false);
    bad |= play(24000, true, 1, true, true);
    bad |= speak(8, 0, 8820);
    bad |= speak(8, 300, 1234);
    bad |= speak(26, 0, 2);
    bad |= speak(26, 0, 4);
    bad |= speak(26, 0, 16);
    bad |= speak(26, 0, 64);
    bad |= speak(26, 700, 2);
    bad |= speak(1, 0, 2);
    printf(bad ? "audio queue end FAILED\n" : "audio queues ended by themselves\n");
    return bad;
}
