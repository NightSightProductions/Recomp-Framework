// host/audio.h on SDL3: both shapes are an SDL audio stream on the default playback device whose callback is asked
// for more bytes. A stream hands the request to the caller's render function; a queue answers it from the buffers
// queued on it, in order, and reports each buffer when its last byte has been handed to SDL.
#include <SDL3/SDL.h>
#include <stdlib.h>
#include "host/audio.h"
#include "host/sdl3/start.h"

// ---------------- streams ----------------

#define STREAM_CHANNELS 2
#define STREAM_FRAME_BYTES (STREAM_CHANNELS * sizeof(float))

struct HostAudioStream {
    SDL_AudioStream *sdl_stream;
    HostAudioLayout layout;
    HostAudioRender render;
    void *context;
    // what the render function fills, grown to the largest request so far
    uint32_t capacity_frames;
    float *interleaved;
    // planar layout only
    float *left;
    float *right;
};

// Returns 0 when out of memory.
static int stream_reserve(HostAudioStream *stream, uint32_t frames) {
    if (frames <= stream->capacity_frames)
        return 1;
    float *interleaved = realloc(stream->interleaved, frames * STREAM_FRAME_BYTES);
    if (!interleaved)
        return 0;
    stream->interleaved = interleaved;
    if (stream->layout == HOST_AUDIO_PLANAR) {
        float *left = realloc(stream->left, frames * sizeof(float));
        if (left)
            stream->left = left;
        float *right = realloc(stream->right, frames * sizeof(float));
        if (right)
            stream->right = right;
        if (!left || !right)
            return 0;
    }
    stream->capacity_frames = frames;
    return 1;
}

// SDL's audio thread: the device will soon need `additional_bytes` more.
static void SDLCALL stream_wants_samples(void *userdata, SDL_AudioStream *sdl_stream, int additional_bytes,
                                         int total_bytes) {
    (void)total_bytes;
    HostAudioStream *stream = userdata;
    uint32_t frames = (uint32_t)additional_bytes / STREAM_FRAME_BYTES;
    if (!frames || !stream_reserve(stream, frames))
        return;
    if (stream->layout == HOST_AUDIO_PLANAR) {
        float *channels[STREAM_CHANNELS] = { stream->left, stream->right };
        stream->render(stream->context, channels, frames);
        for (uint32_t frame = 0; frame < frames; frame++) {
            stream->interleaved[frame * 2] = stream->left[frame];
            stream->interleaved[frame * 2 + 1] = stream->right[frame];
        }
    } else {
        float *channels[STREAM_CHANNELS] = { stream->interleaved, NULL };
        stream->render(stream->context, channels, frames);
    }
    SDL_PutAudioStreamData(sdl_stream, stream->interleaved, (int)(frames * STREAM_FRAME_BYTES));
}

HostAudioStream *host_audio_stream_open(double rate, HostAudioLayout layout, HostAudioRender render, void *context) {
    if (!host_sdl_start(SDL_INIT_AUDIO))
        return NULL;
    HostAudioStream *stream = calloc(1, sizeof *stream);
    if (!stream)
        return NULL;
    stream->layout = layout;
    stream->render = render;
    stream->context = context;
    SDL_AudioSpec format = { SDL_AUDIO_F32, STREAM_CHANNELS, (int)rate };
    // the device starts paused, which is "ready but not started"
    stream->sdl_stream =
        SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &format, stream_wants_samples, stream);
    if (!stream->sdl_stream) {
        free(stream);
        return NULL;
    }
    return stream;
}

int host_audio_stream_start(HostAudioStream *stream) {
    return SDL_ResumeAudioStreamDevice(stream->sdl_stream);
}

void host_audio_stream_stop(HostAudioStream *stream) {
    SDL_PauseAudioStreamDevice(stream->sdl_stream);
}

// ---------------- queues ----------------

struct HostAudioBuffer {
    void *data;
    uint32_t capacity;
    uint32_t size;   // the bytes to play, set when it is queued
    uint32_t handed_over;   // how many of them SDL has taken so far
    void *user;
    HostAudioBuffer *next_waiting;   // the buffer queued after this one
    HostAudioBuffer *next_of_queue;   // the next buffer made for the same queue, queued or not
};

struct HostAudioQueue {
    SDL_AudioStream *sdl_stream;
    SDL_Mutex *lock;   // guards the three lists below; never held while `played` runs, which may queue a buffer
    HostAudioBuffer *first_waiting;
    HostAudioBuffer *last_waiting;
    HostAudioBuffer *buffers;   // every buffer made for the queue, to free with it
    HostBufferPlayed played;
    void *context;
};

// SDL's audio thread: the device will soon need `additional_bytes` more. Hands over what is waiting, up to that
// much; with nothing waiting, SDL plays silence.
static void SDLCALL queue_wants_samples(void *userdata, SDL_AudioStream *sdl_stream, int additional_bytes,
                                        int total_bytes) {
    (void)total_bytes;
    HostAudioQueue *queue = userdata;
    uint32_t wanted = (uint32_t)additional_bytes;
    while (wanted > 0) {
        SDL_LockMutex(queue->lock);
        HostAudioBuffer *buffer = queue->first_waiting;
        if (!buffer) {
            SDL_UnlockMutex(queue->lock);
            return;
        }
        uint32_t left_in_buffer = buffer->size - buffer->handed_over;
        uint32_t bytes = left_in_buffer < wanted ? left_in_buffer : wanted;
        SDL_PutAudioStreamData(sdl_stream, (uint8_t *)buffer->data + buffer->handed_over, (int)bytes);
        buffer->handed_over += bytes;
        wanted -= bytes;
        int finished = buffer->handed_over == buffer->size;
        if (finished) {
            queue->first_waiting = buffer->next_waiting;
            if (!queue->first_waiting)
                queue->last_waiting = NULL;
        }
        SDL_UnlockMutex(queue->lock);
        if (finished)
            queue->played(queue->context, queue, buffer);
    }
}

HostAudioQueue *host_audio_queue_new(const HostPcmFormat *format, HostBufferPlayed played, void *context) {
    static const SDL_AudioFormat sdl_formats[] = {
        [HOST_SAMPLES_U8] = SDL_AUDIO_U8,
        [HOST_SAMPLES_S16] = SDL_AUDIO_S16,
        [HOST_SAMPLES_F32] = SDL_AUDIO_F32,
    };
    if (!host_sdl_start(SDL_INIT_AUDIO))
        return NULL;
    HostAudioQueue *queue = calloc(1, sizeof *queue);
    if (!queue)
        return NULL;
    queue->played = played;
    queue->context = context;
    queue->lock = SDL_CreateMutex();
    SDL_AudioSpec sdl_format = { sdl_formats[format->type], (int)format->channels, (int)format->rate };
    // the device starts paused, which is a stopped queue
    if (queue->lock)
        queue->sdl_stream =
            SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &sdl_format, queue_wants_samples, queue);
    if (!queue->sdl_stream) {
        SDL_DestroyMutex(queue->lock);
        free(queue);
        return NULL;
    }
    return queue;
}

void host_audio_queue_dispose(HostAudioQueue *queue) {
    SDL_DestroyAudioStream(queue->sdl_stream);   // returns once the callback isn't running
    HostAudioBuffer *buffer = queue->buffers;
    while (buffer) {
        HostAudioBuffer *next = buffer->next_of_queue;
        free(buffer->data);
        free(buffer);
        buffer = next;
    }
    SDL_DestroyMutex(queue->lock);
    free(queue);
}

void host_audio_queue_start(HostAudioQueue *queue) {
    SDL_ResumeAudioStreamDevice(queue->sdl_stream);
}

void host_audio_queue_pause(HostAudioQueue *queue) {
    SDL_PauseAudioStreamDevice(queue->sdl_stream);
}

// The dropped buffers are not reported as played.
void host_audio_queue_stop(HostAudioQueue *queue) {
    SDL_PauseAudioStreamDevice(queue->sdl_stream);
    SDL_LockMutex(queue->lock);
    queue->last_waiting = NULL;
    queue->first_waiting = NULL;
    SDL_UnlockMutex(queue->lock);
    SDL_ClearAudioStream(queue->sdl_stream);   // what SDL had taken but not played yet
}

void host_audio_queue_set_volume(HostAudioQueue *queue, float gain) {
    SDL_SetAudioStreamGain(queue->sdl_stream, gain);
}

HostAudioBuffer *host_audio_buffer_new(HostAudioQueue *queue, uint32_t capacity) {
    HostAudioBuffer *buffer = calloc(1, sizeof *buffer);
    if (!buffer)
        return NULL;
    buffer->data = malloc(capacity ? capacity : 1);
    if (!buffer->data) {
        free(buffer);
        return NULL;
    }
    buffer->capacity = capacity;
    SDL_LockMutex(queue->lock);
    buffer->next_of_queue = queue->buffers;
    queue->buffers = buffer;
    SDL_UnlockMutex(queue->lock);
    return buffer;
}

// The buffer must not be waiting to play.
void host_audio_buffer_free(HostAudioQueue *queue, HostAudioBuffer *buffer) {
    SDL_LockMutex(queue->lock);
    HostAudioBuffer **link = &queue->buffers;
    while (*link && *link != buffer)
        link = &(*link)->next_of_queue;
    if (*link)
        *link = buffer->next_of_queue;
    SDL_UnlockMutex(queue->lock);
    free(buffer->data);
    free(buffer);
}

void *host_audio_buffer_data(HostAudioBuffer *buffer) {
    return buffer->data;
}

uint32_t host_audio_buffer_capacity(HostAudioBuffer *buffer) {
    return buffer->capacity;
}

void host_audio_buffer_set_user(HostAudioBuffer *buffer, void *user) {
    buffer->user = user;
}

void *host_audio_buffer_user(HostAudioBuffer *buffer) {
    return buffer->user;
}

void host_audio_queue_enqueue(HostAudioQueue *queue, HostAudioBuffer *buffer, uint32_t size) {
    buffer->size = size;
    buffer->handed_over = 0;
    buffer->next_waiting = NULL;
    SDL_LockMutex(queue->lock);
    if (queue->last_waiting)
        queue->last_waiting->next_waiting = buffer;
    else
        queue->first_waiting = buffer;
    queue->last_waiting = buffer;
    SDL_UnlockMutex(queue->lock);
}
