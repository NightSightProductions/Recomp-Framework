// Bink 1 movies for 32-bit games, decoded with FFmpeg's binkvideo decoder (when built with HAVE_FFMPEG).
//
// The game drives the Bink "frame buffers" API: it asks for buffer sizes (BinkGetFrameBuffersInfo),
// allocates the planes itself, registers them (BinkRegisterFrameBuffers), then per frame calls
// BinkWait / BinkDoFrame / BinkGetRects / BinkNextFrame and uploads Frames[FrameNum] to textures.
//
// Guest structures (32-bit):
//   HBINK prefix: +0 Width, +4 Height, +8 Frames, +0xC FrameNum (1-based), +0x10 LastFrameNum,
//                 +0x14 FrameRate, +0x18 FrameRateDiv, +0x1C ReadError (must stay 0)
//   BINKFRAMEBUFFERS: +0 TotalFrames, +4 YABufferWidth, +8 YABufferHeight, +0xC cRcBBufferWidth,
//                 +0x10 cRcBBufferHeight, +0x14 FrameNum (buffer index), +0x18 Frames[]:
//                 each 0x30 = Y, cR, cB, A planes of {Allocate, Buffer, BufferPitch}
// Without FFmpeg, movies still open and play to their end at the right speed, as black frames.
// Audio tracks are ignored (the game's audio engine is not hooked up).
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#ifdef HAVE_FFMPEG
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include "host/audio.h"
#include <pthread.h>
#endif

#define RET(v) (c->eax = (uint32_t)(v))
// HBINK prefix
#define BINK_WIDTH 0x00
#define BINK_HEIGHT 0x04
#define BINK_FRAMES 0x08
#define BINK_FRAME_NUM 0x0C   // 1-based
#define BINK_LAST_FRAME_NUM 0x10
#define BINK_FRAME_RATE 0x14
#define BINK_FRAME_RATE_DIV 0x18
// BINKFRAMEBUFFERS, and each buffer set's planes (Y, cR, cB, A): { Allocate +0, Buffer +4, BufferPitch +8 }
#define FB_TOTAL_FRAMES 0x00
#define FB_YA_WIDTH 0x04
#define FB_YA_HEIGHT 0x08
#define FB_CRCB_WIDTH 0x0C
#define FB_CRCB_HEIGHT 0x10
#define FB_FRAME_NUM 0x14   // the buffer set in use
#define FB_SETS 0x18
#define FB_SET_SIZE 0x30
#define PLANE_SIZE 12
#define PLANE_ALLOCATE 0
#define PLANE_BUFFER 4
#define PLANE_PITCH 8
#define MAX_MOVIES 16
typedef struct {
    uint32_t handle;   // guest HBINK
    const uint8_t *data;   // the movie file, in memory
    size_t size;
    size_t pos;
    uint32_t frames;
    uint32_t width;
    uint32_t height;
    uint32_t frame_rate;   // frames per second = frame_rate / frame_rate_div
    uint32_t frame_rate_div;
    uint32_t alpha;
    double start;
    uint32_t start_frame;   // pacing clock
    uint32_t frame_buffers;   // registered BINKFRAMEBUFFERS (guest), 0 if none
    size_t mapped;   // nonzero: data is an mmap of a movie file
    int paused;
#ifdef HAVE_FFMPEG
    AVFormatContext *format;
    AVIOContext *io;
    AVCodecContext *decoder;
    int video_stream;
    AVPacket *packet;
    AVFrame *frame;
    int decoder_ok;
    // audio: one track decoded by FFmpeg and played through a host audio queue
    AVCodecContext *audio_decoder;
    AVFrame *audio_frame;
    int audio_stream;
    int audio_channels;
    int audio_rate;
    int audio_started;
    int audio_lock_ready;
    int volume_set;   // BinkSetVolume was called: audio_open keeps its volume
    HostAudioQueue *audio_queue;
    float *ring;   // interleaved float samples waiting for the audio queue
    size_t ring_capacity;
    size_t ring_head;
    size_t ring_count;
    pthread_mutex_t audio_lock;
    float volume;
#endif
} Movie;
static Movie movies[MAX_MOVIES];

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
static Movie *find(uint32_t handle) {
    for (int i = 0; i < MAX_MOVIES; i++)
        if (movies[i].handle && movies[i].handle == handle)
            return &movies[i];
    return NULL;
}
static int verbose(void) {
    static int enabled = -1;
    // RT32_BINK_DEBUG=1: log the Bink movie calls and decoded frames in detail
    if (enabled < 0)
        enabled = getenv("RT32_BINK_DEBUG") != NULL;
    return enabled;
}

#ifdef HAVE_FFMPEG
static int io_read(void *opaque, uint8_t *buf, int n) {
    Movie *m = opaque;
    size_t left = m->size - m->pos;
    if (!left)
        return AVERROR_EOF;
    if ((size_t)n > left)
        n = (int)left;
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return n;
}
static int64_t io_seek(void *opaque, int64_t offset, int whence) {
    Movie *m = opaque;
    if (whence == AVSEEK_SIZE)
        return (int64_t)m->size;
    whence &= ~AVSEEK_FORCE;
    int64_t position = whence == SEEK_SET   ? offset
                       : whence == SEEK_CUR ? (int64_t)m->pos + offset
                       : whence == SEEK_END ? (int64_t)m->size + offset
                                            : -1;
    if (position < 0 || position > (int64_t)m->size)
        return -1;
    m->pos = (size_t)position;
    return position;
}
// ---- movie audio. Bink plays its own sound track; the shim used to ignore it. ----
// The demuxer hands out audio packets interleaved with the video, so audio is decoded as the video advances and queued
// in a ring that a host audio queue drains. RT32_BINK_NOAUDIO=1 turns it off. BinkSetVolume scales it (32768 = full).
static uint32_t bink_track0;
static int bink_track_set;
// Queue callback (runs on the host's audio thread): fill one buffer from the ring. If the ring runs dry the rest
// is filled with silence, so a late video frame gives a brief gap instead of stopping the queue.
static void audio_queue_callback(void *user_data, HostAudioQueue *queue, HostAudioBuffer *buffer) {
    Movie *m = user_data;
    size_t want = host_audio_buffer_capacity(buffer) / sizeof(float);
    size_t got = 0;
    float *out = host_audio_buffer_data(buffer);
    pthread_mutex_lock(&m->audio_lock);
    float volume = m->volume;
    while (got < want && m->ring_count) {
        out[got++] = m->ring[m->ring_head] * volume;
        m->ring_head = (m->ring_head + 1) % m->ring_capacity;
        m->ring_count--;
    }
    pthread_mutex_unlock(&m->audio_lock);
    while (got < want)
        out[got++] = 0;
    host_audio_queue_enqueue(queue, buffer, (uint32_t)(want * sizeof(float)));
}
// Called on the game's thread for each decoded audio frame: convert whatever sample format FFmpeg produced to
// interleaved float and append to the ring (samples are dropped if the ring is full: about 4 s of sound).
// Playback starts only once 100 ms is buffered, so it does not stutter at the start.
static void audio_push(Movie *m) {
    AVFrame *frame = m->audio_frame;
    int channels = m->audio_channels;
    int samples = frame->nb_samples;
    pthread_mutex_lock(&m->audio_lock);
    for (int i = 0; i < samples; i++)
        for (int k = 0; k < channels; k++) {
            float sample = 0;
            switch (frame->format) {
            case AV_SAMPLE_FMT_FLT:
                sample = ((const float *)frame->data[0])[i * channels + k];
                break;
            case AV_SAMPLE_FMT_FLTP:
                sample = ((const float *)frame->extended_data[k])[i];
                break;
            case AV_SAMPLE_FMT_S16:
                sample = ((const int16_t *)frame->data[0])[i * channels + k] / 32768.0f;
                break;
            case AV_SAMPLE_FMT_S16P:
                sample = ((const int16_t *)frame->extended_data[k])[i] / 32768.0f;
                break;
            default:
                break;
            }
            if (m->ring_count < m->ring_capacity) {
                m->ring[(m->ring_head + m->ring_count) % m->ring_capacity] = sample;
                m->ring_count++;
            }
        }
    size_t have = m->ring_count;
    pthread_mutex_unlock(&m->audio_lock);
    if (!m->audio_started && m->audio_queue &&
        have >= (size_t)(m->audio_rate * channels / 10)) {   // 100 ms buffered: start
        m->audio_started = 1;
        for (int i = 0; i < 3; i++) {
            HostAudioBuffer *buffer =
                host_audio_buffer_new(m->audio_queue, (uint32_t)((m->audio_rate / 20) * channels * sizeof(float)));
            if (buffer)
                audio_queue_callback(m, m->audio_queue, buffer);
        }
        if (!m->paused)
            host_audio_queue_start(m->audio_queue);
    }
}
// Stop and free everything audio. Safe to call when audio was never opened.
static void audio_close(Movie *m) {
    if (m->audio_queue) {
        host_audio_queue_stop(m->audio_queue);
        host_audio_queue_dispose(m->audio_queue);
        m->audio_queue = NULL;
    }
    if (m->audio_decoder)
        avcodec_free_context(&m->audio_decoder);
    if (m->audio_frame)
        av_frame_free(&m->audio_frame);
    if (m->ring) {
        free(m->ring);
        m->ring = NULL;
    }
    if (m->audio_lock_ready) {
        pthread_mutex_destroy(&m->audio_lock);
        m->audio_lock_ready = 0;
    }
    m->audio_stream = -1;
    m->audio_started = 0;
    m->ring_count = m->ring_head = 0;
}
// Find the sound track (the one chosen with BinkSetSoundTrack, else the first), open its decoder and create the
// host audio queue. Any failure just leaves the movie silent; video is unaffected.
static void audio_open(Movie *m) {
    m->audio_stream = -1;
    if (getenv("RT32_BINK_NOAUDIO"))
        return;
    int audio_tracks = 0;
    for (unsigned i = 0; i < m->format->nb_streams; i++) {
        AVStream *stream = m->format->streams[i];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        audio_tracks++;
        if (m->audio_stream < 0 || (bink_track_set && stream->id == (int)bink_track0))
            m->audio_stream = (int)i;
    }
    if (m->audio_stream < 0)
        return;
    AVStream *stream = m->format->streams[m->audio_stream];
    const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        fprintf(stderr, "[bink] audio: no decoder for codec %d\n", stream->codecpar->codec_id);
        m->audio_stream = -1;
        return;
    }
    m->audio_decoder = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(m->audio_decoder, stream->codecpar);
    if (avcodec_open2(m->audio_decoder, codec, NULL) < 0) {
        fprintf(stderr, "[bink] audio: decoder open failed\n");
        audio_close(m);
        return;
    }
    m->audio_frame = av_frame_alloc();
    m->audio_channels = m->audio_decoder->ch_layout.nb_channels;
    m->audio_rate = m->audio_decoder->sample_rate;
    if (m->audio_channels < 1 || m->audio_channels > 8 || m->audio_rate < 8000) {
        fprintf(stderr, "[bink] audio: unsupported layout (%d ch, %d Hz)\n", m->audio_channels, m->audio_rate);
        audio_close(m);
        return;
    }
    pthread_mutex_init(&m->audio_lock, NULL);
    m->audio_lock_ready = 1;
    m->ring_capacity = (size_t)m->audio_rate * (size_t)m->audio_channels * 4;
    m->ring = malloc(m->ring_capacity * sizeof(float));
    m->ring_head = m->ring_count = 0;
    if (!m->volume_set)
        m->volume = 1.0f;
    HostPcmFormat format = { .rate = m->audio_rate, .channels = (uint32_t)m->audio_channels, .type = HOST_SAMPLES_F32 };
    m->audio_queue = host_audio_queue_new(&format, audio_queue_callback, m);
    if (!m->audio_queue) {
        fprintf(stderr, "[bink] audio: no audio queue\n");
        audio_close(m);
        return;
    }
    fprintf(stderr, "[bink] audio: %d track(s), playing stream %d (track id %d): %d ch, %d Hz, volume %.2f\n",
            audio_tracks, m->audio_stream, stream->id, m->audio_channels, m->audio_rate, m->volume);
}
static void dec_close(Movie *m) {
    audio_close(m);
    if (m->decoder)
        avcodec_free_context(&m->decoder);
    if (m->format)
        avformat_close_input(&m->format);
    if (m->io) {
        av_freep(&m->io->buffer);
        avio_context_free(&m->io);
    }
    if (m->packet)
        av_packet_free(&m->packet);
    if (m->frame)
        av_frame_free(&m->frame);
    m->decoder_ok = 0;
}
static int dec_open(Movie *m) {
    m->pos = 0;
    uint8_t *io_buffer = av_malloc(65536);
    m->io = avio_alloc_context(io_buffer, 65536, 0, m, io_read, NULL, io_seek);
    m->format = avformat_alloc_context();
    m->format->pb = m->io;
    if (avformat_open_input(&m->format, NULL, NULL, NULL) < 0) {
        m->format = NULL;
        fprintf(stderr, "[bink] ffmpeg: can't open the in-memory movie\n");
        return 0;
    }
    avformat_find_stream_info(m->format, NULL);
    m->video_stream = av_find_best_stream(m->format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (m->video_stream < 0) {
        fprintf(stderr, "[bink] ffmpeg: no video stream\n");
        return 0;
    }
    AVStream *stream = m->format->streams[m->video_stream];
    const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        fprintf(stderr, "[bink] ffmpeg: no decoder for codec %d\n", stream->codecpar->codec_id);
        return 0;
    }
    m->decoder = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(m->decoder, stream->codecpar);
    if (avcodec_open2(m->decoder, codec, NULL) < 0) {
        fprintf(stderr, "[bink] ffmpeg: decoder open failed\n");
        return 0;
    }
    m->packet = av_packet_alloc();
    m->frame = av_frame_alloc();
    m->decoder_ok = 1;
    audio_open(m);
    return 1;
}
// decode the next video frame into m->frame; 0 at end of stream or on error
static int dec_next(Movie *m) {
    for (;;) {
        int result = avcodec_receive_frame(m->decoder, m->frame);
        if (result == 0)
            return 1;
        if (result != AVERROR(EAGAIN))
            return 0;
        for (;;) {
            result = av_read_frame(m->format, m->packet);
            if (result < 0) {
                avcodec_send_packet(m->decoder, NULL);
                break;
            }
            if (m->packet->stream_index == m->video_stream) {
                avcodec_send_packet(m->decoder, m->packet);
                av_packet_unref(m->packet);
                break;
            }
            // audio packets arrive interleaved with video packets: decode them as we pass them on the
            // way to the next video frame
            if (m->audio_decoder && m->packet->stream_index == m->audio_stream) {
                if (avcodec_send_packet(m->audio_decoder, m->packet) == 0)
                    while (avcodec_receive_frame(m->audio_decoder, m->audio_frame) == 0)
                        audio_push(m);
            }
            av_packet_unref(m->packet);
        }
    }
}
// copy the decoded planes into the registered buffer set idx
static void copy_planes(Movie *m, int buffer_set) {
    if (!m->frame_buffers)
        return;
    uint32_t set = m->frame_buffers + FB_SETS + FB_SET_SIZE * (uint32_t)buffer_set;
    AVFrame *frame = m->frame;
    for (int plane = 0; plane < 4; plane++) {
        uint32_t buf = rd32(set + PLANE_SIZE * plane + PLANE_BUFFER);
        uint32_t pitch = rd32(set + PLANE_SIZE * plane + PLANE_PITCH);
        if (!buf || !pitch)
            continue;
        int source = plane == 0   ? 0
                     : plane == 1 ? 2
                     : plane == 2 ? 1
                                  : 3;   // Bink order Y, cR, cB, A; FFmpeg Y, U(Cb), V(Cr), A
        if (source >= AV_NUM_DATA_POINTERS || !frame->data[source]) {   // no alpha in the stream: opaque
            if (plane == 3) {
                uint32_t height = rd32(m->frame_buffers + FB_YA_HEIGHT);
                for (uint32_t y = 0; y < height; y++)
                    memset(G2H(buf + y * pitch), 255, pitch);
            }
            continue;
        }
        int plane_width = plane == 1 || plane == 2 ? (frame->width + 1) / 2 : frame->width;
        int plane_height = plane == 1 || plane == 2 ? (frame->height + 1) / 2 : frame->height;
        int row_bytes = plane_width < (int)pitch ? plane_width : (int)pitch;
        for (int y = 0; y < plane_height; y++)
            memcpy(G2H(buf + (uint32_t)y * pitch), frame->data[source] + (size_t)y * frame->linesize[source],
                   row_bytes);
    }
}
#endif

// BinkOpen(name_or_memory, flags)
// A movie given by file name (no BINKFROMMEMORY flag): Windows-style relative path, mapped read-only.
// Tried relative to the working directory and to Binaries/Win32 (where Windows builds run from).
static const uint8_t *map_movie(const char *name, size_t *size) {
    char rel[1024];
    snprintf(rel, sizeof rel, "%s", name);
    for (char *ch = rel; *ch; ch++)
        if (*ch == '\\')
            *ch = '/';
    char candidates[2][1100];
    snprintf(candidates[0], sizeof candidates[0], "%s", rel);
    snprintf(candidates[1], sizeof candidates[1], "Binaries/Win32/%s", rel);
    for (int i = 0; i < 2; i++) {
        int fd = open(candidates[i], O_RDONLY);
        if (fd < 0)
            continue;
        struct stat st;
        if (fstat(fd, &st) != 0 || st.st_size < 44) {
            close(fd);
            continue;
        }
        void *movie = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (movie == MAP_FAILED)
            continue;
        *size = (size_t)st.st_size;
        return movie;
    }
    return NULL;
}
static void BinkOpen_impl(CPU *c) {
    const uint8_t *data = ARG(0) ? (const uint8_t *)G2H(ARG(0)) : NULL;
    size_t mapped = 0;
    const char *fname = NULL;
    if (data && !(ARG(1) & 0x04000000u)) {   // not BINKFROMMEMORY: a file name
        fname = (const char *)data;
        data = map_movie(fname, &mapped);
        if (!data) {
            fprintf(stderr, "[bink] BinkOpen(%s): file not found\n", fname);
            RET(0);
            return;
        }
    }
    if (!data || !(data[0] == 'B' && data[1] == 'I' && data[2] == 'K')) {
        fprintf(stderr, "[bink] BinkOpen(%s, 0x%x): not a Bink 1 movie\n", fname ? fname : "memory", ARG(1));
        if (mapped)
            munmap((void *)data, mapped);
        RET(0);
        return;
    }
    Movie *m = NULL;
    for (int i = 0; i < MAX_MOVIES; i++)
        if (!movies[i].handle) {
            m = &movies[i];
            break;
        }
    if (!m) {
        fprintf(stderr, "[bink] too many open movies\n");
        RET(0);
        return;
    }
    memset(m, 0, sizeof *m);
    m->data = data;
    m->size = (size_t)(*(const uint32_t *)(data + 4)) + 8;
    m->mapped = mapped;
    if (mapped && m->size > mapped)
        m->size = mapped;
    m->frames = *(const uint32_t *)(data + 8);
    m->width = *(const uint32_t *)(data + 20);
    m->height = *(const uint32_t *)(data + 24);
    m->frame_rate = *(const uint32_t *)(data + 28);
    m->frame_rate_div = *(const uint32_t *)(data + 32);
    if (!m->frame_rate || !m->frame_rate_div) {
        m->frame_rate = 30;
        m->frame_rate_div = 1;
    }
    m->alpha = (*(const uint32_t *)(data + 36) >> 20) & 1;
    uint32_t handle = gmalloc(4096);
    memset(G2H(handle), 0, 4096);
    wr32(handle + BINK_WIDTH, m->width);
    wr32(handle + BINK_HEIGHT, m->height);
    wr32(handle + BINK_FRAMES, m->frames);
    wr32(handle + BINK_FRAME_NUM, 1);
    wr32(handle + BINK_LAST_FRAME_NUM, 0);
    wr32(handle + BINK_FRAME_RATE, m->frame_rate);
    wr32(handle + BINK_FRAME_RATE_DIV, m->frame_rate_div);
    m->handle = handle;
    m->start = now_s();
    m->start_frame = 1;
    int decoding = 0;
#ifdef HAVE_FFMPEG
    decoding = dec_open(m);
    if (!decoding)
        dec_close(m);
#endif
    fprintf(stderr, "[bink] BinkOpen(%s %ux%u, %u frames at %.2f fps%s, %zu bytes) -> 0x%x%s\n",
            fname ? fname : "in-memory", m->width, m->height, m->frames, (double)m->frame_rate / m->frame_rate_div,
            m->alpha ? ", alpha" : "", m->size, handle, decoding ? " (ffmpeg)" : " (no decoder: black frames)");
    RET(handle);
}
void I__BinkClose(CPU *c) {
    Movie *m = find(ARG(0));
    if (!m) {
        RET(0);
        return;
    }
    if (verbose())
        fprintf(stderr, "[bink] BinkClose(0x%x) at frame %u/%u\n", m->handle, rd32(m->handle + BINK_FRAME_NUM),
                m->frames);
#ifdef HAVE_FFMPEG
    dec_close(m);
#endif
    if (m->mapped)
        munmap((void *)m->data, m->mapped);
    gfree(m->handle);
    m->handle = 0;
    RET(0);
}
// 1 = not time for the next frame yet
void I__BinkWait(CPU *c) {
    Movie *m = find(ARG(0));
    if (!m || m->paused) {
        RET(m ? 1 : 0);
        return;
    }
    uint32_t frame_num = rd32(m->handle + BINK_FRAME_NUM);
    double due = m->start + (double)(frame_num - m->start_frame) * m->frame_rate_div / m->frame_rate;
    RET(now_s() < due ? 1 : 0);
}
static void BinkDoFrame_impl(CPU *c) {
    Movie *m = find(ARG(0));
    if (!m) {
        RET(0);
        return;
    }
    uint32_t frame_num = rd32(m->handle + BINK_FRAME_NUM);
    int buffer_set = 0;
    if (m->frame_buffers) {
        uint32_t sets = rd32(m->frame_buffers + FB_TOTAL_FRAMES);
        buffer_set = sets ? (int)((rd32(m->frame_buffers + FB_FRAME_NUM) + 1) % sets) : 0;
    }
#ifdef HAVE_FFMPEG
    if (m->decoder_ok) {
        if (dec_next(m))
            copy_planes(m, buffer_set);
        else if (verbose())
            fprintf(stderr, "[bink] decode ended early at frame %u\n", frame_num);
    }
#endif
    if (m->frame_buffers)
        wr32(m->frame_buffers + FB_FRAME_NUM, (uint32_t)buffer_set);
    wr32(m->handle + BINK_LAST_FRAME_NUM, frame_num);
    if (verbose() && (frame_num <= 2 || frame_num % 60 == 0))
        fprintf(stderr, "[bink] DoFrame 0x%x frame %u/%u -> buffer %d\n", m->handle, frame_num, m->frames, buffer_set);
    RET(0);
}
void I__BinkNextFrame(CPU *c) {
    Movie *m = find(ARG(0));
    if (!m)
        return;
    // FrameNum > Frames only transiently
    uint32_t frame_num = rd32(m->handle + BINK_FRAME_NUM);
    if (frame_num < m->frames)
        wr32(m->handle + BINK_FRAME_NUM, frame_num + 1);
    else
        wr32(m->handle + BINK_FRAME_NUM, frame_num + 1);
}
void I__BinkGoto(CPU *c) {   // (bink, frame, flags): only restart is supported
    Movie *m = find(ARG(0));
    if (!m)
        return;
    uint32_t frame = ARG(1) ? ARG(1) : 1;
    if (verbose())
        fprintf(stderr, "[bink] BinkGoto(0x%x, %u)\n", m->handle, frame);
#ifdef HAVE_FFMPEG
    if (m->decoder_ok && frame <= 1) {
        dec_close(m);
        dec_open(m);
    }
#endif
    wr32(m->handle + BINK_FRAME_NUM, frame);
    m->start = now_s();
    m->start_frame = frame;
}
void I__BinkPause(CPU *c) {
    Movie *m = find(ARG(0));
    if (!m) {
        RET(0);
        return;
    }
    int pause = ARG(1) != 0;
    if (m->paused && !pause) {
        m->start = now_s();
        m->start_frame = rd32(m->handle + BINK_FRAME_NUM);
    }
    m->paused = pause;
#ifdef HAVE_FFMPEG
    if (m->audio_queue && m->audio_started) {
        if (pause)
            host_audio_queue_pause(m->audio_queue);
        else
            host_audio_queue_start(m->audio_queue);
    }
#endif
    RET(pause);
}
void I__BinkShouldSkip(CPU *c) {
    RET(0);
}
// (bink, BINKFRAMEBUFFERS*): sizes and which planes to allocate
void I__BinkGetFrameBuffersInfo(CPU *c) {
    Movie *m = find(ARG(0));
    uint32_t frame_buffers = ARG(1);
    if (!m || !frame_buffers) {
        RET(0);
        return;
    }
    uint32_t width = (m->width + 15) & ~15u;
    uint32_t height = (m->height + 15) & ~15u;
    wr32(frame_buffers + FB_TOTAL_FRAMES, 2);
    wr32(frame_buffers + FB_YA_WIDTH, width);
    wr32(frame_buffers + FB_YA_HEIGHT, height);
    wr32(frame_buffers + FB_CRCB_WIDTH, width / 2);
    wr32(frame_buffers + FB_CRCB_HEIGHT, height / 2);
    wr32(frame_buffers + FB_FRAME_NUM, 1);
    for (int i = 0; i < 2; i++)
        for (int plane = 0; plane < 4; plane++)
            wr32(frame_buffers + FB_SETS + FB_SET_SIZE * i + PLANE_SIZE * plane + PLANE_ALLOCATE,
                 plane < 3 || m->alpha ? 1 : 0);
    RET(0);
}
void I__BinkRegisterFrameBuffers(CPU *c) {
    Movie *m = find(ARG(0));
    if (!m) {
        RET(0);
        return;
    }
    m->frame_buffers = ARG(1);
    if (verbose()) {
        fprintf(stderr, "[bink] RegisterFrameBuffers(0x%x, 0x%x): total %u, YA %ux%u, cRcB %ux%u, cur %u\n", m->handle,
                m->frame_buffers, rd32(m->frame_buffers + FB_TOTAL_FRAMES), rd32(m->frame_buffers + FB_YA_WIDTH),
                rd32(m->frame_buffers + FB_YA_HEIGHT), rd32(m->frame_buffers + FB_CRCB_WIDTH),
                rd32(m->frame_buffers + FB_CRCB_HEIGHT), rd32(m->frame_buffers + FB_FRAME_NUM));
        for (int i = 0; i < 2; i++)
            for (int plane = 0; plane < 4; plane++) {
                uint32_t plane_desc = m->frame_buffers + FB_SETS + FB_SET_SIZE * i + PLANE_SIZE * plane;
                fprintf(stderr, "[bink]   set %d plane %d: alloc %u buf 0x%x pitch %u\n", i, plane,
                        rd32(plane_desc + PLANE_ALLOCATE), rd32(plane_desc + PLANE_BUFFER),
                        rd32(plane_desc + PLANE_PITCH));
            }
    }
    RET(1);
}
// (bink, flags): number of dirty rectangles; the whole frame counts as one
void I__BinkGetRects(CPU *c) {
    RET(find(ARG(0)) ? 1 : 0);
}
void I__BinkGetKeyFrame(CPU *c) {
    RET(1);
}
void I__BinkGetRealtime(CPU *c) {
    if (ARG(1))
        memset(G2H(ARG(1)), 0, 32);
}
void I__BinkSetMemory(CPU *c) {
    RET(0);
}
void I__BinkSetVolume(CPU *c) {   // (bink, track id, volume): 32768 = full
#ifdef HAVE_FFMPEG
    Movie *m = find(ARG(0));
    if (m) {
        float volume = (float)(int32_t)ARG(2) / 32768.0f;
        if (volume < 0)
            volume = 0;
        if (volume > 2)
            volume = 2;
        m->volume = volume;
        m->volume_set = 1;
        if (verbose())
            fprintf(stderr, "[bink] BinkSetVolume(track %u) -> %.2f\n", ARG(1), volume);
    }
#endif
    RET(0);
}
void I__BinkSetSoundTrack(CPU *c) {   // (count, track ids): chosen before BinkOpen
#ifdef HAVE_FFMPEG
    if (ARG(0) && ARG(1)) {
        bink_track0 = rd32(ARG(1));
        bink_track_set = 1;
    } else
        bink_track_set = 0;
#else
    (void)c;
#endif
}
void I__BinkSetSpeakerVolumes(CPU *c) {
    (void)c;
}
void I__BinkSetIOSize(CPU *c) {
    (void)c;
}
void I__BinkSetFileOffset(CPU *c) {
    (void)c;
}

// Hitch logging: host time spent opening/decoding movies, read and reset by the host every present
#include "host/time.h"
volatile uint64_t rt_hitch_bink_ticks;
void I__BinkOpen(CPU *c) {
    uint64_t start = host_uptime_ticks();
    BinkOpen_impl(c);
    rt_hitch_bink_ticks += host_uptime_ticks() - start;
}
void I__BinkDoFrame(CPU *c) {
    uint64_t start = host_uptime_ticks();
    BinkDoFrame_impl(c);
    rt_hitch_bink_ticks += host_uptime_ticks() - start;
}
