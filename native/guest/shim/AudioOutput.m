#include <AudioToolbox/AudioToolbox.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "audio_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);
extern uint64_t IPAShimAbiVersion;
// OpenAL/alc.h, whose declarations are marked as deprecated.
typedef struct ALCdevice_struct ALCdevice;
extern ALCdevice *alcOpenDevice(const char *name) __attribute__((weak_import));

// AudioSession.m: whether there is an audio input to ask for, whether the audio service manages this session, and
// making it do so.
extern bool ipa_audio_input(void), ipa_audio_session_served(void), ipa_audio_session_serve(void);

// The RemoteIO output of this device plays through the host's default output.
// It is an in-process AudioComponent (AudioComponent.h AudioComponentRegister),
// so every user reaches it through the real AudioToolbox dispatch: the App,
// and system libraries that instantiate RemoteIO themselves (OpenAL's AUGraph,
// AVAudioEngine). Only Apple's RemoteIO is replaced; codecs, AudioFile and the
// mixers keep their system implementations.
//
// 21D61 AudioToolbox's registrar accepts a dynamically registered component
// whose description matches an existing one only with a higher version; it is
// then the first match of AudioComponentFindNext (the built-in AURemoteIO is
// version 0x10000 and plays through audiomxd's AURemoteIOServer, with another
// thread switch and a longer queue). Measured with a guest probe: same version
// -> NULL, higher version -> listed first and instantiated by AUGraphOpen.
//
// Input is Apple's: a unit whose input element is enabled hands everything the
// App has set to an instance of the built-in AURemoteIO and forwards every
// later call to it. The audio service has the microphone and the permission.
// An App that may not listen gets there too, as on a device: 21D61 answers
// noErr to EnableIO, Initialize and Start and delivers silence
// (AQIONodeClient::SetCanRecord 0x1a61632b4 only keeps a flag, which
// RemoteIOClient::IONodeClient::EnqueueInput 0x1a611b3bc treats as muted).
static const AudioComponentDescription remote_description = {
    .componentType = kAudioUnitType_Output,
    .componentSubType = kAudioUnitSubType_RemoteIO,
    .componentManufacturer = kAudioUnitManufacturer_Apple,
    .componentFlags = kAudioComponentFlag_SandboxSafe,
};
static const UInt32 remote_version = 0x10001;

enum { MaxFrames = 4096, MaxChannels = 2, MaxListeners = 32, MaxNotifies = 8 };

typedef struct {
    AudioUnitPropertyID id;
    AudioUnitPropertyListenerProc proc;
    void *data;
} Listener;

typedef struct RemoteOutput {
    AudioComponentPlugInInterface plugin; // first: AudioToolbox passes it as self
    AudioComponentInstance instance;
    AudioStreamBasicDescription client, device, no_input;
    AURenderCallbackStruct callback;
    AudioUnitConnection connection;       // sourceAudioUnit non-NULL when connected
    AURenderCallbackStruct notifies[MaxNotifies];
    UInt32 notify_count;
    Listener listeners[MaxListeners];
    UInt32 listener_count;
    HostCallbackInfo host_callbacks;      // kept for the host; RemoteIO has no musical context
    UInt32 max_frames, frames, enabled;
    OSStatus last_render_error;
    bool initialized, joinable;
    atomic_bool running, stopping;
    uint64_t stream;
    pthread_t thread;
    void *samples;
    float *interleaved;
    AudioUnit apple;       // the built-in AURemoteIO, from the first use of the input element
    atomic_bool delegated; // it does everything
} RemoteOutput;

// Serializes control calls and the render thread's per-cycle snapshot.
static pthread_mutex_t units_mutex = PTHREAD_MUTEX_INITIALIZER;

static AudioStreamBasicDescription device_format(UInt32 rate) {
    return (AudioStreamBasicDescription){
        .mSampleRate = rate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
        .mBytesPerPacket = sizeof(float) * MaxChannels, .mFramesPerPacket = 1,
        .mBytesPerFrame = sizeof(float) * MaxChannels, .mChannelsPerFrame = MaxChannels,
        .mBitsPerChannel = 8 * sizeof(float),
    };
}

static bool supports_format(const AudioStreamBasicDescription *format) {
    const UInt32 flags = format->mFormatFlags;
    if (!isfinite(format->mSampleRate) || format->mSampleRate < 8000 || format->mSampleRate > 192000 ||
        (double)(UInt32)format->mSampleRate != format->mSampleRate ||
        format->mFormatID != kAudioFormatLinearPCM || format->mChannelsPerFrame < 1 ||
        format->mChannelsPerFrame > MaxChannels || format->mFramesPerPacket != 1) return false;
    if (!(flags & kAudioFormatFlagIsPacked) ||
        (flags & ~(kAudioFormatFlagIsFloat | kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked |
                   kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagIsNonMixable))) return false;
    if (flags & kAudioFormatFlagIsFloat) {
        if ((flags & kAudioFormatFlagIsSignedInteger) || format->mBitsPerChannel != 32) return false;
    } else if (!(flags & kAudioFormatFlagIsSignedInteger) || format->mBitsPerChannel != 16) {
        return false;
    }
    const UInt32 channels = flags & kAudioFormatFlagIsNonInterleaved ? 1 : format->mChannelsPerFrame;
    const UInt32 bytes = channels * (format->mBitsPerChannel / 8);
    return format->mBytesPerFrame == bytes && format->mBytesPerPacket == bytes;
}

// Called with units_mutex held. RemoteIO has an output element 0 (to the
// speaker) and an input element 1 (from the microphone, see forwards()).
static OSStatus output_property(RemoteOutput *unit, AudioUnitPropertyID id, AudioUnitScope scope,
                                AudioUnitElement bus, void **data, UInt32 *size, Boolean *writable) {
    static const UInt32 unavailable = 0, available = 1, io_elements = 2, global_elements = 1;
    *writable = false;
    switch (id) {
    case kAudioUnitProperty_StreamFormat:
    case kAudioUnitProperty_SampleRate:
        if (scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Output) return kAudioUnitErr_InvalidScope;
        if (bus > 1) return kAudioUnitErr_InvalidElement;
        // Element 1 carries microphone input. With no input available RemoteIO
        // reports a 0 Hz, 0-channel format on both sides of it, as a device
        // does when the session allows no input; AVAudioEngine reads it.
        AudioStreamBasicDescription *format = bus == 1 ? &unit->no_input :
            scope == kAudioUnitScope_Input ? &unit->client : &unit->device;
        if (bus == 1) {
            *data = id == kAudioUnitProperty_StreamFormat ? (void *)format : &format->mSampleRate;
            *size = id == kAudioUnitProperty_StreamFormat ? sizeof(*format) : sizeof(format->mSampleRate);
            return noErr;
        }
        *data = id == kAudioUnitProperty_StreamFormat ? (void *)format : &format->mSampleRate;
        *size = id == kAudioUnitProperty_StreamFormat ? sizeof(*format) : sizeof(format->mSampleRate);
        *writable = scope == kAudioUnitScope_Input;
        return noErr;
    case kAudioUnitProperty_SetRenderCallback:
        if (scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (bus != 0) return kAudioUnitErr_InvalidElement;
        *data = &unit->callback;
        *size = sizeof(unit->callback);
        *writable = true;
        return noErr;
    case kAudioUnitProperty_MakeConnection:
        if (scope != kAudioUnitScope_Input) return kAudioUnitErr_InvalidScope;
        if (bus != 0) return kAudioUnitErr_InvalidElement;
        *data = &unit->connection;
        *size = sizeof(unit->connection);
        *writable = true;
        return noErr;
    case kAudioUnitProperty_MaximumFramesPerSlice:
        if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (bus != 0) return kAudioUnitErr_InvalidElement;
        *data = &unit->max_frames;
        *size = sizeof(unit->max_frames);
        *writable = true;
        return noErr;
    case kAudioUnitProperty_ElementCount:
        if (scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Output && scope != kAudioUnitScope_Global)
            return kAudioUnitErr_InvalidScope;
        *data = (void *)(scope == kAudioUnitScope_Global ? &global_elements : &io_elements);
        *size = sizeof(UInt32);
        return noErr;
    case kAudioUnitProperty_HostCallbacks:
        if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        *data = &unit->host_callbacks;
        *size = sizeof(unit->host_callbacks);
        *writable = true;
        return noErr;
    case kAudioUnitProperty_LastRenderError:
        if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        *data = &unit->last_render_error;
        *size = sizeof(unit->last_render_error);
        return noErr;
    case kAudioOutputUnitProperty_EnableIO:
    case kAudioOutputUnitProperty_HasIO:
        if (scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Output) return kAudioUnitErr_InvalidScope;
        if (bus != (scope == kAudioUnitScope_Input ? 1 : 0)) return kAudioUnitErr_InvalidElement;
        *data = bus == 1 ? (void *)&unavailable : id == kAudioOutputUnitProperty_HasIO ?
            (void *)&available : &unit->enabled;
        *size = sizeof(UInt32);
        *writable = id == kAudioOutputUnitProperty_EnableIO;
        return noErr;
    default:
        return kAudioUnitErr_InvalidProperty;
    }
}

// Listeners run after the change, without the lock (they may query the unit).
static void notify_listeners(RemoteOutput *unit, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement bus) {
    Listener due[MaxListeners];
    UInt32 count = 0;
    pthread_mutex_lock(&units_mutex);
    for (UInt32 i = 0; i < unit->listener_count; ++i)
        if (unit->listeners[i].id == id) due[count++] = unit->listeners[i];
    pthread_mutex_unlock(&units_mutex);
    for (UInt32 i = 0; i < count; ++i) due[i].proc(due[i].data, unit->instance, id, scope, bus);
}

static bool of_input(AudioUnitPropertyID id, AudioUnitElement bus) {
    return bus == 1 || id == kAudioOutputUnitProperty_SetInputCallback;
}

static void apple_changed(void *data, AudioUnit apple, AudioUnitPropertyID id, AudioUnitScope scope,
                          AudioUnitElement bus) {
    RemoteOutput *unit = data;
    if (atomic_load(&unit->delegated) || of_input(id, bus)) notify_listeners(unit, id, scope, bus);
}

static AudioComponent registered;

static OSStatus open_apple(RemoteOutput *unit) {
    const AudioComponentDescription match = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO,
                                             kAudioUnitManufacturer_Apple, 0, 0};
    AudioUnitPropertyID ids[MaxListeners];
    UInt32 count = 0;
    pthread_mutex_lock(&units_mutex);
    const bool open = unit->apple;
    pthread_mutex_unlock(&units_mutex);
    if (open) return noErr;
    AudioUnit apple = NULL;
    AudioComponent component = AudioComponentFindNext(registered, &match);
    OSStatus status = component ? AudioComponentInstanceNew(component, &apple) : kAudioUnitErr_FailedInitialization;
    if (status) {
        fprintf(stderr, "[audio] Apple's RemoteIO does not open: %d\n", (int)status);
        return status;
    }
    pthread_mutex_lock(&units_mutex);
    if (!unit->apple) {
        unit->apple = apple, apple = NULL;
        for (UInt32 i = 0, j; i < unit->listener_count; ++i) {
            for (j = 0; j < count && ids[j] != unit->listeners[i].id; ++j) {}
            if (j == count) ids[count++] = unit->listeners[i].id;
        }
    }
    pthread_mutex_unlock(&units_mutex);
    if (apple) AudioComponentInstanceDispose(apple); // another thread was first
    for (UInt32 i = 0; i < count; ++i) AudioUnitAddPropertyListener(unit->apple, ids[i], apple_changed, unit);
    return noErr;
}

// Whether Apple's unit answers: always once the input is enabled, and before that for the input element, from its
// first setting on or in a session that records. For any other session the element has no format, as on a device.
static bool forwards(RemoteOutput *unit, AudioUnitPropertyID id, AudioUnitElement bus, bool set) {
    if (atomic_load(&unit->delegated)) return true;
    if (!of_input(id, bus) || id == kAudioOutputUnitProperty_EnableIO) return false;
    return (set ? ipa_audio_input() : ipa_audio_session_served()) && !open_apple(unit);
}

// The App enables the input element.
static OSStatus delegate(RemoteOutput *unit) {
    static const UInt32 on = 1, off = 0;
    pthread_mutex_lock(&units_mutex);
    const bool initialized = unit->initialized;
    pthread_mutex_unlock(&units_mutex);
    if (initialized) return kAudioUnitErr_Initialized; // AURemoteIO::SetProperty 0x1fd906cb4
    ipa_audio_session_serve();
    OSStatus status = open_apple(unit);
    if (status) return status;
    const AudioUnit apple = unit->apple;
    // Not under the lock: the source of a connection may be another unit of this file.
    pthread_mutex_lock(&units_mutex);
    const AudioStreamBasicDescription client = unit->client;
    const AURenderCallbackStruct callback = unit->callback;
    const AudioUnitConnection connection = unit->connection;
    const HostCallbackInfo host = unit->host_callbacks;
    const UInt32 max_frames = unit->max_frames, enabled = unit->enabled, notify_count = unit->notify_count;
    AURenderCallbackStruct notifies[MaxNotifies];
    memcpy(notifies, unit->notifies, sizeof(notifies));
    pthread_mutex_unlock(&units_mutex);
    status = AudioUnitSetProperty(apple, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &on, sizeof(on));
    if (status) return status;
    status = AudioUnitSetProperty(apple, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Output, 0, &enabled, sizeof(enabled));
    if (!status) status = AudioUnitSetProperty(apple, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &client, sizeof(client));
    if (!status) status = AudioUnitSetProperty(apple, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0,
                                               &max_frames, sizeof(max_frames));
    if (!status && callback.inputProc)
        status = AudioUnitSetProperty(apple, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof(callback));
    if (!status && connection.sourceAudioUnit)
        status = AudioUnitSetProperty(apple, kAudioUnitProperty_MakeConnection, kAudioUnitScope_Input, 0, &connection, sizeof(connection));
    if (status) {
        AudioUnitSetProperty(apple, kAudioOutputUnitProperty_EnableIO, kAudioUnitScope_Input, 1, &off, sizeof(off));
        return status;
    }
    if (host.beatAndTempoProc || host.musicalTimeLocationProc || host.transportStateProc || host.transportStateProc2)
        AudioUnitSetProperty(apple, kAudioUnitProperty_HostCallbacks, kAudioUnitScope_Global, 0, &host, sizeof(host));
    for (UInt32 i = 0; i < notify_count; ++i) AudioUnitAddRenderNotify(apple, notifies[i].inputProc, notifies[i].inputProcRefCon);
    atomic_store(&unit->delegated, true);
    return noErr;
}

static OSStatus property_info(void *self, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement bus,
                              UInt32 *size, Boolean *writable) {
    RemoteOutput *unit = self;
    if (forwards(unit, id, bus, false)) return AudioUnitGetPropertyInfo(unit->apple, id, scope, bus, size, writable);
    void *value;
    UInt32 actual;
    Boolean can_write;
    OSStatus status;
    pthread_mutex_lock(&units_mutex);
    if (id == kAudioOutputUnitProperty_IsRunning) {
        actual = sizeof(UInt32);
        can_write = false;
        status = scope == kAudioUnitScope_Global && bus == 0 ? noErr : kAudioUnitErr_InvalidScope;
    } else {
        status = output_property(unit, id, scope, bus, &value, &actual, &can_write);
    }
    pthread_mutex_unlock(&units_mutex);
    if (!status) {
        if (size) *size = actual;
        if (writable) *writable = can_write;
    }
    return status;
}

static OSStatus get_property(void *self, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement bus,
                             void *data, UInt32 *size) {
    RemoteOutput *unit = self;
    if (forwards(unit, id, bus, false)) return AudioUnitGetProperty(unit->apple, id, scope, bus, data, size);
    void *value;
    UInt32 actual;
    Boolean writable;
    const UInt32 running = atomic_load(&unit->running);
    OSStatus status;
    pthread_mutex_lock(&units_mutex);
    if (id == kAudioOutputUnitProperty_IsRunning) {
        value = (void *)&running;
        actual = sizeof(running);
        status = scope == kAudioUnitScope_Global && bus == 0 ? noErr : kAudioUnitErr_InvalidScope;
    } else {
        status = output_property(unit, id, scope, bus, &value, &actual, &writable);
    }
    if (!status) {
        if (!size || !data || *size < actual) status = kAudioUnitErr_InvalidParameter;
        else {
            memcpy(data, value, actual);
            *size = actual;
        }
    }
    pthread_mutex_unlock(&units_mutex);
    return status;
}

static OSStatus set_property(void *self, AudioUnitPropertyID id, AudioUnitScope scope, AudioUnitElement bus,
                             const void *data, UInt32 size) {
    RemoteOutput *unit = self;
    if (forwards(unit, id, bus, true)) return AudioUnitSetProperty(unit->apple, id, scope, bus, data, size);
    if (id == kAudioOutputUnitProperty_EnableIO && scope == kAudioUnitScope_Input && bus == 1 && data &&
        size == sizeof(UInt32) && *(const UInt32 *)data && ipa_audio_input()) {
        const OSStatus status = delegate(unit);
        if (status) fprintf(stderr, "[audio] RemoteIO cannot enable its input: %d\n", (int)status);
        return status;
    }
    // AUBase: connecting adopts the source's output format on this input.
    AudioStreamBasicDescription source_format;
    bool have_source_format = false;
    if (id == kAudioUnitProperty_MakeConnection && data && size == sizeof(AudioUnitConnection) &&
        ((const AudioUnitConnection *)data)->sourceAudioUnit) {
        const AudioUnitConnection *c = data;
        UInt32 format_size = sizeof(source_format);
        OSStatus status = AudioUnitGetProperty(c->sourceAudioUnit, kAudioUnitProperty_StreamFormat,
                                               kAudioUnitScope_Output, c->sourceOutputNumber, &source_format, &format_size);
        if (status) return status;
        have_source_format = true;
    }
    void *value;
    UInt32 expected;
    Boolean writable;
    pthread_mutex_lock(&units_mutex);
    OSStatus status = output_property(unit, id, scope, bus, &value, &expected, &writable);
    const bool source = id == kAudioUnitProperty_SetRenderCallback || id == kAudioUnitProperty_MakeConnection;
    bool format_changed = false;
    if (!status) {
        // The host stream is opened by Start with the formats of that moment,
        // so an initialized unit still takes them until it runs (OpenAL sets
        // the format after AUGraphInitialize).
        if (!writable) status = kAudioUnitErr_PropertyNotWritable;
        else if (unit->joinable && !source) status = kAudioUnitErr_Initialized;
        else if (size != expected || !data) status = kAudioUnitErr_InvalidPropertyValue;
        else if (id == kAudioOutputUnitProperty_EnableIO && bus == 1) {
            if (*(const UInt32 *)data) status = kAudioUnitErr_PropertyNotWritable;
        } else if (id == kAudioUnitProperty_StreamFormat || id == kAudioUnitProperty_SampleRate) {
            AudioStreamBasicDescription format = unit->client;
            if (id == kAudioUnitProperty_StreamFormat) memcpy(&format, data, size);
            else memcpy(&format.mSampleRate, data, size);
            if (!supports_format(&format)) status = kAudioUnitErr_FormatNotSupported;
            else unit->client = format, format_changed = true;
        } else if (id == kAudioUnitProperty_MaximumFramesPerSlice &&
                   (*(const UInt32 *)data < 1 || *(const UInt32 *)data > MaxFrames)) {
            status = kAudioUnitErr_InvalidPropertyValue;
        } else if (id == kAudioOutputUnitProperty_EnableIO && *(const UInt32 *)data > 1) {
            status = kAudioUnitErr_InvalidPropertyValue;
        } else if (id == kAudioUnitProperty_MakeConnection) {
            if (have_source_format && !supports_format(&source_format)) status = kAudioUnitErr_FormatNotSupported;
            else if (have_source_format && unit->joinable &&
                     memcmp(&source_format, &unit->client, sizeof(source_format)))
                status = kAudioUnitErr_Initialized; // the running stream keeps its format
            else {
                memcpy(&unit->connection, data, size);
                // A unit pulls its input from one source: a connection or a callback.
                if (have_source_format) {
                    memset(&unit->callback, 0, sizeof(unit->callback));
                    format_changed = memcmp(&source_format, &unit->client, sizeof(source_format)) != 0;
                    // Even a byte-identical store races render_output's
                    // unlocked reads. A live stream only accepts a match.
                    if (format_changed) unit->client = source_format;
                }
            }
        } else {
            memcpy(value, data, size);
            if (id == kAudioUnitProperty_SetRenderCallback && unit->callback.inputProc)
                memset(&unit->connection, 0, sizeof(unit->connection));
        }
    }
    pthread_mutex_unlock(&units_mutex);
    if (status) {
        fprintf(stderr, "[audio] RemoteIO cannot set property %u (%u, %u): %d\n",
                (unsigned)id, (unsigned)scope, (unsigned)bus, (int)status);
        return status;
    }
    notify_listeners(unit, id, scope, bus);
    if (format_changed && id != kAudioUnitProperty_StreamFormat)
        notify_listeners(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0);
    return noErr;
}

static OSStatus add_listener(void *self, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc, void *data) {
    RemoteOutput *unit = self;
    if (!proc) return kAudioUnitErr_InvalidParameter;
    pthread_mutex_lock(&units_mutex);
    OSStatus status = noErr;
    bool known = false;
    for (UInt32 i = 0; i < unit->listener_count; ++i) known |= unit->listeners[i].id == id;
    if (unit->listener_count == MaxListeners) status = kAudio_MemFullError;
    else unit->listeners[unit->listener_count++] = (Listener){id, proc, data};
    const AudioUnit apple = unit->apple;
    pthread_mutex_unlock(&units_mutex);
    if (apple && !status && !known) AudioUnitAddPropertyListener(apple, id, apple_changed, unit);
    return status;
}

static void remove_listeners(RemoteOutput *unit, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc,
                             bool match_data, void *data) {
    pthread_mutex_lock(&units_mutex);
    UInt32 kept = 0;
    bool had = false, has = false;
    for (UInt32 i = 0; i < unit->listener_count; ++i) {
        const Listener l = unit->listeners[i];
        had |= l.id == id;
        if (l.id == id && l.proc == proc && (!match_data || l.data == data)) continue;
        has |= l.id == id;
        unit->listeners[kept++] = l;
    }
    unit->listener_count = kept;
    const AudioUnit apple = unit->apple;
    pthread_mutex_unlock(&units_mutex);
    if (apple && had && !has) AudioUnitRemovePropertyListenerWithUserData(apple, id, apple_changed, unit);
}

static OSStatus remove_listener(void *self, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc) {
    remove_listeners(self, id, proc, false, NULL);
    return noErr;
}

static OSStatus remove_listener_with_data(void *self, AudioUnitPropertyID id, AudioUnitPropertyListenerProc proc,
                                          void *data) {
    remove_listeners(self, id, proc, true, data);
    return noErr;
}

static OSStatus add_render_notify(void *self, AURenderCallback proc, void *data) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioUnitAddRenderNotify(unit->apple, proc, data);
    if (!proc) return kAudioUnitErr_InvalidParameter;
    pthread_mutex_lock(&units_mutex);
    OSStatus status = noErr;
    if (unit->notify_count == MaxNotifies) status = kAudio_MemFullError;
    else unit->notifies[unit->notify_count++] = (AURenderCallbackStruct){proc, data};
    pthread_mutex_unlock(&units_mutex);
    return status;
}

static OSStatus remove_render_notify(void *self, AURenderCallback proc, void *data) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioUnitRemoveRenderNotify(unit->apple, proc, data);
    pthread_mutex_lock(&units_mutex);
    UInt32 kept = 0;
    for (UInt32 i = 0; i < unit->notify_count; ++i)
        if (unit->notifies[i].inputProc != proc || unit->notifies[i].inputProcRefCon != data)
            unit->notifies[kept++] = unit->notifies[i];
    unit->notify_count = kept;
    pthread_mutex_unlock(&units_mutex);
    return noErr;
}

static OSStatus initialize(void *self) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioUnitInitialize(unit->apple);
    pthread_mutex_lock(&units_mutex);
    unit->initialized = true;
    pthread_mutex_unlock(&units_mutex);
    return noErr;
}

static void *render_output(void *argument) {
    RemoteOutput *unit = argument;
    const UInt32 channels = unit->client.mChannelsPerFrame;
    const UInt32 count = unit->client.mFormatFlags & kAudioFormatFlagIsNonInterleaved ? channels : 1;
    const bool floats = unit->client.mFormatFlags & kAudioFormatFlagIsFloat;
    const UInt32 bytes = unit->frames * unit->client.mBytesPerFrame;
    uint64_t cursor = 0;
    pthread_setname_np("IPA audio output");
    while (!atomic_load(&unit->stopping)) {
        // The SDK's AudioBufferList has trailing, variable-size AudioBuffers.
        union {
            AudioBufferList list;
            char storage[offsetof(AudioBufferList, mBuffers) + MaxChannels * sizeof(AudioBuffer)];
        } buffers = {0};
        buffers.list.mNumberBuffers = count;
        AudioBuffer *buffers_data = (AudioBuffer *)(buffers.storage + offsetof(AudioBufferList, mBuffers));
        memset(unit->samples, 0, (size_t)bytes * count);
        for (UInt32 ch = 0; ch < count; ++ch)
            buffers_data[ch] = (AudioBuffer){channels / count, bytes, (char *)unit->samples + ch * bytes};
        AudioTimeStamp time = {.mSampleTime = (Float64)cursor, .mHostTime = mach_absolute_time(),
                               .mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid};
        pthread_mutex_lock(&units_mutex);
        const AURenderCallbackStruct callback = unit->callback;
        const AudioUnitConnection connection = unit->connection;
        AURenderCallbackStruct notifies[MaxNotifies];
        const UInt32 notify_count = unit->notify_count;
        memcpy(notifies, unit->notifies, sizeof(notifies[0]) * notify_count);
        pthread_mutex_unlock(&units_mutex);
        AudioUnitRenderActionFlags flags = kAudioUnitRenderAction_PreRender;
        for (UInt32 i = 0; i < notify_count; ++i)
            notifies[i].inputProc(notifies[i].inputProcRefCon, &flags, &time, 0, unit->frames, &buffers.list);
        flags = 0;
        OSStatus status = kAudioUnitErr_NoConnection;
        if (connection.sourceAudioUnit)
            status = AudioUnitRender(connection.sourceAudioUnit, &flags, &time, connection.sourceOutputNumber,
                                     unit->frames, &buffers.list);
        else if (callback.inputProc)
            status = callback.inputProc(callback.inputProcRefCon, &flags, &time, 0, unit->frames, &buffers.list);
        // AudioUnitProperties.h, kAudioUnitProperty_LastRenderError:
        // publish the error for listeners to retrieve. A successful slice
        // must not erase it. get_property reads under this same lock.
        if (status) {
            pthread_mutex_lock(&units_mutex);
            unit->last_render_error = status;
            pthread_mutex_unlock(&units_mutex);
        }
        if (status || (flags & kAudioUnitRenderAction_OutputIsSilence)) {
            memset(unit->interleaved, 0, unit->frames * channels * sizeof(float));
        } else {
            for (UInt32 f = 0; f < unit->frames; ++f) {
                for (UInt32 ch = 0; ch < channels; ++ch) {
                    AudioBuffer *source = &buffers_data[count == 1 ? 0 : ch];
                    const UInt32 index = count == 1 ? f * channels + ch : f;
                    float sample = 0;
                    if (source->mData && (index + 1) * (unit->client.mBitsPerChannel / 8) <= source->mDataByteSize)
                        sample = floats ? ((const float *)source->mData)[index] :
                            ((const int16_t *)source->mData)[index] / 32768.0f;
                    unit->interleaved[f * channels + ch] = sample;
                }
            }
        }
        flags = kAudioUnitRenderAction_PostRender | (status ? kAudioUnitRenderAction_PostRenderError : 0);
        for (UInt32 i = 0; i < notify_count; ++i)
            notifies[i].inputProc(notifies[i].inputProcRefCon, &flags, &time, 0, unit->frames, &buffers.list);
        if (status) notify_listeners(unit, kAudioUnitProperty_LastRenderError, kAudioUnitScope_Global, 0);
        if (atomic_load(&unit->stopping) ||
            !ipa_bridge(IPAAudioWrite, unit->stream, (uintptr_t)unit->interleaved, unit->frames)) break;
        cursor += unit->frames;
    }
    atomic_store(&unit->running, false);
    return NULL;
}

static OSStatus start(void *self) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioOutputUnitStart(unit->apple);
    pthread_mutex_lock(&units_mutex);
    OSStatus status = noErr;
    bool started = false;
    if (!unit->initialized) status = kAudioUnitErr_Uninitialized;
    else if (atomic_load(&unit->stopping)) status = kAudioUnitErr_CannotDoInCurrentContext;
    else if (unit->joinable) status = atomic_load(&unit->running) ? noErr : kAudioUnitErr_FailedInitialization;
    else if (!unit->enabled || (!unit->callback.inputProc && !unit->connection.sourceAudioUnit))
        status = kAudioUnitErr_NoConnection;
    else {
        unit->frames = unit->max_frames < IPA_AUDIO_PREFERRED_FRAMES ? unit->max_frames : IPA_AUDIO_PREFERRED_FRAMES;
        unit->samples = calloc(unit->frames * unit->client.mChannelsPerFrame, unit->client.mBitsPerChannel / 8);
        unit->interleaved = calloc(unit->frames * unit->client.mChannelsPerFrame, sizeof(float));
        if (unit->samples && unit->interleaved)
            unit->stream = ipa_bridge(IPAAudioOpen, (uint64_t)unit->client.mSampleRate,
                                      unit->client.mChannelsPerFrame, unit->frames);
        if (unit->stream) {
            atomic_store(&unit->running, true);
            unit->joinable = pthread_create(&unit->thread, NULL, render_output, unit) == 0;
        }
        if (!unit->joinable) {
            if (unit->stream) ipa_bridge(IPAAudioClose, unit->stream, 0, 0);
            atomic_store(&unit->running, false);
            unit->stream = 0;
            free(unit->interleaved);
            free(unit->samples);
            unit->interleaved = unit->samples = NULL;
            status = kAudioUnitErr_FailedInitialization;
        } else {
            started = true;
        }
    }
    pthread_mutex_unlock(&units_mutex);
    if (started) notify_listeners(unit, kAudioOutputUnitProperty_IsRunning, kAudioUnitScope_Global, 0);
    return status;
}

// Called with the lock held. Drop it while joining so render callbacks can
// query their AudioUnit. During that interval control calls see
// stopping=true and cannot free or restart the unit.
static OSStatus stop_locked(RemoteOutput *unit, bool *stopped) {
    *stopped = false;
    if (!unit->joinable) return noErr;
    if (atomic_load(&unit->stopping) || pthread_equal(pthread_self(), unit->thread))
        return kAudioUnitErr_CannotDoInCurrentContext;
    atomic_store(&unit->stopping, true);
    pthread_mutex_unlock(&units_mutex);
    ipa_bridge(IPAAudioClose, unit->stream, 0, 0);
    pthread_join(unit->thread, NULL);
    pthread_mutex_lock(&units_mutex);
    unit->joinable = false;
    unit->stream = 0;
    free(unit->interleaved);
    free(unit->samples);
    unit->interleaved = unit->samples = NULL;
    atomic_store(&unit->stopping, false);
    *stopped = true;
    return noErr;
}

static OSStatus stop(void *self) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioOutputUnitStop(unit->apple);
    bool stopped;
    pthread_mutex_lock(&units_mutex);
    OSStatus status = stop_locked(unit, &stopped);
    pthread_mutex_unlock(&units_mutex);
    if (stopped) notify_listeners(unit, kAudioOutputUnitProperty_IsRunning, kAudioUnitScope_Global, 0);
    return status;
}

static OSStatus uninitialize(void *self) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioUnitUninitialize(unit->apple);
    bool stopped;
    pthread_mutex_lock(&units_mutex);
    OSStatus status = stop_locked(unit, &stopped);
    if (!status) unit->initialized = false;
    pthread_mutex_unlock(&units_mutex);
    if (stopped) notify_listeners(unit, kAudioOutputUnitProperty_IsRunning, kAudioUnitScope_Global, 0);
    return status;
}

static OSStatus reset(void *self, AudioUnitScope scope, AudioUnitElement bus) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioUnitReset(unit->apple, scope, bus);
    return noErr; // RemoteIO keeps no rendering state between cycles
}

// The input element (1) delivers microphone samples once it is enabled.
static OSStatus render(void *self, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time,
                       UInt32 bus, UInt32 frames, AudioBufferList *data) {
    RemoteOutput *unit = self;
    if (atomic_load(&unit->delegated)) return AudioUnitRender(unit->apple, flags, time, bus, frames, data);
    return kAudioUnitErr_InvalidElement;
}

static AudioComponentMethod lookup(SInt16 selector) {
    switch (selector) {
    case kAudioUnitInitializeSelect: return (AudioComponentMethod)initialize;
    case kAudioUnitUninitializeSelect: return (AudioComponentMethod)uninitialize;
    case kAudioUnitGetPropertyInfoSelect: return (AudioComponentMethod)property_info;
    case kAudioUnitGetPropertySelect: return (AudioComponentMethod)get_property;
    case kAudioUnitSetPropertySelect: return (AudioComponentMethod)set_property;
    case kAudioUnitAddPropertyListenerSelect: return (AudioComponentMethod)add_listener;
    case kAudioUnitRemovePropertyListenerSelect: return (AudioComponentMethod)remove_listener;
    case kAudioUnitRemovePropertyListenerWithUserDataSelect: return (AudioComponentMethod)remove_listener_with_data;
    case kAudioUnitAddRenderNotifySelect: return (AudioComponentMethod)add_render_notify;
    case kAudioUnitRemoveRenderNotifySelect: return (AudioComponentMethod)remove_render_notify;
    case kAudioUnitResetSelect: return (AudioComponentMethod)reset;
    case kAudioUnitRenderSelect: return (AudioComponentMethod)render;
    case kAudioOutputUnitStartSelect: return (AudioComponentMethod)start;
    case kAudioOutputUnitStopSelect: return (AudioComponentMethod)stop;
    default: return NULL; // AudioToolbox reports badComponentSelector
    }
}

static OSStatus open_instance(void *self, AudioComponentInstance instance) {
    RemoteOutput *unit = self;
    const UInt32 rate = (UInt32)ipa_bridge(IPAAudioRate, 0, 0, 0);
    if (!rate) return kAudioUnitErr_FailedInitialization; // no playback device on the host
    unit->instance = instance;
    unit->client = unit->device = device_format(rate);
    unit->enabled = 1;
    unit->max_frames = MaxFrames;
    return noErr;
}

static OSStatus close_instance(void *self) {
    RemoteOutput *unit = self;
    bool stopped;
    pthread_mutex_lock(&units_mutex);
    OSStatus status = stop_locked(unit, &stopped);
    pthread_mutex_unlock(&units_mutex);
    if (status) return status;
    if (unit->apple) AudioComponentInstanceDispose(unit->apple);
    free(unit);
    return noErr;
}

static AudioComponentPlugInInterface *factory(const AudioComponentDescription *desc) {
    RemoteOutput *unit = calloc(1, sizeof(*unit));
    if (!unit) return NULL;
    unit->plugin = (AudioComponentPlugInInterface){open_instance, close_instance, lookup, NULL};
    atomic_init(&unit->running, false);
    atomic_init(&unit->stopping, false);
    atomic_init(&unit->delegated, false);
    return &unit->plugin;
}

// The registrar's first use reads every component the system offers (about 230 ms the first time), so it starts beside
// the launch and whoever needs RemoteIO waits for it. It must not start before main: an iOS App has only its main
// thread while dyld runs the initializers, and one that brings its own operator new (Unity) is not ready for another
// thread's allocations until its own have run. -[UIApplication init] is the first thing UIApplicationMain does.
static dispatch_once_t registration;
static IMP application_init, engine_init;

static void register_output(void *context) {
    registered = AudioComponentRegister(&remote_description, CFSTR("Apple: AURemoteIO"),
                                        remote_version, factory);
    const AudioComponentDescription match = {kAudioUnitType_Output, kAudioUnitSubType_RemoteIO,
                                             kAudioUnitManufacturer_Apple, 0, 0};
    if (!registered || AudioComponentFindNext(NULL, &match) != registered)
        fprintf(stderr, "[audio] RemoteIO registration failed (%p); RemoteIO stays Apple's\n", registered);
}

static void wait_registered(void) { dispatch_once_f(&registration, NULL, register_output); }

static id init_application(id self, SEL cmd) {
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, (dispatch_function_t)wait_registered);
    return ((id (*)(id, SEL))application_init)(self, cmd);
}

// System libraries reach the registrar without the interposed calls below: AVAudioEngine and OpenAL are the ones that
// open RemoteIO inside the App. AudioQueue and AVAudioPlayer play in audiomxd.
static id init_engine(id self, SEL cmd) {
    wait_registered();
    return ((id (*)(id, SEL))engine_init)(self, cmd);
}

static ALCdevice *open_device(const char *name) {
    wait_registered();
    return alcOpenDevice(name);
}

void ipa_install_audio_output(void) {
    Method application = class_getInstanceMethod(objc_lookUpClass("UIApplication"), sel_registerName("init"));
    Method engine = class_getInstanceMethod(objc_lookUpClass("AVAudioEngine"), sel_registerName("init"));
    if (application) application_init = method_setImplementation(application, (IMP)init_application);
    if (engine) engine_init = method_setImplementation(engine, (IMP)init_engine);
}

static AudioComponent find_component(AudioComponent prior, const AudioComponentDescription *desc) {
    wait_registered();
    return AudioComponentFindNext(prior, desc);
}

static OSStatus create_instance(AudioComponent component, AudioComponentInstance *instance) {
    wait_registered();
    return AudioComponentInstanceNew(component, instance);
}

static OSStatus open_graph(AUGraph graph) {
    wait_registered();
    return AUGraphOpen(graph);
}

__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement; const void *original; } bindings[] = {
    {(const void *)find_component, (const void *)AudioComponentFindNext},
    {(const void *)create_instance, (const void *)AudioComponentInstanceNew},
    {(const void *)open_graph, (const void *)AUGraphOpen},
    {(const void *)open_device, (const void *)alcOpenDevice},
};
