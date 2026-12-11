// Sound output on the host's default device, in the two shapes the runtimes' audio APIs need. Each OS's version is
// host/<os>/audio.c.
//
// A stream asks for samples: the host calls a render function on its audio thread whenever it needs the next frames
// (XAudio2, WASAPI, FMOD). A queue plays buffers handed to it in order and says when each one has played (winmm's
// waveOut, Bink's movie sound).
#pragma once
#include <stdint.h>

// ---------------- streams: stereo 32-bit float ----------------

typedef struct HostAudioStream HostAudioStream;

typedef enum {
    HOST_AUDIO_INTERLEAVED,   // one buffer: left, right, left, right...
    HOST_AUDIO_PLANAR,        // one buffer per channel
} HostAudioLayout;

// Fills `frames` frames. Interleaved: channels[0] holds them all. Planar: channels[0] is the left channel, and
// channels[1] the right one, or NULL when the device takes only one. Runs on the host's audio thread.
typedef void (*HostAudioRender)(void *context, float *const *channels, uint32_t frames);

// A stream at `rate` frames per second, ready but not started; NULL when there is no output device.
HostAudioStream *host_audio_stream_open(double rate, HostAudioLayout layout, HostAudioRender render, void *context);
int host_audio_stream_start(HostAudioStream *stream);   // 1 when it started
void host_audio_stream_stop(HostAudioStream *stream);

// ---------------- queues: buffers of PCM ----------------

typedef struct HostAudioQueue HostAudioQueue;
typedef struct HostAudioBuffer HostAudioBuffer;

typedef enum {
    HOST_SAMPLES_U8,    // unsigned 8-bit
    HOST_SAMPLES_S16,   // signed 16-bit
    HOST_SAMPLES_F32,   // 32-bit float
} HostSampleType;

typedef struct {
    double rate;         // frames per second
    uint32_t channels;   // interleaved
    HostSampleType type;
} HostPcmFormat;

// Called on the host's audio thread when `buffer` has played. The buffer is the caller's again: it may fill it and
// queue it again, or free it.
typedef void (*HostBufferPlayed)(void *context, HostAudioQueue *queue, HostAudioBuffer *buffer);

// A stopped queue; NULL when the host can't play the format.
HostAudioQueue *host_audio_queue_new(const HostPcmFormat *format, HostBufferPlayed played, void *context);
// Stops at once (the queued buffers don't play) and frees the queue with its buffers.
void host_audio_queue_dispose(HostAudioQueue *queue);
void host_audio_queue_start(HostAudioQueue *queue);
void host_audio_queue_pause(HostAudioQueue *queue);
// Stops at once, dropping the queued buffers. Whether they are still reported as played depends on the host, so a
// caller that must know keeps its own list of what it queued.
void host_audio_queue_stop(HostAudioQueue *queue);
void host_audio_queue_set_volume(HostAudioQueue *queue, float gain);   // 0 to 1

// A buffer of `capacity` bytes for the queue; NULL when out of memory.
HostAudioBuffer *host_audio_buffer_new(HostAudioQueue *queue, uint32_t capacity);
void host_audio_buffer_free(HostAudioQueue *queue, HostAudioBuffer *buffer);
void *host_audio_buffer_data(HostAudioBuffer *buffer);
uint32_t host_audio_buffer_capacity(HostAudioBuffer *buffer);
// a pointer of the caller's, kept with the buffer
void host_audio_buffer_set_user(HostAudioBuffer *buffer, void *user);
void *host_audio_buffer_user(HostAudioBuffer *buffer);
// Queues the buffer's first `size` bytes.
void host_audio_queue_enqueue(HostAudioQueue *queue, HostAudioBuffer *buffer, uint32_t size);
