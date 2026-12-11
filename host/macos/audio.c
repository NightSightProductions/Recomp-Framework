// host/audio.h on macOS: a stream is the default output AudioUnit with a render callback, a queue is an AudioQueue.
#include <AudioToolbox/AudioToolbox.h>
#include <TargetConditionals.h>
#include <stdlib.h>
#include "host/audio.h"

// The unit that plays to the device the user has chosen. iOS (which shares this file) names its one output RemoteIO.
#if TARGET_OS_IPHONE
#define OUTPUT_UNIT kAudioUnitSubType_RemoteIO
#else
#define OUTPUT_UNIT kAudioUnitSubType_DefaultOutput
#endif

// ---------------- streams ----------------

struct HostAudioStream {
    AudioComponentInstance unit;
    HostAudioLayout layout;
    HostAudioRender render;
    void *context;
};

static OSStatus render_callback(void *reference, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time,
                                UInt32 bus, UInt32 frames, AudioBufferList *buffers) {
    (void)flags;
    (void)time;
    (void)bus;
    HostAudioStream *stream = reference;
    float *channels[2] = {buffers->mBuffers[0].mData, NULL};
    if (stream->layout == HOST_AUDIO_PLANAR && buffers->mNumberBuffers > 1)
        channels[1] = buffers->mBuffers[1].mData;
    stream->render(stream->context, channels, frames);
    return noErr;
}

static AudioStreamBasicDescription stereo_float(double rate, HostAudioLayout layout) {
    AudioStreamBasicDescription format = {0};
    format.mSampleRate = rate;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    format.mChannelsPerFrame = 2;
    format.mFramesPerPacket = 1;
    format.mBitsPerChannel = 32;
    if (layout == HOST_AUDIO_PLANAR) {
        format.mFormatFlags |= kAudioFormatFlagIsNonInterleaved;
        format.mBytesPerPacket = 4;   // per channel buffer
        format.mBytesPerFrame = 4;
    } else {
        format.mBytesPerPacket = 8;
        format.mBytesPerFrame = 8;
    }
    return format;
}

HostAudioStream *host_audio_stream_open(double rate, HostAudioLayout layout, HostAudioRender render, void *context) {
    AudioComponentDescription description = {kAudioUnitType_Output, OUTPUT_UNIT, kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent component = AudioComponentFindNext(NULL, &description);
    AudioComponentInstance unit;
    if (!component || AudioComponentInstanceNew(component, &unit))
        return NULL;
    HostAudioStream *stream = calloc(1, sizeof *stream);
    stream->unit = unit;
    stream->layout = layout;
    stream->render = render;
    stream->context = context;
    AudioStreamBasicDescription format = stereo_float(rate, layout);
    AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof format);
    AURenderCallbackStruct callback = {render_callback, stream};
    AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback,
                         sizeof callback);
    if (AudioUnitInitialize(unit)) {
        AudioComponentInstanceDispose(unit);
        free(stream);
        return NULL;
    }
    return stream;
}

int host_audio_stream_start(HostAudioStream *stream) {
    return AudioOutputUnitStart(stream->unit) == noErr;
}

void host_audio_stream_stop(HostAudioStream *stream) {
    AudioOutputUnitStop(stream->unit);
}

// ---------------- queues ----------------

struct HostAudioQueue {
    AudioQueueRef queue;
    HostBufferPlayed played;
    void *context;
};

static void played_callback(void *reference, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    (void)queue;
    HostAudioQueue *host = reference;
    host->played(host->context, host, (HostAudioBuffer *)buffer);
}

static UInt32 format_flags(HostSampleType type) {
    if (type == HOST_SAMPLES_S16)
        return kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    if (type == HOST_SAMPLES_F32)
        return kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    return kAudioFormatFlagIsPacked;   // unsigned 8-bit
}

HostAudioQueue *host_audio_queue_new(const HostPcmFormat *format, HostBufferPlayed played, void *context) {
    static const UInt32 bits[] = {[HOST_SAMPLES_U8] = 8, [HOST_SAMPLES_S16] = 16, [HOST_SAMPLES_F32] = 32};
    AudioStreamBasicDescription description = {0};
    description.mSampleRate = format->rate;
    description.mFormatID = kAudioFormatLinearPCM;
    description.mFormatFlags = format_flags(format->type);
    description.mChannelsPerFrame = format->channels;
    description.mFramesPerPacket = 1;
    description.mBitsPerChannel = bits[format->type];
    description.mBytesPerPacket = format->channels * bits[format->type] / 8;
    description.mBytesPerFrame = description.mBytesPerPacket;
    HostAudioQueue *host = calloc(1, sizeof *host);
    host->played = played;
    host->context = context;
    if (AudioQueueNewOutput(&description, played_callback, host, NULL, NULL, 0, &host->queue) != noErr) {
        free(host);
        return NULL;
    }
    return host;
}

void host_audio_queue_dispose(HostAudioQueue *queue) {
    AudioQueueDispose(queue->queue, true);
    free(queue);
}

void host_audio_queue_start(HostAudioQueue *queue) {
    AudioQueueStart(queue->queue, NULL);
}

void host_audio_queue_pause(HostAudioQueue *queue) {
    AudioQueuePause(queue->queue);
}

void host_audio_queue_stop(HostAudioQueue *queue) {
    AudioQueueStop(queue->queue, true);
}

void host_audio_queue_set_volume(HostAudioQueue *queue, float gain) {
    AudioQueueSetParameter(queue->queue, kAudioQueueParam_Volume, gain);
}

HostAudioBuffer *host_audio_buffer_new(HostAudioQueue *queue, uint32_t capacity) {
    AudioQueueBufferRef buffer;
    if (AudioQueueAllocateBuffer(queue->queue, capacity, &buffer) != noErr)
        return NULL;
    return (HostAudioBuffer *)buffer;
}

void host_audio_buffer_free(HostAudioQueue *queue, HostAudioBuffer *buffer) {
    AudioQueueFreeBuffer(queue->queue, (AudioQueueBufferRef)buffer);
}

void *host_audio_buffer_data(HostAudioBuffer *buffer) {
    return ((AudioQueueBufferRef)buffer)->mAudioData;
}

uint32_t host_audio_buffer_capacity(HostAudioBuffer *buffer) {
    return ((AudioQueueBufferRef)buffer)->mAudioDataBytesCapacity;
}

void host_audio_buffer_set_user(HostAudioBuffer *buffer, void *user) {
    ((AudioQueueBufferRef)buffer)->mUserData = user;
}

void *host_audio_buffer_user(HostAudioBuffer *buffer) {
    return ((AudioQueueBufferRef)buffer)->mUserData;
}

void host_audio_queue_enqueue(HostAudioQueue *queue, HostAudioBuffer *buffer, uint32_t size) {
    ((AudioQueueBufferRef)buffer)->mAudioDataByteSize = size;
    AudioQueueEnqueueBuffer(queue->queue, (AudioQueueBufferRef)buffer, 0, NULL);
}
