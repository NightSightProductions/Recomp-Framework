// XAudio2 2.9 (xaudio2_9.dll) for 32-bit guests, on CoreAudio.
//
// An audio thread runs 10 ms processing passes at 48 kHz, paced by what the host's audio stream consumes. Each
// pass: OnProcessingPassStart (engine callbacks), OnVoiceProcessingPassStart(bytes still needed) for every running
// source voice, then source voices consume their queued buffers (play region, loops, frequency ratio, linear
// resampling), apply volume / channel volumes / output matrix and add into their outputs; submix voices run in
// processing-stage order into theirs; the mastering voice's mix goes to the device (downmixed to stereo). Buffer
// and stream events are collected under the engine lock and delivered after it is released, on the audio thread's
// own guest CPU, as XAudio2 calls them on its thread.
// Formats: PCM 8/16/24/32-bit, IEEE float (WAVEFORMATEX / EXTENSIBLE); others (ADPCM, xWMA) play silence and log.
// Effects: effect objects (CreateAudioReverb & co.) are accepted and pass audio through.
// Every structure is #pragma pack(1) in xaudio2.h; with 32-bit pointers that is also the natural layout.
#include "com32.h"
#include <time.h>
#include <unistd.h>
#include "host/time.h"
#include "host/audio.h"

#define S_OK 0
#define E_INVALIDARG 0x80070057u
#define E_NOINTERFACE 0x80004002u
#define XAUDIO2_E_INVALID_CALL 0x88960001u
#define XAUDIO2_END_OF_STREAM 0x40
#define XAUDIO2_LOOP_INFINITE 255
#define XAUDIO2_VOICE_NOSAMPLESPLAYED 0x100
#define RATE 48000
#define PASS 480   // frames per 10 ms pass
#define MAXQ 64
#define MAXSEND 8
#define MAXCH 8
// WAVEFORMATEX / WAVEFORMATEXTENSIBLE / ADPCMWAVEFORMAT
#define WAVEFORMAT_TAG 0
#define WAVEFORMAT_CHANNELS 2
#define WAVEFORMAT_RATE 4
#define WAVEFORMAT_BLOCK_ALIGN 12
#define WAVEFORMAT_BITS 14
#define WAVEFORMAT_EXTRA_SIZE 16
#define WAVEFORMAT_SUBFORMAT 24   // a GUID whose first 32 bits are the format tag
#define WAVEFORMATEXTENSIBLE_EXTRA 22
#define ADPCM_SAMPLES_PER_BLOCK 18
#define ADPCM_NUM_COEF 20
#define ADPCM_COEF 22   // { iCoef1, iCoef2 } pairs
#define ADPCM_MAX_COEF 32
#define WAVE_FORMAT_PCM 1
#define WAVE_FORMAT_ADPCM 2
#define WAVE_FORMAT_IEEE_FLOAT 3
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE

typedef struct {
    uint32_t flags;
    uint32_t bytes;
    uint32_t data;
    uint32_t play_begin;
    uint32_t play_len;
    uint32_t loop_begin;
    uint32_t loop_len;
    uint32_t loop_count;
    uint32_t context;
    uint64_t frames;
    int16_t *pcm;
} Buf;
enum { V_SOURCE, V_SUBMIX, V_MASTER };
typedef struct Voice {
    ComObj base;
    int kind;
    int dead;
    uint32_t flags;
    uint32_t channels;
    uint32_t rate;
    uint32_t stage;
    // source format
    uint32_t tag;
    uint32_t bits;
    uint32_t block_align;
    uint32_t is_float;
    // MS ADPCM
    uint32_t adpcm_samples_per_block;
    int16_t adpcm_coef[2][32];
    int adpcm_coef_count;
    float volume;
    float ratio;
    float max_ratio;
    float channel_volumes[MAXCH];
    uint32_t callback;   // IXAudio2VoiceCallback* (guest)
    int started;
    Buf queue[MAXQ];
    int queued_count;
    int current_started;   // queue[0] has begun playing (OnBufferStart was sent)
    double position;   // in source frames, within queue[0]
    uint32_t loops_left;
    uint64_t played;
    struct Voice *sends[MAXSEND];
    int send_count;
    int to_master;
    float matrix[MAXSEND][MAXCH * MAXCH];
    int matrix_set[MAXSEND];
    float bus[PASS * MAXCH];   // submix/master input for this pass
    int warned;
} Voice;
typedef struct {
    ComObj base;
} Engine;

static pthread_mutex_t voices_mutex = PTHREAD_MUTEX_INITIALIZER;
static Voice *voices[512];
static int voice_count;
static Voice *master;
static uint32_t engine_callbacks[16];
static int engine_callback_count;
static int engine_running = 1;
static int audio_started;

// ---------------- format and buffers ----------------
static double sample_at(const Voice *voice, const Buf *buffer, uint64_t frame, uint32_t ch) {
    if (buffer->pcm)
        return buffer->pcm[frame * voice->channels + ch] / 32768.0;
    const uint8_t *bytes = (const uint8_t *)G2H(buffer->data) + frame * voice->block_align + ch * (voice->bits / 8);
    if (voice->is_float) {
        float value;
        memcpy(&value, bytes, 4);
        return value;
    }
    switch (voice->bits) {
    case 8:
        return ((int)bytes[0] - 128) / 128.0;
    case 16: {
        int16_t sample;
        memcpy(&sample, bytes, 2);
        return sample / 32768.0;
    }
    case 24: {
        int32_t sample = (int32_t)((uint32_t)bytes[0] << 8 | (uint32_t)bytes[1] << 16 | (uint32_t)bytes[2] << 24);
        return sample / 2147483648.0;
    }
    case 32: {
        int32_t sample;
        memcpy(&sample, bytes, 4);
        return sample / 2147483648.0;
    }
    }
    return 0;
}
static int pcm_ok(const Voice *voice) {
    return (voice->tag == WAVE_FORMAT_PCM || voice->tag == WAVE_FORMAT_ADPCM || voice->is_float) && voice->block_align;
}
static uint64_t play_end(const Buf *buffer) {
    return buffer->play_len ? (uint64_t)buffer->play_begin + buffer->play_len : buffer->frames;
}
static uint64_t loop_end(const Buf *buffer) {
    return buffer->loop_len ? (uint64_t)buffer->loop_begin + buffer->loop_len : play_end(buffer);
}

typedef struct {
    uint32_t callback;
    int kind;
    uint32_t arg;
} Event;   // kind: 2 StreamEnd, 3 BufferStart, 4 BufferEnd, 5 LoopEnd
static Event events[4096];
static int event_count;
static void queue_event(Voice *voice, int kind, uint32_t arg) {
    if (voice->callback && event_count < 4096)
        events[event_count++] = (Event){ voice->callback, kind, arg };
}

// render `n` output frames of a source voice into `out` (its own channel count), consuming buffers
static void render_source(Voice *voice, float *out, int frame_count) {
    memset(out, 0, sizeof(float) * (size_t)frame_count * voice->channels);
    if (!voice->started || !voice->queued_count)
        return;
    if (!pcm_ok(voice)) {
        if (!voice->warned++)
            rt_log("[xaudio2] format tag 0x%x (%u bits) not supported yet: silence", voice->tag, voice->bits);
        // still consume buffers in real time so streams progress
    }
    double step = (double)voice->rate * voice->ratio / RATE;
    for (int i = 0; i < frame_count && voice->queued_count; i++) {
        Buf *buffer = &voice->queue[0];
        if (!voice->current_started) {
            voice->current_started = 1;
            voice->position = buffer->play_begin;
            voice->loops_left = buffer->loop_count;
            queue_event(voice, 3, buffer->context);
        }
        uint64_t frame = (uint64_t)voice->position;
        if (pcm_ok(voice) && frame < buffer->frames) {
            double frac = voice->position - (double)frame;
            for (uint32_t ch = 0; ch < voice->channels; ch++) {
                double sample = sample_at(voice, buffer, frame, ch);
                double next_sample = frame + 1 < buffer->frames ? sample_at(voice, buffer, frame + 1, ch) : sample;
                out[i * (int)voice->channels + (int)ch] = (float)(sample + (next_sample - sample) * frac) *
                                                          voice->volume * voice->channel_volumes[ch < MAXCH ? ch : 0];
            }
        }
        voice->position += step;
        voice->played++;
        // loop / end of the play region
        if (buffer->loop_count && voice->loops_left && voice->position >= (double)loop_end(buffer)) {
            voice->position -= (double)(loop_end(buffer) - buffer->loop_begin);
            if (voice->loops_left != XAUDIO2_LOOP_INFINITE)
                voice->loops_left--;
            queue_event(voice, 5, buffer->context);
        } else if (voice->position >= (double)play_end(buffer)) {
            queue_event(voice, 4, buffer->context);
            if (buffer->flags & XAUDIO2_END_OF_STREAM)
                queue_event(voice, 2, 0);
            free(buffer->pcm);
            memmove(&voice->queue[0], &voice->queue[1], sizeof(Buf) * (size_t)(voice->queued_count - 1));
            voice->queued_count--;
            voice->current_started = 0;
        }
    }
}

// XAudio2's default matrices: identity for equal layouts, mono to the front pair, and standard downmixes
// (channel order FL FR C LFE BL BR SL SR; the LFE is dropped when downmixing)
static void default_matrix(uint32_t source_channels, uint32_t dest_channels, float *matrix) {
    memset(matrix, 0, sizeof(float) * MAXCH * MAXCH);
#define GAIN(out, in, gain) matrix[(out) * source_channels + (in)] = (gain)
    if (source_channels == dest_channels) {
        for (uint32_t i = 0; i < source_channels; i++)
            GAIN(i, i, 1.0f);
        return;
    }
    if (source_channels == 1) {
        GAIN(0, 0, 1.0f);
        if (dest_channels > 1)
            GAIN(1, 0, 1.0f);
        return;
    }
    if (dest_channels == 1) {
        for (uint32_t i = 0; i < source_channels; i++)
            if (i != 3 || source_channels < 4)
                GAIN(0, i, 1.0f / source_channels);
        return;
    }
    if (dest_channels == 2) {
        GAIN(0, 0, 1.0f);
        GAIN(1, 1, 1.0f);
        if (source_channels >= 3) {   // center
            GAIN(0, 2, 0.7071f);
            GAIN(1, 2, 0.7071f);
        }
        if (source_channels >= 6) {   // back / side pair
            GAIN(0, 4, 0.7071f);
            GAIN(1, 5, 0.7071f);
        }
        if (source_channels >= 8) {
            GAIN(0, 6, 0.7071f);
            GAIN(1, 7, 0.7071f);
        }
        if (source_channels == 4) {   // quad (FL FR BL BR): channel 2 is the back left, not the center set above
            GAIN(0, 2, 0.7071f);
            GAIN(1, 3, 0.7071f);
            GAIN(1, 2, 0);
        }
        return;
    }
    for (uint32_t i = 0; i < source_channels && i < dest_channels; i++)
        GAIN(i, i, 1.0f);
#undef GAIN
}
static void route(Voice *voice, const float *in, int frame_count) {
    int output_count = voice->send_count ? voice->send_count : 1;
    for (int k = 0; k < output_count; k++) {
        Voice *dest = voice->send_count ? voice->sends[k] : master;
        if (!dest || dest->dead)
            continue;
        float default_gains[MAXCH * MAXCH];
        const float *matrix = default_gains;
        if (voice->matrix_set[k])
            matrix = voice->matrix[k];
        else
            default_matrix(voice->channels, dest->channels, default_gains);
        uint32_t source_channels = voice->channels;
        uint32_t dest_channels = dest->channels;
        for (int i = 0; i < frame_count; i++)
            for (uint32_t out_channel = 0; out_channel < dest_channels; out_channel++) {
                float acc = 0;
                for (uint32_t in_channel = 0; in_channel < source_channels; in_channel++)
                    acc += in[i * (int)source_channels + (int)in_channel] *
                           matrix[out_channel * source_channels + in_channel];
                dest->bus[i * (int)dest_channels + (int)out_channel] += acc;
            }
    }
}

// ---------------- device output ----------------
#define RING (RATE / 2)   // 0.5 s of stereo frames
static float ring[RING * 2];
static _Atomic uint64_t ring_write, ring_read;
static HostAudioStream *stream;
static void out_cb(void *context, float *const *channels, uint32_t frame_count) {
    float *out = channels[0];
    uint64_t read_pos = ring_read;
    uint64_t write_pos = ring_write;
    for (uint32_t i = 0; i < frame_count; i++) {
        if (read_pos < write_pos) {
            out[2 * i] = ring[(read_pos % RING) * 2];
            out[2 * i + 1] = ring[(read_pos % RING) * 2 + 1];
            read_pos++;
        } else
            out[2 * i] = out[2 * i + 1] = 0;
    }
    ring_read = read_pos;
}
static int out_open(void) {
    stream = host_audio_stream_open(RATE, HOST_AUDIO_INTERLEAVED, out_cb, NULL);
    return stream && host_audio_stream_start(stream);
}

// ---------------- MS ADPCM ----------------
// Each block: per channel a predictor index, delta, sample1, sample2 (interleaved for stereo), then 4-bit codes,
// high nibble first. Output: sample2, sample1, then one sample per code.
static const int adpcm_adapt[16] = { 230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230 };
static int16_t *adpcm_decode(const Voice *voice, const uint8_t *src, uint32_t bytes, uint64_t *frames_out) {
    uint32_t channels = voice->channels;
    uint32_t align = voice->block_align;
    uint32_t samples_per_block = voice->adpcm_samples_per_block;
    uint32_t block_count = bytes / align;
    int16_t *out = malloc((size_t)block_count * samples_per_block * channels * 2 + 16);
    uint64_t frame_count = 0;
    for (uint32_t block = 0; block < block_count; block++) {
        const uint8_t *in = src + (size_t)block * align;
        int predictor[2] = { 0, 0 };
        int delta[2];
        int sample1[2];
        int sample2[2];
        for (uint32_t channel = 0; channel < channels; channel++)
            predictor[channel] = in[channel] < voice->adpcm_coef_count ? in[channel] : 0;
        in += channels;
        for (uint32_t channel = 0; channel < channels; channel++) {
            delta[channel] = (int16_t)(in[0] | in[1] << 8);
            in += 2;
        }
        for (uint32_t channel = 0; channel < channels; channel++) {
            sample1[channel] = (int16_t)(in[0] | in[1] << 8);
            in += 2;
        }
        for (uint32_t channel = 0; channel < channels; channel++) {
            sample2[channel] = (int16_t)(in[0] | in[1] << 8);
            in += 2;
        }
        int16_t *block_out = out + frame_count * channels;
        for (uint32_t channel = 0; channel < channels; channel++)
            block_out[channel] = (int16_t)sample2[channel];
        for (uint32_t channel = 0; channel < channels; channel++)
            block_out[channels + channel] = (int16_t)sample1[channel];
        uint32_t sample_index = 2 * channels;
        uint32_t total = samples_per_block * channels;
        const uint8_t *end = src + (size_t)(block + 1) * align;
        for (; sample_index < total && in < end; in++) {
            for (int half = 0; half < 2 && sample_index < total; half++, sample_index++) {
                uint32_t channel = sample_index % channels;
                int nibble = half == 0 ? *in >> 4 : *in & 15;
                int signed_nibble = nibble >= 8 ? nibble - 16 : nibble;
                int predicted = (sample1[channel] * voice->adpcm_coef[0][predictor[channel]] +
                                 sample2[channel] * voice->adpcm_coef[1][predictor[channel]]) /
                                    256 +
                                signed_nibble * delta[channel];
                if (predicted > 32767)
                    predicted = 32767;
                else if (predicted < -32768)
                    predicted = -32768;
                sample2[channel] = sample1[channel];
                sample1[channel] = predicted;
                block_out[sample_index] = (int16_t)predicted;
                delta[channel] = adpcm_adapt[nibble] * delta[channel] / 256;
                if (delta[channel] < 16)
                    delta[channel] = 16;
            }
        }
        frame_count += samples_per_block;
    }
    *frames_out = frame_count;
    return out;
}

// ---------------- the audio thread ----------------
RtThread *rt_thread_new(uint32_t stack_size);
void rt_thread_attach(RtThread *t);
static void call_method(CPU *c, uint32_t obj, int slot, int nargs, uint32_t arg1, uint32_t arg2) {
    uint32_t args[3] = { obj, arg1, arg2 };
    guest_call(c, rd32(rd32(obj) + 4u * (uint32_t)slot), nargs + 1, args);
}
static uint32_t bytes_needed(Voice *voice) {   // what one pass will consume beyond the queued data
    if (!voice->started || !pcm_ok(voice))
        return 0;
    double need = PASS * (double)voice->rate * voice->ratio / RATE + 2;
    for (int i = 0; i < voice->queued_count && need > 0; i++)
        need -= (double)(play_end(&voice->queue[i]) -
                         (i == 0 && voice->current_started ? (uint64_t)voice->position : voice->queue[i].play_begin));
    if (need <= 0)
        return 0;
    if (voice->tag == WAVE_FORMAT_ADPCM && voice->adpcm_samples_per_block)
        return (uint32_t)((need + voice->adpcm_samples_per_block - 1) / voice->adpcm_samples_per_block) *
               voice->block_align;   // whole ADPCM blocks
    return (uint32_t)need * voice->block_align;
}
static void *audio_main(void *arg) {
    (void)arg;
    RtThread *thread = rt_thread_new(0x100000);
    rt_thread_attach(thread);
    CPU *c = thread->cpu;
    int have_out = out_open();
    if (!have_out)
        rt_log("[xaudio2] no CoreAudio output: mixing silently");
    static float source_out[PASS * MAXCH];
    uint64_t start_ns = host_uptime_ns();
    uint64_t passes = 0;
    for (;;) {
        // pace: keep ~3 passes queued for the device (or real time when there is no device)
        if (have_out) {
            while (ring_write - ring_read > 6 * PASS)
                usleep(2000);
        } else {
            uint64_t due = start_ns + passes * 10000000ull;
            uint64_t now = host_uptime_ns();
            if (due > now)
                usleep((useconds_t)((due - now) / 1000));
        }
        passes++;
        if (!engine_running) {
            if (have_out) {
                for (int i = 0; i < PASS; i++, ring_write++)
                    ring[(ring_write % RING) * 2] = ring[(ring_write % RING) * 2 + 1] = 0;
            }
            continue;
        }
        // pass start: engine callbacks, then each source voice's OnVoiceProcessingPassStart(bytes required)
        pthread_mutex_lock(&voices_mutex);
        uint32_t engine_callbacks_copy[16];
        int engine_callbacks_copy_count = engine_callback_count;
        memcpy(engine_callbacks_copy, engine_callbacks, sizeof engine_callbacks_copy);
        uint32_t pass_callbacks[512];
        uint32_t pass_bytes_needed[512];
        int pass_callback_count = 0;
        for (int i = 0; i < voice_count; i++) {
            Voice *voice = voices[i];
            if (voice->kind == V_SOURCE && !voice->dead && voice->callback && voice->started) {
                pass_callbacks[pass_callback_count] = voice->callback;
                pass_bytes_needed[pass_callback_count++] = bytes_needed(voice);
            }
        }
        pthread_mutex_unlock(&voices_mutex);
        for (int i = 0; i < engine_callbacks_copy_count; i++)
            call_method(c, engine_callbacks_copy[i], 0, 0, 0, 0);   // OnProcessingPassStart
        for (int i = 0; i < pass_callback_count; i++)
            call_method(c, pass_callbacks[i], 0, 1, pass_bytes_needed[i], 0);   // OnVoiceProcessingPassStart
        // mix
        pthread_mutex_lock(&voices_mutex);
        event_count = 0;
        for (int i = 0; i < voice_count; i++)
            if (voices[i]->kind != V_SOURCE)
                memset(voices[i]->bus, 0, sizeof voices[i]->bus);
        for (int i = 0; i < voice_count; i++) {
            Voice *voice = voices[i];
            if (voice->kind != V_SOURCE || voice->dead)
                continue;
            render_source(voice, source_out, PASS);
            if (voice->started)
                route(voice, source_out, PASS);
        }
        // submixes by processing stage
        for (uint32_t stage = 0; stage < 64; stage++)
            for (int i = 0; i < voice_count; i++) {
                Voice *voice = voices[i];
                if (voice->kind != V_SUBMIX || voice->dead || voice->stage != stage)
                    continue;
                for (int k = 0; k < PASS * (int)voice->channels; k++)
                    voice->bus[k] *= voice->volume;
                route(voice, voice->bus, PASS);
            }
        // master -> device
        if (master && have_out) {
            uint32_t master_channels = master->channels;
            for (int i = 0; i < PASS; i++, ring_write++) {
                float left = master->bus[i * (int)master_channels] * master->volume;
                float right = master_channels > 1 ? master->bus[i * (int)master_channels + 1] * master->volume : left;
                if (master_channels > 2) {
                    float center = master_channels > 2 ? master->bus[i * (int)master_channels + 2] : 0;
                    left += 0.707f * center;
                    right += 0.707f * center;
                }
                ring[(ring_write % RING) * 2] = left > 1 ? 1 : left < -1 ? -1 : left;
                ring[(ring_write % RING) * 2 + 1] = right > 1 ? 1 : right < -1 ? -1 : right;
            }
        }
        Event pass_events[4096];
        int pass_event_count = event_count;
        memcpy(pass_events, events, sizeof(Event) * (size_t)event_count);
        pthread_mutex_unlock(&voices_mutex);
        // events, then pass end
        for (int i = 0; i < pass_event_count; i++) {
            switch (pass_events[i].kind) {
            case 2:   // OnStreamEnd
                call_method(c, pass_events[i].callback, 2, 0, 0, 0);
                break;
            case 3:   // OnBufferStart(context)
                call_method(c, pass_events[i].callback, 3, 1, pass_events[i].arg, 0);
                break;
            case 4:   // OnBufferEnd(context)
                call_method(c, pass_events[i].callback, 4, 1, pass_events[i].arg, 0);
                break;
            case 5:   // OnLoopEnd(context)
                call_method(c, pass_events[i].callback, 5, 1, pass_events[i].arg, 0);
                break;
            }
        }
        for (int i = 0; i < pass_callback_count; i++)
            call_method(c, pass_callbacks[i], 1, 0, 0, 0);   // OnVoiceProcessingPassEnd
        for (int i = 0; i < engine_callbacks_copy_count; i++)
            call_method(c, engine_callbacks_copy[i], 1, 0, 0, 0);   // OnProcessingPassEnd
    }
    return NULL;
}
static void start_audio(void) {
    if (audio_started++)
        return;
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 16u << 20);
    pthread_create(&thread, &attributes, audio_main, NULL);
}

// ---------------- voices ----------------
#define V ((Voice *)self)
// XAUDIO2_VOICE_SENDS { SendCount +0, pSends +4 }; XAUDIO2_SEND_DESCRIPTOR { Flags +0, pOutputVoice +4 } (8 bytes)
#define SENDS_COUNT 0
#define SENDS_DESCRIPTORS 4
#define SEND_DESCRIPTOR_SIZE 8
#define SEND_OUTPUT_VOICE 4
static void parse_sends(Voice *voice, uint32_t sends) {
    voice->send_count = 0;
    memset(voice->matrix_set, 0, sizeof voice->matrix_set);
    if (!sends)
        return;
    uint32_t count = rd32(sends + SENDS_COUNT);
    uint32_t descriptors = rd32(sends + SENDS_DESCRIPTORS);
    for (uint32_t i = 0; i < count && i < MAXSEND; i++) {
        Voice *dst = (Voice *)com_host(rd32(descriptors + SEND_DESCRIPTOR_SIZE * i + SEND_OUTPUT_VOICE));
        if (dst)
            voice->sends[voice->send_count++] = dst;
    }
}
static int send_index(Voice *voice, uint32_t dest) {
    if (!voice->send_count)
        return (!dest || com_host(dest) == &master->base) ? 0 : -1;
    for (int i = 0; i < voice->send_count; i++)
        if (&voice->sends[i]->base == com_host(dest))
            return i;
    return !dest ? 0 : -1;
}
// XAUDIO2_VOICE_DETAILS (2.9): CreationFlags, ActiveFlags, InputChannels, InputSampleRate
#define DETAILS_CREATION_FLAGS 0
#define DETAILS_ACTIVE_FLAGS 4
#define DETAILS_INPUT_CHANNELS 8
#define DETAILS_INPUT_RATE 12
static uint32_t v_GetVoiceDetails(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1)) {
        wr32(M(1) + DETAILS_CREATION_FLAGS, V->flags);
        wr32(M(1) + DETAILS_ACTIVE_FLAGS, V->flags);
        wr32(M(1) + DETAILS_INPUT_CHANNELS, V->channels);
        wr32(M(1) + DETAILS_INPUT_RATE, V->rate);
    }
    return S_OK;
}
static uint32_t v_SetOutputVoices(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    parse_sends(V, M(1));
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t v_ok(CPU *c, ComObj *self, const ComMethod *m) {
    return S_OK;
}
static uint32_t v_GetEffectState(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(2))
        wr32(M(2), 1);
    return S_OK;
}
// XAUDIO2_FILTER_PARAMETERS {type, freq, 1/Q}
static uint32_t v_GetFilterParameters(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1)) {
        wr32(M(1), 0);
        wrf(M(1) + 4, 1.0f);
        wrf(M(1) + 8, 1.0f);
    }
    return S_OK;
}
static uint32_t v_GetOutputFilterParameters(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(2)) {
        wr32(M(2), 0);
        wrf(M(2) + 4, 1.0f);
        wrf(M(2) + 8, 1.0f);
    }
    return S_OK;
}
static uint32_t v_SetVolume(CPU *c, ComObj *self, const ComMethod *m) {
    V->volume = MF(1);
    return S_OK;
}
static uint32_t v_GetVolume(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wrf(M(1), V->volume);
    return S_OK;
}
static uint32_t v_SetChannelVolumes(CPU *c, ComObj *self, const ComMethod *m) {
    for (uint32_t i = 0; i < M(1) && i < MAXCH; i++)
        V->channel_volumes[i] = rdf(M(2) + 4 * i);
    return S_OK;
}
static uint32_t v_GetChannelVolumes(CPU *c, ComObj *self, const ComMethod *m) {
    for (uint32_t i = 0; i < M(1) && i < MAXCH; i++)
        wrf(M(2) + 4 * i, V->channel_volumes[i]);
    return S_OK;
}
// SetOutputMatrix(dest, SourceChannels, DestinationChannels, const float *matrix, OperationSet)
static uint32_t v_SetOutputMatrix(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t source_channels = M(2);
    uint32_t dest_channels = M(3);
    if (source_channels > MAXCH || dest_channels > MAXCH || !M(4))
        return E_INVALIDARG;
    pthread_mutex_lock(&voices_mutex);
    int send = send_index(V, M(1));
    if (send >= 0) {
        for (uint32_t i = 0; i < source_channels * dest_channels; i++)
            V->matrix[send][i] = rdf(M(4) + 4 * i);
        V->matrix_set[send] = 1;
    }
    pthread_mutex_unlock(&voices_mutex);
    return send >= 0 ? S_OK : E_INVALIDARG;
}
static uint32_t v_GetOutputMatrix(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t source_channels = M(2);
    uint32_t dest_channels = M(3);
    int send = send_index(V, M(1));
    float default_gains[MAXCH * MAXCH];
    const float *matrix = default_gains;
    if (send >= 0 && V->matrix_set[send])
        matrix = V->matrix[send];
    else
        default_matrix(source_channels, dest_channels, default_gains);
    for (uint32_t i = 0; i < source_channels * dest_channels && i < MAXCH * MAXCH; i++)
        wrf(M(4) + 4 * i, matrix[i]);
    return S_OK;
}
static uint32_t v_DestroyVoice(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    voice->dead = 1;
    for (int i = 0; i < voice_count; i++)
        if (voices[i] == voice) {
            voices[i] = voices[--voice_count];
            break;
        }
    for (int i = 0; i < voice_count; i++)
        for (int k = 0; k < voices[i]->send_count; k++)
            if (voices[i]->sends[k] == voice)
                voices[i]->sends[k] = master;
    if (master == voice)
        master = NULL;
    pthread_mutex_unlock(&voices_mutex);
    com_unwrap_free(&voice->base);
    free(voice);
    return S_OK;
}
// source voices
static uint32_t s_Start(CPU *c, ComObj *self, const ComMethod *m) {
    V->started = 1;
    return S_OK;
}
static uint32_t s_Stop(CPU *c, ComObj *self, const ComMethod *m) {
    V->started = 0;
    return S_OK;
}
// XAUDIO2_BUFFER (32-bit)
#define BUFFER_FLAGS 0
#define BUFFER_AUDIO_BYTES 4
#define BUFFER_AUDIO_DATA 8
#define BUFFER_PLAY_BEGIN 12
#define BUFFER_PLAY_LENGTH 16
#define BUFFER_LOOP_BEGIN 20
#define BUFFER_LOOP_LENGTH 24
#define BUFFER_LOOP_COUNT 28
#define BUFFER_CONTEXT 32
// SubmitSourceBuffer(const XAUDIO2_BUFFER *, const XAUDIO2_BUFFER_WMA *)
static uint32_t s_SubmitSourceBuffer(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t buffer_addr = M(1);
    if (!buffer_addr)
        return E_INVALIDARG;
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    if (voice->queued_count >= MAXQ) {
        pthread_mutex_unlock(&voices_mutex);
        return XAUDIO2_E_INVALID_CALL;
    }
    Buf *buffer = &voice->queue[voice->queued_count++];
    buffer->flags = rd32(buffer_addr + BUFFER_FLAGS);
    buffer->bytes = rd32(buffer_addr + BUFFER_AUDIO_BYTES);
    buffer->data = rd32(buffer_addr + BUFFER_AUDIO_DATA);
    buffer->play_begin = rd32(buffer_addr + BUFFER_PLAY_BEGIN);
    buffer->play_len = rd32(buffer_addr + BUFFER_PLAY_LENGTH);
    buffer->loop_begin = rd32(buffer_addr + BUFFER_LOOP_BEGIN);
    buffer->loop_len = rd32(buffer_addr + BUFFER_LOOP_LENGTH);
    buffer->loop_count = rd32(buffer_addr + BUFFER_LOOP_COUNT);
    buffer->context = rd32(buffer_addr + BUFFER_CONTEXT);
    buffer->frames = voice->block_align ? buffer->bytes / voice->block_align : 0;
    buffer->pcm = NULL;
    {   // RT_AUDIO_DUMP=file: append every PCM buffer submitted to multichannel voices (debugging)
        static FILE *dump;
        static int tried;
        if (!tried) {
            tried = 1;
            const char *path = getenv("RT_AUDIO_DUMP");
            if (path)
                dump = fopen(path, "wb");
        }
        if (dump && voice->tag == WAVE_FORMAT_PCM && voice->channels >= 6)
            fwrite(G2H(buffer->data), 1, buffer->bytes, dump);
    }
    {
        static int traced;
        // RT_AUDIO_TRACE=1: log the first 12 buffers the game submits to its voices
        if (getenv("RT_AUDIO_TRACE") && traced++ < 12)
            rt_log("[xaudio2] submit #%d: flags 0x%x bytes %u data 0x%x play %u+%u loop %u+%u x%u ctx 0x%x (queued %d)",
                   traced, buffer->flags, buffer->bytes, buffer->data, buffer->play_begin, buffer->play_len,
                   buffer->loop_begin, buffer->loop_len, buffer->loop_count, buffer->context, voice->queued_count);
    }
    if (voice->tag == WAVE_FORMAT_ADPCM && voice->adpcm_samples_per_block)
        buffer->pcm = adpcm_decode(voice, G2H(buffer->data), buffer->bytes, &buffer->frames);
    if (!pcm_ok(voice))
        buffer->frames =
            (uint64_t)buffer->bytes * 8 / (voice->bits ? voice->bits : 4) / (voice->channels ? voice->channels : 1);
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t s_FlushSourceBuffers(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    int keep =
        voice->current_started ? 1 : 0;   // the playing buffer finishes; the queued ones end now (OnBufferEnd each)
    for (int i = keep; i < voice->queued_count; i++) {
        queue_event(voice, 4, voice->queue[i].context);
        free(voice->queue[i].pcm);
    }
    voice->queued_count = keep;
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t s_ExitLoop(CPU *c, ComObj *self, const ComMethod *m) {
    V->loops_left = 0;
    return S_OK;
}
// GetState(XAUDIO2_VOICE_STATE *, Flags): {pCurrentBufferContext, BuffersQueued, SamplesPlayed (u64)}
#define STATE_CURRENT_CONTEXT 0
#define STATE_BUFFERS_QUEUED 4
#define STATE_SAMPLES_PLAYED 8
static uint32_t s_GetState(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return S_OK;
    pthread_mutex_lock(&voices_mutex);
    Voice *voice = V;
    wr32(M(1) + STATE_CURRENT_CONTEXT, voice->queued_count ? voice->queue[0].context : 0);
    wr32(M(1) + STATE_BUFFERS_QUEUED, (uint32_t)voice->queued_count);
    wr64(M(1) + STATE_SAMPLES_PLAYED, (M(2) & XAUDIO2_VOICE_NOSAMPLESPLAYED) ? 0 : voice->played);
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t s_SetFrequencyRatio(CPU *c, ComObj *self, const ComMethod *m) {
    float ratio = MF(1);
    if (ratio < 1.0f / 1024)
        ratio = 1.0f / 1024;
    if (ratio > V->max_ratio)
        ratio = V->max_ratio;
    V->ratio = ratio;
    return S_OK;
}
static uint32_t s_GetFrequencyRatio(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wrf(M(1), V->ratio);
    return S_OK;
}
static uint32_t s_SetSourceSampleRate(CPU *c, ComObj *self, const ComMethod *m) {
    V->rate = M(1);
    return S_OK;
}
static uint32_t mv_GetChannelMask(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wr32(M(1), V->channels >= 6 ? 0x3F : V->channels == 1 ? 4 : 3);
    return S_OK;
}

#define VOICE_METHODS                                                                                                  \
    { "GetVoiceDetails", 2, v_GetVoiceDetails, 0, 0, 0 }, { "SetOutputVoices", 2, v_SetOutputVoices, 0, 0, 0 },        \
        { "SetEffectChain", 2, v_ok, 0, 0, 0 }, { "EnableEffect", 3, v_ok, 0, 0, 0 },                                  \
        { "DisableEffect", 3, v_ok, 0, 0, 0 }, { "GetEffectState", 3, v_GetEffectState, 0, 0, 0 },                     \
        { "SetEffectParameters", 5, v_ok, 0, 0, 0 }, { "GetEffectParameters", 4, v_ok, 0, 0, 0 },                      \
        { "SetFilterParameters", 3, v_ok, 0, 0, 0 }, { "GetFilterParameters", 2, v_GetFilterParameters, 0, 0, 0 },     \
        { "SetOutputFilterParameters", 4, v_ok, 0, 0, 0 },                                                             \
        { "GetOutputFilterParameters", 3, v_GetOutputFilterParameters, 0, 0, 0 },                                      \
        { "SetVolume", 3, v_SetVolume, 0, 0, 0 }, { "GetVolume", 2, v_GetVolume, 0, 0, 0 },                            \
        { "SetChannelVolumes", 4, v_SetChannelVolumes, 0, 0, 0 },                                                      \
        { "GetChannelVolumes", 3, v_GetChannelVolumes, 0, 0, 0 },                                                      \
        { "SetOutputMatrix", 6, v_SetOutputMatrix, 0, 0, 0 }, { "GetOutputMatrix", 5, v_GetOutputMatrix, 0, 0, 0 },    \
        { "DestroyVoice", 1, v_DestroyVoice, 0, 0, 0 }
static const ComMethod source_m[] = { VOICE_METHODS,
                                      { "Start", 3, s_Start, 0, 0, 0 },
                                      { "Stop", 3, s_Stop, 0, 0, 0 },
                                      { "SubmitSourceBuffer", 3, s_SubmitSourceBuffer, 0, 0, 0 },
                                      { "FlushSourceBuffers", 1, s_FlushSourceBuffers, 0, 0, 0 },
                                      { "Discontinuity", 1, v_ok, 0, 0, 0 },
                                      { "ExitLoop", 2, s_ExitLoop, 0, 0, 0 },
                                      { "GetState", 3, s_GetState, 0, 0, 0 },
                                      { "SetFrequencyRatio", 3, s_SetFrequencyRatio, 0, 0, 0 },
                                      { "GetFrequencyRatio", 2, s_GetFrequencyRatio, 0, 0, 0 },
                                      { "SetSourceSampleRate", 2, s_SetSourceSampleRate, 0, 0, 0 } };
static const ComMethod submix_m[] = { VOICE_METHODS };
static const ComMethod master_m[] = { VOICE_METHODS, { "GetChannelMask", 2, mv_GetChannelMask, 0, 0, 0 } };
static ComClass source_cls = { "IXAudio2SourceVoice", sizeof source_m / sizeof *source_m, source_m, 0, NULL };
static ComClass submix_cls = { "IXAudio2SubmixVoice", sizeof submix_m / sizeof *submix_m, submix_m, 0, NULL };
static ComClass master_cls = { "IXAudio2MasteringVoice", sizeof master_m / sizeof *master_m, master_m, 0, NULL };

static Voice *new_voice(int kind, uint32_t channels, uint32_t rate, uint32_t flags, const ComClass *cls, uint32_t out) {
    Voice *voice = calloc(1, sizeof *voice);
    voice->kind = kind;
    voice->channels = channels ? channels : 2;
    voice->rate = rate ? rate : RATE;
    voice->flags = flags;
    if (voice->channels > MAXCH)
        voice->channels = MAXCH;
    voice->volume = 1;
    voice->ratio = 1;
    voice->max_ratio = 2;
    for (int i = 0; i < MAXCH; i++)
        voice->channel_volumes[i] = 1;
    wr32(out, com_wrap(&voice->base, cls));
    pthread_mutex_lock(&voices_mutex);
    if (voice_count < 512)
        voices[voice_count++] = voice;
    pthread_mutex_unlock(&voices_mutex);
    return voice;
}

// ---------------- IXAudio2 ----------------
static uint32_t e_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    com_addref(self);
    if (M(2))
        wr32(M(2), self->guest);
    return S_OK;
}
static uint32_t e_RegisterForCallbacks(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    if (engine_callback_count < 16 && M(1))
        engine_callbacks[engine_callback_count++] = M(1);
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
static uint32_t e_UnregisterForCallbacks(CPU *c, ComObj *self, const ComMethod *m) {
    pthread_mutex_lock(&voices_mutex);
    for (int i = 0; i < engine_callback_count; i++)
        if (engine_callbacks[i] == M(1)) {
            engine_callbacks[i] = engine_callbacks[--engine_callback_count];
            break;
        }
    pthread_mutex_unlock(&voices_mutex);
    return S_OK;
}
// CreateSourceVoice(IXAudio2SourceVoice **, const WAVEFORMATEX *, Flags, float MaxFrequencyRatio,
// callback, sends, effects)
static uint32_t e_CreateSourceVoice(CPU *c, ComObj *self, const ComMethod *m) {
    uint32_t format = M(2);
    if (!M(1) || !format)
        return E_INVALIDARG;
    uint32_t tag = rd16(format + WAVEFORMAT_TAG);
    uint32_t channels = rd16(format + WAVEFORMAT_CHANNELS);
    uint32_t rate = rd32(format + WAVEFORMAT_RATE);
    uint32_t align = rd16(format + WAVEFORMAT_BLOCK_ALIGN);
    uint32_t bits = rd16(format + WAVEFORMAT_BITS);
    int is_float = tag == WAVE_FORMAT_IEEE_FLOAT;
    if (tag == WAVE_FORMAT_EXTENSIBLE && rd16(format + WAVEFORMAT_EXTRA_SIZE) >= WAVEFORMATEXTENSIBLE_EXTRA) {
        uint32_t subformat = rd32(format + WAVEFORMAT_SUBFORMAT);
        tag = subformat == WAVE_FORMAT_IEEE_FLOAT ? WAVE_FORMAT_IEEE_FLOAT : subformat;
        is_float = subformat == WAVE_FORMAT_IEEE_FLOAT;
    }
    Voice *voice = new_voice(V_SOURCE, channels, rate, M(3), &source_cls, M(1));
    voice->tag = tag;
    voice->bits = bits;
    voice->block_align = align;
    voice->is_float = is_float;
    if (tag == WAVE_FORMAT_ADPCM) {
        voice->adpcm_samples_per_block = rd16(format + ADPCM_SAMPLES_PER_BLOCK);
        voice->adpcm_coef_count =
            rd16(format + ADPCM_NUM_COEF) > ADPCM_MAX_COEF ? ADPCM_MAX_COEF : rd16(format + ADPCM_NUM_COEF);
        for (int i = 0; i < voice->adpcm_coef_count; i++) {
            voice->adpcm_coef[0][i] = (int16_t)rd16(format + ADPCM_COEF + 4 * (uint32_t)i);
            voice->adpcm_coef[1][i] = (int16_t)rd16(format + ADPCM_COEF + 2 + 4 * (uint32_t)i);
        }
    }
    float max_ratio = MF(4);
    voice->max_ratio = max_ratio > 0 ? max_ratio : 2;
    voice->callback = M(5);
    parse_sends(voice, M(6));
    if (rt_verbose)
        rt_log("[xaudio2] source voice: tag 0x%x %u ch %u Hz %u bits%s", tag, channels, rate, bits,
               M(5) ? " (callback)" : "");
    return S_OK;
}
// CreateSubmixVoice(IXAudio2SubmixVoice **, InputChannels, InputSampleRate, Flags, ProcessingStage, sends, effects)
static uint32_t e_CreateSubmixVoice(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return E_INVALIDARG;
    Voice *voice = new_voice(V_SUBMIX, M(2), M(3), M(4), &submix_cls, M(1));
    voice->stage = M(5);
    parse_sends(voice, M(6));
    return S_OK;
}
// CreateMasteringVoice(IXAudio2MasteringVoice **, InputChannels, InputSampleRate, Flags, szDeviceId, effects, category)
static uint32_t e_CreateMasteringVoice(CPU *c, ComObj *self, const ComMethod *m) {
    if (!M(1))
        return E_INVALIDARG;
    Voice *voice = new_voice(V_MASTER, M(2) ? M(2) : 2, M(3) ? M(3) : RATE, M(4), &master_cls, M(1));
    master = voice;
    start_audio();
    return S_OK;
}
static uint32_t e_StartEngine(CPU *c, ComObj *self, const ComMethod *m) {
    engine_running = 1;
    return S_OK;
}
static uint32_t e_StopEngine(CPU *c, ComObj *self, const ComMethod *m) {
    engine_running = 0;
    return S_OK;
}
static uint32_t e_GetPerformanceData(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        memset(G2H(M(1)), 0, 64);
    return S_OK;
}
static const ComMethod engine_m[] = {
    { "QueryInterface", 3, e_QueryInterface, 0, 0, 0 },
    { "AddRef", 1, com_AddRef, 0, 0, 0 },
    { "Release", 1, com_Release, 0, 0, 0 },
    { "RegisterForCallbacks", 2, e_RegisterForCallbacks, 0, 0, 0 },
    { "UnregisterForCallbacks", 2, e_UnregisterForCallbacks, 0, 0, 0 },
    { "CreateSourceVoice", 8, e_CreateSourceVoice, 0, 0, 0 },
    { "CreateSubmixVoice", 8, e_CreateSubmixVoice, 0, 0, 0 },
    { "CreateMasteringVoice", 8, e_CreateMasteringVoice, 0, 0, 0 },
    { "StartEngine", 1, e_StartEngine, 0, 0, 0 },
    { "StopEngine", 1, e_StopEngine, 0, 0, 0 },
    { "CommitChanges", 2, v_ok, 0, 0, 0 },
    { "GetPerformanceData", 2, e_GetPerformanceData, 0, 0, 0 },
    { "SetDebugConfiguration", 3, v_ok, 0, 0, 0 },
};
static ComClass engine_cls = { "IXAudio2", sizeof engine_m / sizeof *engine_m, engine_m, 0, NULL };

// effect objects (CreateAudioReverb / CreateAudioVolumeMeter): pass-through, IUnknown only
static const ComMethod fx_m[] = { COM_IUNKNOWN };
static ComClass fx_cls = { "XAPO (pass-through)", 3, fx_m, 0, NULL };

// XAudio2Create(IXAudio2 **, Flags, XAUDIO2_PROCESSOR)
SHIM(xaudio2_9_ord1, 3) {
    if (!ARG(0))
        return E_INVALIDARG;
    Engine *engine = calloc(1, sizeof *engine);
    wr32(ARG(0), com_wrap(&engine->base, &engine_cls));
    if (rt_verbose)
        rt_log("[xaudio2] XAudio2Create -> 0x%x", rd32(ARG(0)));
    return S_OK;
}
// CreateAudioReverb / CreateAudioVolumeMeter (IUnknown **)
SHIM(xaudio2_9_ord2, 1) {
    if (!ARG(0))
        return E_INVALIDARG;
    ComObj *object = calloc(1, sizeof *object);
    wr32(ARG(0), com_wrap(object, &fx_cls));
    return S_OK;
}
