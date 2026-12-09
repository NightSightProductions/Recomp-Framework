// XAudio2 2.7 (the DirectX SDK version, created through CoCreateInstance), and 2.8/2.9 (XAudio2Create) at the end.
// Voices accept formats, buffers and parameters like the real thing; an audio thread runs a 10 ms
// processing pass that consumes queued buffers in real time (play regions, loops, frequency ratio)
// and calls the game's voice/engine callbacks at the points XAudio2 would. PCM (16-bit, float) source
// voices are mixed through their effect chains and submix voices to the master, then to stereo on a host audio
// stream.
// RT_AUDIO_TRACE=1 logs the playing voices and the output level every 5 s.
//
// All XAudio2 2.7 structures are tightly packed (#pragma pack(1) in xaudio2.h), hence the odd offsets.
// Callbacks run without the engine lock held (as on Windows), so they may call back into the engine.
#include "rt.h"
#include "game.h"
#include <pthread.h>
#include <time.h>
#include "host/time.h"
#include "host/audio.h"

#define S_OK 0
#define E_NOINTERFACE 0x80004002u
#define E_INVALIDARG 0x80070057u
#define E_NOTIMPL 0x80004001u
#define XAUDIO2_E_INVALID_CALL 0x88960001u
#define XAUDIO2_END_OF_STREAM 0x40
#define XAUDIO2_LOOP_INFINITE 255
#define MAX_QUEUED 64
#define PASS_NS 10000000ull   // 10 ms quantum
#define REGDB_E_CLASSNOTREG 0x80040154u
// WAVEFORMATEX / WAVEFORMATEXTENSIBLE
#define WAVEFORMAT_TAG 0
#define WAVEFORMAT_CHANNELS 2
#define WAVEFORMAT_RATE 4
#define WAVEFORMAT_BYTE_RATE 8
#define WAVEFORMAT_BLOCK_ALIGN 12
#define WAVEFORMAT_BITS 14
#define WAVEFORMAT_EXTRA_SIZE 16
#define WAVEFORMAT_VALID_BITS 18
#define WAVEFORMAT_CHANNEL_MASK 20
#define WAVEFORMAT_SUBFORMAT 24   // a GUID whose first byte is the format tag
#define WAVEFORMATEXTENSIBLE_EXTRA 22
#define ADPCMWAVEFORMAT_SAMPLES_PER_BLOCK 18
#define WAVE_FORMAT_PCM 1
#define WAVE_FORMAT_ADPCM 2
#define WAVE_FORMAT_IEEE_FLOAT 3
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE
#define KSAUDIO_SPEAKER_MONO 0x4
#define KSAUDIO_SPEAKER_STEREO 0x3
// COM vtable slots
#define VT_ADD_REF 1
#define VT_RELEASE 2
#define VT_XAPO_LOCK_FOR_PROCESS 8
#define VT_XAPO_PROCESS 10

typedef struct {
    uint32_t flags;
    uint32_t bytes;
    uint64_t data;
    uint32_t play_begin;
    uint32_t play_len;
    uint32_t loop_begin;
    uint32_t loop_len;
    uint32_t loop_count;
    uint64_t context;
    uint64_t samples;   // samples in the buffer (decoded)
} Buf;
enum { V_SOURCE, V_SUBMIX, V_MASTER };
// effects (xaudio2fx XAPOs): created by CoCreateInstance, attached to voices through effect chains
typedef struct XReverb XReverb;
XReverb *xreverb_new(float rate);   // xreverb.c
void xreverb_set(XReverb *reverb, const void *params);
void xreverb_get(const XReverb *reverb, void *params);
void xreverb_process(XReverb *reverb, const float *in, int in_channels, float *out, int out_channels, int frames);
enum { FX_REVERB = 1, FX_METER = 2 };
typedef struct {
    uint64_t vtbl;
    uint32_t refs;
    int kind;
    XReverb *reverb;
    // volume meter: since the last GetParameters (engine_mutex)
    float meter_peak[8];
    double meter_sum_squares[8];
    uint32_t meter_frames;
    uint32_t meter_channels;
} Xapo;
#define REVERB_PARAMS_SIZE 52   // XAUDIO2FX_REVERB_PARAMETERS (2.7)
#define REVERB_WET_DRY_MIX 0
#define REVERB_REFLECTIONS_DELAY 4
#define REVERB_REVERB_DELAY 8
#define REVERB_REFLECTIONS_GAIN 32
#define REVERB_REVERB_GAIN 36
#define REVERB_DECAY_TIME 40
#define REVERB_DENSITY 44
#define REVERB_ROOM_SIZE 48
#define MAXSEND 4
#define MAXFX 4
typedef struct Voice {
    uint64_t vtbl;   // +0: guest-visible COM vtable pointer
    int kind;
    int dead;
    uint32_t flags;
    uint32_t channels;
    uint32_t rate;
    uint32_t block_align;
    uint32_t avg_bytes;
    uint32_t samples_per_block;
    uint32_t format;
    uint32_t float_ext;
    float volume;
    float ratio;
    float max_ratio;
    float channel_volumes[8];
    uint8_t filter[12];
    uint64_t callback;   // IXAudio2VoiceCallback* (guest)
    int started;
    Buf queue[MAX_QUEUED];
    int queued;
    int current_started;   // queue[0] is the current buffer once current_started
    double position;   // position in the current buffer (samples)
    uint32_t loops_left;
    uint64_t played;   // samples played since creation
    uint64_t flushed_contexts[MAX_QUEUED];   // contexts whose OnBufferEnd is still owed
    int flushed_count;
    float in_peak;   // trace: loudest sample read from its buffers since the last report
    // outputs: submixes, NULL = the master
    struct Voice *sends[MAXSEND];
    int send_count;
    // per output
    float send_matrix[MAXSEND][64];
    uint32_t send_matrix_inputs[MAXSEND];
    uint32_t send_matrix_outputs[MAXSEND];
    uint8_t send_matrix_set[MAXSEND];
    // effect chain: ours or the game's own IXAPO (guest_xapo), run as XAudio2 would
    struct {
        Xapo *ours;
        uint64_t guest_xapo;
        int enabled;
        uint32_t out_channels;
        int locked;
        int broken;
        uint8_t *lock_format;
    } fx[MAXFX];
    int fx_count;
    uint32_t stage;   // submix processing stage (lower runs first)
    float *bus;   // submix: this pass's input, PASS_FRAMES x channels
    struct Voice *next;
} Voice;
typedef struct {
    uint64_t vtbl;
    int refs;
    int running;
    int quit;
    int in_pass;
    uint64_t callbacks[8];
    int callback_count;
    Voice *voices;
    Voice *master;
    pthread_t thread;
    CPU *cpu;
} Engine;

static pthread_mutex_t engine_mutex;
static pthread_cond_t pass_finished = PTHREAD_COND_INITIALIZER;
static pthread_once_t vtables_once = PTHREAD_ONCE_INIT;
static uint64_t engine_vtable[16];
static uint64_t source_vtable[29];
static uint64_t voice_vtable[19];
static uint64_t engine29_vtable[13];
static uint64_t master29_vtable[20];
static __thread int on_audio_thread;

#define THIS_V ((Voice *)PTR(A0))
#define THIS_E ((Engine *)PTR(A0))

// ---------------- guest callbacks ----------------
// calls the method in vtable slot `slot` of the guest object obj (this + arg_count - 1 arguments)
static void cb_call(CPU *cpu, uint64_t obj, int slot, int arg_count, uint64_t arg1, uint64_t arg2) {
    if (!obj)
        return;
    uint64_t method = rd64(rd64(obj) + 8ull * (uint64_t)slot);
    uint64_t args[3] = { obj, arg1, arg2 };
    if (method)
        guest_call(cpu, method, arg_count, args);
}
// IXAudio2VoiceCallback's vtable slots (VoiceError(context, hr), 6, is never called)
enum {
    ON_VOICE_PROCESSING_PASS_START,   // (bytes required)
    ON_VOICE_PROCESSING_PASS_END,
    ON_STREAM_END,
    ON_BUFFER_START,   // (context)
    ON_BUFFER_END,   // (context)
    ON_LOOP_END,   // (context)
};
// IXAudio2EngineCallback's vtable slots (CriticalError(hr), 2, is never called)
enum { ON_PROCESSING_PASS_START, ON_PROCESSING_PASS_END };

// ---------------- buffer timing ----------------
#define WMA_CUMULATIVE_BYTES 0
#define WMA_PACKET_COUNT 8
static uint64_t buf_samples(const Voice *voice, uint32_t bytes, uint64_t wma) {
    if (wma) {   // XAUDIO2_BUFFER_WMA: pDecodedPacketCumulativeBytes +0, PacketCount +8
        uint64_t cumulative_bytes = rd64(wma + WMA_CUMULATIVE_BYTES);
        uint32_t packets = rd32(wma + WMA_PACKET_COUNT);
        uint32_t decoded_bytes = packets && cumulative_bytes ? rd32(cumulative_bytes + 4ull * (packets - 1)) : 0;
        return voice->channels ? decoded_bytes / (2ull * voice->channels) : 0;
    }
    if (voice->format == WAVE_FORMAT_ADPCM && voice->block_align)   // ADPCM: whole blocks of samples_per_block
        return (uint64_t)(bytes / voice->block_align) * voice->samples_per_block;
    if ((voice->format == WAVE_FORMAT_PCM || voice->format == WAVE_FORMAT_IEEE_FLOAT ||
         voice->format == WAVE_FORMAT_EXTENSIBLE) &&
        voice->block_align)
        return bytes / voice->block_align;
    return voice->avg_bytes ? (uint64_t)bytes * voice->rate / voice->avg_bytes : 0;
}
static uint64_t play_end(const Buf *buffer) {
    return buffer->play_len ? buffer->play_begin + buffer->play_len : buffer->samples;
}
static uint64_t loop_end(const Buf *buffer) {
    return buffer->loop_len ? buffer->loop_begin + buffer->loop_len : play_end(buffer);
}

// One voice's share of a pass. Events are recorded under the lock and delivered after it is released.
typedef struct {
    int kind;   // ON_BUFFER_START, ON_BUFFER_END, ON_LOOP_END or ON_STREAM_END
    uint64_t context;
} Ev;
static int advance(Voice *voice, double step, Ev *events, int max_events) {
    int count = 0;
    for (int i = 0; i < voice->flushed_count && count < max_events; i++)
        events[count++] = (Ev){ ON_BUFFER_END, voice->flushed_contexts[i] };
    voice->flushed_count = 0;
    while (step > 0 && voice->queued && count < max_events - 3) {
        Buf *buffer = &voice->queue[0];
        if (!voice->current_started) {
            voice->current_started = 1;
            voice->position = buffer->play_begin;
            voice->loops_left = buffer->loop_count;
            events[count++] = (Ev){ ON_BUFFER_START, buffer->context };
        }
        int looping = voice->loops_left > 0 && loop_end(buffer) > buffer->loop_begin;
        double end = (double)(looping ? loop_end(buffer) : play_end(buffer));
        double left = end - voice->position;
        if (left > step) {
            voice->position += step;
            voice->played += (uint64_t)step;
            step = 0;
            break;
        }
        if (left > 0) {
            step -= left;
            voice->played += (uint64_t)left;
        }
        if (looping) {
            if (voice->loops_left != XAUDIO2_LOOP_INFINITE)
                voice->loops_left--;
            voice->position = buffer->loop_begin;
            events[count++] = (Ev){ ON_LOOP_END, buffer->context };
            if (left <= 0 && step > 0 && loop_end(buffer) - buffer->loop_begin < 1)
                break;
            continue;
        }
        events[count++] = (Ev){ ON_BUFFER_END, buffer->context };
        if (buffer->flags & XAUDIO2_END_OF_STREAM)
            events[count++] = (Ev){ ON_STREAM_END, 0 };
        memmove(&voice->queue[0], &voice->queue[1], sizeof(Buf) * (size_t)(voice->queued - 1));
        voice->queued--;
        voice->current_started = 0;
    }
    return count;
}
// ---------------- mixing ----------------
#define OUT_RATE 48000
#define PASS_FRAMES (OUT_RATE / 100)   // 10 ms
static int mixable(const Voice *voice) {
    if (!voice->channels || voice->channels > 8 || !voice->block_align)
        return 0;
    uint32_t bits = voice->block_align * 8 / voice->channels;
    return (voice->format == WAVE_FORMAT_PCM && bits == 16) ||
           (voice->format == WAVE_FORMAT_IEEE_FLOAT && bits == 32) ||
           (voice->format == WAVE_FORMAT_EXTENSIBLE && (bits == 16 || bits == 32));
}
static float pcm(const Voice *voice, uint64_t data, uint64_t frame, uint32_t channel) {
    uint64_t frame_address = data + frame * voice->block_align;
    uint32_t bits = voice->block_align * 8 / voice->channels;
    if (bits == 16) {
        int16_t sample = (int16_t)rd16(frame_address + 2ull * channel);
        return sample / 32768.0f;
    }
    if (voice->format == WAVE_FORMAT_IEEE_FLOAT || (voice->format == WAVE_FORMAT_EXTENSIBLE && voice->float_ext))
        return rdf(frame_address + 4ull * channel);
    return (int32_t)rd32(frame_address + 4ull * channel) / 2147483648.0f;
}
// Render `frames` frames of one source voice at its own channel count into out (frames x channels, interleaved), with
// its volume and channel volumes, consuming its buffers like advance(). Routing to the destination is route()'s job.
static int mix_voice(Voice *voice, float *out, int frames, Ev *events, int max_events) {
    int count = 0;
    for (int i = 0; i < voice->flushed_count && count < max_events; i++)
        events[count++] = (Ev){ ON_BUFFER_END, voice->flushed_contexts[i] };
    voice->flushed_count = 0;
    double step = (double)voice->rate * (double)voice->ratio / OUT_RATE;
    uint32_t channels = voice->channels;
    float volumes[8];
    for (uint32_t channel = 0; channel < channels && channel < 8; channel++)
        volumes[channel] = voice->volume * voice->channel_volumes[channel];
    for (int i = 0; i < frames; i++) {
        while (voice->queued && count < max_events - 3) {
            Buf *buffer = &voice->queue[0];
            if (!voice->current_started) {
                voice->current_started = 1;
                voice->position = buffer->play_begin;
                voice->loops_left = buffer->loop_count;
                events[count++] = (Ev){ ON_BUFFER_START, buffer->context };
            }
            int looping = voice->loops_left > 0 && loop_end(buffer) > buffer->loop_begin;
            double end = (double)(looping ? loop_end(buffer) : play_end(buffer));
            if (voice->position < end)
                break;
            if (looping) {
                if (voice->loops_left != XAUDIO2_LOOP_INFINITE)
                    voice->loops_left--;
                voice->position = buffer->loop_begin + (voice->position - end);
                events[count++] = (Ev){ ON_LOOP_END, buffer->context };
                continue;
            }
            events[count++] = (Ev){ ON_BUFFER_END, buffer->context };
            if (buffer->flags & XAUDIO2_END_OF_STREAM)
                events[count++] = (Ev){ ON_STREAM_END, 0 };
            double over = voice->position - end;
            memmove(&voice->queue[0], &voice->queue[1], sizeof(Buf) * (size_t)(voice->queued - 1));
            voice->queued--;
            voice->current_started = 0;
            if (voice->queued) {
                voice->current_started = 1;
                voice->position = voice->queue[0].play_begin + over;
                voice->loops_left = voice->queue[0].loop_count;
                events[count++] = (Ev){ ON_BUFFER_START, voice->queue[0].context };
            }
        }
        if (!voice->queued)
            break;   // starved: the rest of the pass is silent
        Buf *buffer = &voice->queue[0];
        uint64_t frame = (uint64_t)voice->position;
        uint64_t last = play_end(buffer) ? play_end(buffer) - 1 : 0;
        uint64_t next_frame = frame + 1 <= last ? frame + 1 : frame;
        float fraction = (float)(voice->position - (double)frame);
        for (uint32_t channel = 0; channel < channels; channel++) {
            float sample = pcm(voice, buffer->data, frame, channel) * (1 - fraction) +
                           pcm(voice, buffer->data, next_frame, channel) * fraction;
            if (fabsf(sample) > voice->in_peak)
                voice->in_peak = fabsf(sample);
            out[(size_t)i * channels + channel] += sample * volumes[channel];
        }
        voice->position += step;
        voice->played++;
    }
    return count;
}

// ---------------- routing: source -> submix(es) -> master ----------------
// XAudio2's default speaker mapping when no output matrix is set (output-major:
// gains[out_channel * in_channels + in_channel]); 5.1/7.1 order is FL FR FC LFE BL BR (SL SR)
static void default_matrix(uint32_t in_channels, uint32_t out_channels, float *gains) {
    memset(gains, 0, sizeof(float) * in_channels * out_channels);
    if (in_channels == out_channels) {
        for (uint32_t i = 0; i < in_channels; i++)
            gains[i * in_channels + i] = 1;
        return;
    }
    if (in_channels == 1) {
        for (uint32_t out_channel = 0; out_channel < out_channels; out_channel++)
            gains[out_channel] = out_channel < 2 || out_channels < 3 ? 1 : 0;
        return;
    }
    if (out_channels == 1) {
        for (uint32_t in_channel = 0; in_channel < in_channels; in_channel++)
            gains[in_channel] = 1.0f / in_channels;
        return;
    }
    if (out_channels == 2) {
        static const float to_left[8] = { 1, 0, 0.7071f, 0, 1, 0, 1, 0 };
        static const float to_right[8] = { 0, 1, 0.7071f, 0, 0, 1, 0, 1 };
        for (uint32_t in_channel = 0; in_channel < in_channels && in_channel < 8; in_channel++) {
            gains[in_channel] = to_left[in_channel];
            gains[in_channels + in_channel] = to_right[in_channel];
        }
        return;
    }
    for (uint32_t i = 0; i < in_channels && i < out_channels; i++)
        gains[i * in_channels + i] = 1;
}
// add `frames` frames of in into a bus of out_channels channels, through the voice's matrix for `output` (or the
// default mapping)
static void route(Voice *voice, int output, const float *in, uint32_t in_channels, int frames, float *bus,
                  uint32_t out_channels) {
    float gains[64];
    if (voice->send_matrix_set[output] && voice->send_matrix_inputs[output] == in_channels &&
        voice->send_matrix_outputs[output] == out_channels)
        memcpy(gains, voice->send_matrix[output], sizeof(float) * in_channels * out_channels);
    else
        default_matrix(in_channels, out_channels, gains);
    for (int frame = 0; frame < frames; frame++)
        for (uint32_t out_channel = 0; out_channel < out_channels; out_channel++) {
            float acc = 0;
            for (uint32_t in_channel = 0; in_channel < in_channels; in_channel++)
                acc += in[(size_t)frame * in_channels + in_channel] * gains[out_channel * in_channels + in_channel];
            bus[(size_t)frame * out_channels + out_channel] += acc;
        }
}
// every output of the voice: a live submix of a later stage (its bus), or the master bus. An output that is no longer
// usable (its voice destroyed) is skipped rather than sent to the master twice.
static void route_all(Voice *voice, const float *in, uint32_t channels, int frames, float *master_bus,
                      uint32_t master_channels) {
    for (int i = 0; i < voice->send_count; i++) {
        Voice *dest = voice->sends[i];
        if (!dest) {
            route(voice, i, in, channels, frames, master_bus, master_channels);
            continue;
        }
        if (dest->dead || !dest->bus || (voice->kind == V_SUBMIX && dest->stage <= voice->stage))
            continue;
        route(voice, i, in, channels, frames, dest->bus, dest->channels);
    }
}
// XAUDIO2_VOICE_SENDS (2.7, packed): SendCount +0, pSends +4; XAUDIO2_SEND_DESCRIPTOR: Flags +0, pOutputVoice +4
// (12 bytes). No sends: the master. An output that is not a live submix of the engine means the master.
#define SENDS_COUNT 0
#define SENDS_DESCRIPTORS 4
#define SEND_DESCRIPTOR_SIZE 12
#define SEND_OUTPUT_VOICE 4
static Engine *g_engine;
static void parse_sends(Voice *self, uint64_t sends) {
    self->send_count = 0;
    memset(self->send_matrix_set, 0, sizeof self->send_matrix_set);
    uint32_t count = sends ? rd32(sends + SENDS_COUNT) : 0;
    uint64_t descriptors = sends ? rd64(sends + SENDS_DESCRIPTORS) : 0;
    if (!count || !descriptors) {
        self->sends[0] = NULL;
        self->send_count = 1;
        return;
    }
    for (uint32_t i = 0; i < count && self->send_count < MAXSEND; i++) {
        Voice *wanted = (Voice *)PTR(rd64(descriptors + SEND_DESCRIPTOR_SIZE * (uint64_t)i + SEND_OUTPUT_VOICE));
        Voice *found = NULL;
        for (Voice *voice = g_engine ? g_engine->voices : NULL; voice; voice = voice->next)
            if (voice == wanted && voice != self && !voice->dead && voice->kind == V_SUBMIX) {
                found = voice;
                break;
            }
        self->sends[self->send_count++] = found;
    }
}
static int send_index(Voice *voice, Voice *dest) {   // the output a matrix call names (NULL / the master: the master)
    Voice *want = dest && dest->kind == V_SUBMIX ? dest : NULL;
    for (int i = 0; i < voice->send_count; i++)
        if (voice->sends[i] == want)
            return i;
    return -1;
}

// ---------------- effect chains ----------------
static uint64_t xapo_vtable[15];
static int fx_trace(void) {
    static int trace = -1;
    if (trace < 0)
        trace = getenv("RT_AUDIO_TRACE") != NULL;
    return trace;
}
static const char *guest_class(uint64_t obj);   // an effect object's class name, from its MSVC RTTI
// XAUDIO2_EFFECT_CHAIN (packed): EffectCount +0, pEffectDescriptors +4; descriptor: pEffect +0, InitialState +8,
// OutputChannels +12 (16 bytes). Only effects made by this runtime are run; anything else is skipped.
#define CHAIN_COUNT 0
#define CHAIN_DESCRIPTORS 4
#define EFFECT_DESCRIPTOR_SIZE 16
#define EFFECT_OBJECT 0
#define EFFECT_INITIAL_STATE 8
#define EFFECT_OUTPUT_CHANNELS 12
static void parse_chain(Voice *voice, uint64_t chain) {
    uint32_t count = chain ? rd32(chain + CHAIN_COUNT) : 0;
    uint64_t descriptors = chain ? rd64(chain + CHAIN_DESCRIPTORS) : 0;
    CPU *cpu = rt_cur();
    for (int i = 0; i < voice->fx_count; i++)   // the previous chain: XAudio2 drops its references
        if (voice->fx[i].guest_xapo) {
            if (cpu) {
                uint64_t args[1] = { voice->fx[i].guest_xapo };
                guest_call(cpu, rd64(rd64(voice->fx[i].guest_xapo) + 8 * VT_RELEASE), 1, args);
            }
            free(voice->fx[i].lock_format);
        }
    memset(voice->fx, 0, sizeof voice->fx);
    voice->fx_count = 0;
    for (uint32_t i = 0; i < count && descriptors && voice->fx_count < MAXFX; i++) {
        Xapo *xapo = (Xapo *)PTR(rd64(descriptors + EFFECT_DESCRIPTOR_SIZE * (uint64_t)i + EFFECT_OBJECT));
        uint64_t guest_xapo = 0;
        if (xapo && xapo->vtbl != G(xapo_vtable)) {   // the game's own IXAPO: run through its vtable
            guest_xapo = G(xapo);
            xapo = NULL;
            if (cpu) {   // AddRef, as XAudio2 holds it
                uint64_t args[1] = { guest_xapo };
                guest_call(cpu, rd64(rd64(guest_xapo) + 8 * VT_ADD_REF), 1, args);
            }
            if (fx_trace())
                rt_log("[xaudio2]   the game's own effect %s (%p)\n", guest_class(guest_xapo), (void *)PTR(guest_xapo));
        }
        voice->fx[voice->fx_count].ours = xapo;
        voice->fx[voice->fx_count].guest_xapo = guest_xapo;
        voice->fx[voice->fx_count].enabled =
            rd32(descriptors + EFFECT_DESCRIPTOR_SIZE * (uint64_t)i + EFFECT_INITIAL_STATE) != 0;
        uint32_t out_channels = rd32(descriptors + EFFECT_DESCRIPTOR_SIZE * (uint64_t)i + EFFECT_OUTPUT_CHANNELS);
        voice->fx[voice->fx_count].out_channels = out_channels <= 8 ? out_channels : 8;
        voice->fx_count++;
    }
    if (fx_trace() && count) {
        rt_log("[xaudio2] effect chain on %s voice %p (%u ch, stage %u): %u effect(s)\n",
               voice->kind == V_SOURCE   ? "source"
               : voice->kind == V_SUBMIX ? "submix"
                                         : "master",
               (void *)voice, voice->channels, voice->stage, count);
        for (int i = 0; i < voice->fx_count; i++)
            rt_log("[xaudio2]   %d: %s, %s, output %u ch\n", i,
                   voice->fx[i].guest_xapo                ? "the game's"
                   : !voice->fx[i].ours                   ? "unknown (skipped)"
                   : voice->fx[i].ours->kind == FX_REVERB ? "reverb"
                                                          : "volume meter",
                   voice->fx[i].enabled ? "on" : "off", voice->fx[i].out_channels);
    }
}
// MSVC x64 RTTI: CompleteObjectLocator { signature +0, ..., pTypeDescriptor +12 (image-relative), pSelf +20 };
// TypeDescriptor { vtable +0, spare +8, name +16 }
#define COL_SIGNATURE 0
#define COL_TYPE_DESCRIPTOR 12
#define COL_SELF 20
#define TYPE_DESCRIPTOR_NAME 16
static const char *guest_class(uint64_t obj) {
    static char name[128];
    snprintf(name, sizeof name, "?");
    uint64_t vtable = obj ? rd64(obj) : 0;
    if (vtable < 0x140000000ull || vtable > 0x150000000ull)
        return name;
    uint64_t locator = rd64(vtable - 8);
    if (locator < 0x140000000ull || locator > 0x150000000ull || rd32(locator + COL_SIGNATURE) != 1)
        return name;   // x64 locators have signature 1
    uint64_t image_base = locator - rd32(locator + COL_SELF);
    uint64_t type_descriptor = image_base + rd32(locator + COL_TYPE_DESCRIPTOR);
    const char *class_name = PTR(type_descriptor + TYPE_DESCRIPTOR_NAME);
    snprintf(name, sizeof name, "%.120s", class_name);
    return name;
}
static float fx_peak;   // trace: loudest reverb output since the last report
// scratch buffers for apply_fx
static float fx_buffer_a[PASS_FRAMES * 8];
static float fx_buffer_b[PASS_FRAMES * 8];
// The game's IXAPO, in place: LockForProcess once (48 kHz float, its channel count, PASS_FRAMES frames), then
// Process(1, {buf, VALID, frames}, 1, {buf, ...}, enabled). XAPO structures are packed:
// XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS { pFormat +0, MaxFrameCount +8 }, XAPO_PROCESS_BUFFER_PARAMETERS
// { pBuffer +0, BufferFlags +8, ValidFrameCount +12 }.
#define LOCK_PARAMS_FORMAT 0
#define LOCK_PARAMS_MAX_FRAMES 8
#define PROCESS_PARAMS_BUFFER 0
#define PROCESS_PARAMS_FLAGS 8
#define PROCESS_PARAMS_VALID_FRAMES 12
#define XAPO_BUFFER_VALID 1
static int guest_fx(CPU *cpu, Voice *voice, int i, float *buf, uint32_t channels) {
    uint64_t guest_xapo = voice->fx[i].guest_xapo;
    uint64_t vtable = rd64(guest_xapo);
    if (voice->fx[i].broken || !cpu)
        return 0;
    if (voice->fx[i].out_channels && voice->fx[i].out_channels != channels) {
        voice->fx[i].broken = 1;
        rt_log("[xaudio2] %s changes %u to %u channels: not run\n", guest_class(guest_xapo), channels,
               voice->fx[i].out_channels);
        return 0;
    }
    if (!voice->fx[i].locked) {
        uint8_t *format = calloc(1, 48);   // WAVEFORMATEXTENSIBLE, IEEE float
        voice->fx[i].lock_format = format;
        wr16(G(format) + WAVEFORMAT_TAG, WAVE_FORMAT_EXTENSIBLE);
        wr16(G(format) + WAVEFORMAT_CHANNELS, (uint16_t)channels);
        wr32(G(format) + WAVEFORMAT_RATE, OUT_RATE);
        wr32(G(format) + WAVEFORMAT_BYTE_RATE, OUT_RATE * 4 * channels);
        wr16(G(format) + WAVEFORMAT_BLOCK_ALIGN, (uint16_t)(4 * channels));
        wr16(G(format) + WAVEFORMAT_BITS, 32);
        wr16(G(format) + WAVEFORMAT_EXTRA_SIZE, WAVEFORMATEXTENSIBLE_EXTRA);
        wr16(G(format) + WAVEFORMAT_VALID_BITS, 32);
        wr32(G(format) + WAVEFORMAT_CHANNEL_MASK, channels == 1   ? KSAUDIO_SPEAKER_MONO
                                                  : channels == 2 ? KSAUDIO_SPEAKER_STEREO
                                                                  : (1u << channels) - 1);
        static const uint8_t ieee_float[16] = { 3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
        memcpy(format + WAVEFORMAT_SUBFORMAT, ieee_float, 16);
        static uint8_t lock_in[12];
        static uint8_t lock_out[12];
        wr64(G(lock_in) + LOCK_PARAMS_FORMAT, G(format));
        wr32(G(lock_in) + LOCK_PARAMS_MAX_FRAMES, PASS_FRAMES);
        memcpy(lock_out, lock_in, sizeof lock_in);
        uint64_t args[5] = { guest_xapo, 1, G(lock_in), 1, G(lock_out) };
        uint32_t hr = (uint32_t)guest_call(cpu, rd64(vtable + 8 * VT_XAPO_LOCK_FOR_PROCESS), 5, args);
        if (hr & 0x80000000u) {
            voice->fx[i].broken = 1;
            rt_log("[xaudio2] %s refused 48 kHz float x %u (0x%x): not run\n", guest_class(guest_xapo), channels, hr);
            return 0;
        }
        voice->fx[i].locked = 1;
        if (fx_trace())
            rt_log("[xaudio2] %s running on %u ch\n", guest_class(guest_xapo), channels);
    }
    static uint8_t process_in[16];
    static uint8_t process_out[16];
    wr64(G(process_in) + PROCESS_PARAMS_BUFFER, G(buf));
    wr32(G(process_in) + PROCESS_PARAMS_FLAGS, XAPO_BUFFER_VALID);
    wr32(G(process_in) + PROCESS_PARAMS_VALID_FRAMES, PASS_FRAMES);
    memcpy(process_out, process_in, sizeof process_in);
    uint64_t args[6] = { guest_xapo, 1, G(process_in), 1, G(process_out), (uint64_t)(voice->fx[i].enabled != 0) };
    guest_call(cpu, rd64(vtable + 8 * VT_XAPO_PROCESS), 6, args);
    return 1;
}
// run the voice's chain over in (*channels_inout channels): returns the output (in, or one of the scratch buffers) and
// sets its channel count
static const float *apply_fx(CPU *cpu, Voice *voice, const float *in, uint32_t *channels_inout) {
    const float *current = in;
    uint32_t channels = *channels_inout;
    float *target = fx_buffer_a;
    for (int i = 0; i < voice->fx_count; i++) {
        if (voice->fx[i].guest_xapo) {   // in place on a copy (the input may be a voice's own bus)
            memcpy(target, current, sizeof(float) * PASS_FRAMES * channels);
            if (guest_fx(cpu, voice, i, target, channels)) {
                current = target;
                target = target == fx_buffer_a ? fx_buffer_b : fx_buffer_a;
            }
            continue;
        }
        Xapo *xapo = voice->fx[i].ours;
        if (!xapo || !voice->fx[i].enabled)
            continue;
        uint32_t out_channels = voice->fx[i].out_channels ? voice->fx[i].out_channels : channels;
        if (xapo->kind == FX_REVERB) {
            if (!xapo->reverb)
                xapo->reverb = xreverb_new(OUT_RATE);
            if (!xapo->reverb)
                continue;
            xreverb_process(xapo->reverb, current, (int)(channels < 2 ? channels : 2), target, (int)out_channels,
                            PASS_FRAMES);
            if (fx_trace())
                for (int k = 0; k < PASS_FRAMES * (int)out_channels; k++) {
                    float level = fabsf(target[k]);
                    if (level > fx_peak)
                        fx_peak = level;
                }
        } else {   // volume meter: the signal passes through (onto its output channel count)
            if (out_channels == channels)
                memcpy(target, current, sizeof(float) * PASS_FRAMES * channels);
            else {
                float gains[64];
                default_matrix(channels, out_channels, gains);
                for (int frame = 0; frame < PASS_FRAMES; frame++)
                    for (uint32_t out_channel = 0; out_channel < out_channels; out_channel++) {
                        float acc = 0;
                        for (uint32_t in_channel = 0; in_channel < channels; in_channel++)
                            acc += current[(size_t)frame * channels + in_channel] *
                                   gains[out_channel * channels + in_channel];
                        target[(size_t)frame * out_channels + out_channel] = acc;
                    }
            }
            // measure what it passes on, per channel
            uint32_t metered = out_channels < 8 ? out_channels : 8;
            if (xapo->meter_channels != metered) {
                memset(xapo->meter_peak, 0, sizeof xapo->meter_peak);
                memset(xapo->meter_sum_squares, 0, sizeof xapo->meter_sum_squares);
                xapo->meter_frames = 0;
                xapo->meter_channels = metered;
            }
            for (int frame = 0; frame < PASS_FRAMES; frame++)
                for (uint32_t channel = 0; channel < metered; channel++) {
                    float level = target[(size_t)frame * out_channels + channel];
                    if (fabsf(level) > xapo->meter_peak[channel])
                        xapo->meter_peak[channel] = fabsf(level);
                    xapo->meter_sum_squares[channel] += (double)level * level;
                }
            xapo->meter_frames += PASS_FRAMES;
        }
        current = target;
        channels = out_channels;
        target = target == fx_buffer_a ? fx_buffer_b : fx_buffer_a;
    }
    *channels_inout = channels;
    return current;
}

// ---------------- output: a host audio stream draining a stereo float ring ----------------
#define RING (OUT_RATE / 2)   // 500 ms
static float ring[RING * 2];
static _Atomic uint64_t ring_written, ring_read;
static HostAudioStream *out_stream;
static void out_cb(void *context, float *const *channels, uint32_t frames) {
    float *out = channels[0];
    uint64_t read = ring_read;
    uint64_t have = ring_written - read;
    uint64_t count = have < frames ? have : frames;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t slot = (read + i) % RING;
        out[2 * i] = ring[2 * slot];
        out[2 * i + 1] = ring[2 * slot + 1];
    }
    memset(out + 2 * count, 0, (frames - count) * 8);
    ring_read = read + count;
}
static int out_open(void) {
    out_stream = host_audio_stream_open(OUT_RATE, HOST_AUDIO_INTERLEAVED, out_cb, NULL);
    if (!out_stream || !host_audio_stream_start(out_stream)) {
        out_stream = NULL;
        return 0;
    }
    return 1;
}

static uint32_t bytes_needed(const Voice *voice, double step) {
    double have = 0;
    for (int i = 0; i < voice->queued; i++) {
        const Buf *buffer = &voice->queue[i];
        if (buffer->loop_count == XAUDIO2_LOOP_INFINITE)
            return 0;
        have += (double)(play_end(buffer) -
                         (i == 0 && voice->current_started ? (uint64_t)voice->position : buffer->play_begin));
        if (have >= step)
            return 0;
    }
    double missing = step - have;
    uint32_t bytes_per_sample = voice->format == WAVE_FORMAT_ADPCM && voice->samples_per_block ? 0 : voice->block_align;
    return bytes_per_sample ? (uint32_t)(missing * bytes_per_sample)
                            : (uint32_t)(missing * voice->avg_bytes / (voice->rate ? voice->rate : 48000));
}

// ---------------- audio thread ----------------
static void *audio_main(void *arg) {
    Engine *engine = arg;
    on_audio_thread = 1;
    rt_thread_signals();
    rt_set_cur(engine->cpu);
    int have_out = out_open();
    pthread_setname_np(have_out ? "XAudio2" : "XAudio2 (silent)");
    rt_log("[xaudio2] output: %s\n", have_out ? "CoreAudio, 48 kHz stereo" : "none (silent timing)");
    uint64_t next = host_uptime_ns();
    for (;;) {
        if (have_out) {   // the device is the clock: keep ~30 ms queued
            while (ring_written - ring_read >= 3 * PASS_FRAMES) {
                struct timespec pause = { 0, 2000000 };
                nanosleep(&pause, NULL);
            }
        } else {
            next += PASS_NS;
            uint64_t now = host_uptime_ns();
            if (next > now) {
                struct timespec pause = { 0, (long)(next - now) };
                nanosleep(&pause, NULL);
            } else if (now - next > 10 * PASS_NS)
                next = now;   // fell far behind (debugger, stall): don't burst
        }
        pthread_mutex_lock(&engine_mutex);
        if (engine->quit) {
            pthread_mutex_unlock(&engine_mutex);
            break;
        }
        if (!engine->running) {
            pthread_mutex_unlock(&engine_mutex);
            if (have_out) {
                for (int i = 0; i < PASS_FRAMES; i++) {
                    uint64_t slot = (ring_written + i) % RING;
                    ring[2 * slot + 1] = 0;
                    ring[2 * slot] = 0;
                }
                ring_written += PASS_FRAMES;
            }
            continue;
        }
        float master_volume = engine->master ? engine->master->volume : 1;
        uint32_t master_channels =
            engine->master && engine->master->channels && engine->master->channels <= 8 ? engine->master->channels : 2;
        static float mix[PASS_FRAMES * 2];
        static float master_bus[PASS_FRAMES * 8];
        static float voice_mix[PASS_FRAMES * 8];
        memset(mix, 0, sizeof mix);
        memset(master_bus, 0, sizeof master_bus);
        engine->in_pass = 1;
        uint64_t callbacks[8];
        int callback_count = engine->callback_count;
        memcpy(callbacks, engine->callbacks, sizeof callbacks);
        Voice *sources[512];
        int source_count = 0;
        Voice *submixes[64];
        int submix_count = 0;
        for (Voice *voice = engine->voices; voice; voice = voice->next) {
            if (voice->kind == V_SOURCE && voice->started && !voice->dead && source_count < 512)
                sources[source_count++] = voice;
            if (voice->kind == V_SUBMIX && !voice->dead && voice->bus && submix_count < 64) {
                submixes[submix_count++] = voice;
                memset(voice->bus, 0, sizeof(float) * PASS_FRAMES * voice->channels);
            }
        }
        pthread_mutex_unlock(&engine_mutex);

        for (int i = 0; i < callback_count; i++)
            cb_call(engine->cpu, callbacks[i], ON_PROCESSING_PASS_START, 1, 0, 0);
        for (int i = 0; i < source_count; i++) {
            Voice *voice = sources[i];
            double step = (double)voice->rate * (double)voice->ratio * (PASS_NS / 1e9);
            cb_call(engine->cpu, voice->callback, ON_VOICE_PROCESSING_PASS_START, 2, bytes_needed(voice, step), 0);
            Ev events[64];
            pthread_mutex_lock(&engine_mutex);
            int event_count = 0;
            if (!voice->dead && have_out && mixable(voice) && voice->channels <= 8) {
                memset(voice_mix, 0, sizeof(float) * PASS_FRAMES * voice->channels);
                event_count = mix_voice(voice, voice_mix, PASS_FRAMES, events, 64);
                uint32_t out_channels = voice->channels;
                const float *out = apply_fx(engine->cpu, voice, voice_mix, &out_channels);
                route_all(voice, out, out_channels, PASS_FRAMES, master_bus, master_channels);
            } else if (!voice->dead)
                event_count = advance(voice, step, events, 64);
            pthread_mutex_unlock(&engine_mutex);
            for (int k = 0; k < event_count; k++)
                cb_call(engine->cpu, voice->callback, events[k].kind, events[k].kind == ON_STREAM_END ? 1 : 2,
                        events[k].context, 0);
            cb_call(engine->cpu, voice->callback, ON_VOICE_PROCESSING_PASS_END, 1, 0, 0);
        }
        // submixes, lowest processing stage first: volume, channel volumes, then on to their output
        pthread_mutex_lock(&engine_mutex);
        for (int i = 1; i < submix_count; i++) {   // insertion sort by stage
            Voice *submix = submixes[i];
            int j = i - 1;
            while (j >= 0 && submixes[j]->stage > submix->stage) {
                submixes[j + 1] = submixes[j];
                j--;
            }
            submixes[j + 1] = submix;
        }
        for (int i = 0; i < submix_count; i++) {
            Voice *submix = submixes[i];
            if (submix->dead)
                continue;
            // as XAudio2: the effect chain, then the volume and channel volumes, then each output
            uint32_t channels = submix->channels;
            const float *in = apply_fx(engine->cpu, submix, submix->bus, &channels);
            float *out = in == submix->bus ? submix->bus : (float *)in;
            for (int frame = 0; frame < PASS_FRAMES; frame++)
                for (uint32_t channel = 0; channel < channels; channel++)
                    out[(size_t)frame * channels + channel] *=
                        submix->volume * (channel < 8 ? submix->channel_volumes[channel] : 1);
            route_all(submix, out, channels, PASS_FRAMES, master_bus, master_channels);
        }
        pthread_mutex_unlock(&engine_mutex);
        // master: its effect chain (e.g. the game's limiter), then down to the stereo device with the master volume
        const float *master_out = master_bus;
        uint32_t master_out_channels = master_channels;
        pthread_mutex_lock(&engine_mutex);
        if (engine->master && !engine->master->dead && engine->master->fx_count)
            master_out = apply_fx(engine->cpu, engine->master, master_bus, &master_out_channels);
        pthread_mutex_unlock(&engine_mutex);
        {
            float gains[64];
            default_matrix(master_out_channels, 2, gains);
            for (int i = 0; i < PASS_FRAMES; i++)
                for (uint32_t out_channel = 0; out_channel < 2; out_channel++) {
                    float acc = 0;
                    for (uint32_t channel = 0; channel < master_out_channels; channel++)
                        acc += master_out[(size_t)i * master_out_channels + channel] *
                               gains[out_channel * master_out_channels + channel];
                    mix[2 * i + out_channel] = acc * master_volume;
                }
        }
        for (int i = 0; i < callback_count; i++)
            cb_call(engine->cpu, callbacks[i], ON_PROCESSING_PASS_END, 1, 0, 0);
        // RT_AUDIO_TRACE=1: every 5 s, the playing voices and the output peak
        {
            static int trace = -1;
            static uint64_t passes;
            static float peak;
            if (trace < 0)
                trace = getenv("RT_AUDIO_TRACE") != NULL;
            if (trace) {
                for (int i = 0; i < PASS_FRAMES * 2; i++) {
                    float level = mix[i] < 0 ? -mix[i] : mix[i];
                    if (level > peak)
                        peak = level;
                }
                if (++passes % 500 == 0) {
                    pthread_mutex_lock(&engine_mutex);
                    int source_voices = 0;
                    for (Voice *voice = engine->voices; voice; voice = voice->next)
                        if (voice->kind == V_SOURCE)
                            source_voices++;
                    rt_log("[xaudio2] trace: %d source voices, %d started, master vol %.2f, output peak %.3f, reverb "
                           "peak %.3f, have_out %d\n",
                           source_voices, source_count, master_volume, peak, fx_peak, have_out);
                    fx_peak = 0;
                    int shown = 0;
                    for (Voice *voice = engine->voices; voice && shown < 12; voice = voice->next)
                        if (voice->kind == V_SOURCE && voice->started && !voice->dead) {
                            shown++;
                            rt_log(
                                "[xaudio2]   voice %p fmt 0x%x %uch %uHz block %u mixable %d vol %.2f chvol %.2f/%.2f "
                                "ratio %.2f sends %d (matrix %s) effects %d queued %d played %llu, input peak %.3f\n",
                                (void *)voice, voice->format, voice->channels, voice->rate, voice->block_align,
                                mixable(voice), voice->volume, voice->channel_volumes[0], voice->channel_volumes[1],
                                voice->ratio, voice->send_count, voice->send_matrix_set[0] ? "set" : "default",
                                voice->fx_count, voice->queued, (unsigned long long)voice->played, voice->in_peak);
                            voice->in_peak = 0;
                        }
                    pthread_mutex_unlock(&engine_mutex);
                    peak = 0;
                }
            }
        }
        if (have_out) {
            for (int i = 0; i < PASS_FRAMES; i++) {
                uint64_t slot = (ring_written + i) % RING;
                float left = mix[2 * i];
                float right = mix[2 * i + 1];
                ring[2 * slot] = left > 1 ? 1 : left < -1 ? -1 : left;
                ring[2 * slot + 1] = right > 1 ? 1 : right < -1 ? -1 : right;
            }
            ring_written += PASS_FRAMES;
        }

        pthread_mutex_lock(&engine_mutex);
        engine->in_pass = 0;
        pthread_cond_broadcast(&pass_finished);
        pthread_mutex_unlock(&engine_mutex);
    }
    return NULL;
}

// ---------------- IXAudio2Voice (shared by all voice kinds) ----------------
// GetVoiceDetails(this, XAUDIO2_VOICE_DETAILS*): CreationFlags, InputChannels, InputSampleRate
static void m_GetChannelMask(CPU *c);
// the engine was made by XAudio2Create (2.8/2.9): XAUDIO2_VOICE_DETAILS has ActiveFlags after CreationFlags
static int version_2_9;
#define DETAILS_CREATION_FLAGS 0
#define DETAILS_INPUT_CHANNELS 4
#define DETAILS_INPUT_RATE 8
#define DETAILS29_ACTIVE_FLAGS 4
#define DETAILS29_INPUT_CHANNELS 8
#define DETAILS29_INPUT_RATE 12
static void v_GetVoiceDetails(CPU *c) {
    Voice *voice = THIS_V;
    if (version_2_9) {
        wr32(A1 + DETAILS_CREATION_FLAGS, voice->flags);
        wr32(A1 + DETAILS29_ACTIVE_FLAGS, voice->flags);
        wr32(A1 + DETAILS29_INPUT_CHANNELS, voice->channels);
        wr32(A1 + DETAILS29_INPUT_RATE, voice->rate);
    } else {
        wr32(A1 + DETAILS_CREATION_FLAGS, voice->flags);
        wr32(A1 + DETAILS_INPUT_CHANNELS, voice->channels);
        wr32(A1 + DETAILS_INPUT_RATE, voice->rate);
    }
}
static void v_SetOutputVoices(CPU *c) {
    pthread_mutex_lock(&engine_mutex);
    parse_sends(THIS_V, A1);
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
static void v_SetEffectChain(CPU *c) {
    pthread_mutex_lock(&engine_mutex);
    parse_chain(THIS_V, A1);
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
// EnableEffect / DisableEffect(this, index, opset); GetEffectState(this, index, BOOL *on)
static void v_EnableEffect(CPU *c) {
    Voice *voice = THIS_V;
    if ((uint32_t)A1 >= (uint32_t)voice->fx_count) {
        RET(E_INVALIDARG);
        return;
    }
    voice->fx[A1].enabled = 1;
    RET(S_OK);
}
static void v_DisableEffect(CPU *c) {
    Voice *voice = THIS_V;
    if ((uint32_t)A1 >= (uint32_t)voice->fx_count) {
        RET(E_INVALIDARG);
        return;
    }
    voice->fx[A1].enabled = 0;
    RET(S_OK);
}
static void v_GetEffectState(CPU *c) {
    Voice *voice = THIS_V;
    if (A2)
        wr32(A2, (uint32_t)A1 < (uint32_t)voice->fx_count && voice->fx[A1].enabled);
}
// effect parameters, through a voice or the effect itself
static void fx_set_params(Xapo *xapo, uint64_t params, uint32_t size) {
    if (!xapo || !params || xapo->kind != FX_REVERB || size < REVERB_PARAMS_SIZE)
        return;
    pthread_mutex_lock(&engine_mutex);
    if (!xapo->reverb)
        xapo->reverb = xreverb_new(OUT_RATE);
    if (xapo->reverb)
        xreverb_set(xapo->reverb, PTR(params));
    pthread_mutex_unlock(&engine_mutex);
    if (fx_trace()) {
        static int logged;
        if (logged++ < 12)
            rt_log("[xaudio2] reverb %p: wet %.0f%%, reflections %u ms, delay %u ms, decay %.2f s, density %.0f%%, "
                   "room %.0f ft, reflections %.1f dB, reverb %.1f dB\n",
                   (void *)xapo, rdf(params + REVERB_WET_DRY_MIX), rd32(params + REVERB_REFLECTIONS_DELAY),
                   rd8(params + REVERB_REVERB_DELAY), rdf(params + REVERB_DECAY_TIME), rdf(params + REVERB_DENSITY),
                   rdf(params + REVERB_ROOM_SIZE), rdf(params + REVERB_REFLECTIONS_GAIN),
                   rdf(params + REVERB_REVERB_GAIN));
    }
}
// XAUDIO2FX_VOLUMEMETER_LEVELS (packed): pPeakLevels +0, pRMSLevels +8, ChannelCount +16. A meter reports the peak
// and RMS of each channel since it was last read (zeros for channels it hasn't seen), then starts again.
#define METER_PEAK_LEVELS 0
#define METER_RMS_LEVELS 8
#define METER_CHANNEL_COUNT 16
#define METER_LEVELS_SIZE 20
static void fx_get_params(Xapo *xapo, uint64_t params, uint32_t size) {
    if (!xapo || !params)
        return;
    if (xapo->kind == FX_REVERB) {
        uint8_t reverb_params[REVERB_PARAMS_SIZE] = { 0 };
        pthread_mutex_lock(&engine_mutex);
        if (xapo->reverb)
            xreverb_get(xapo->reverb, reverb_params);
        pthread_mutex_unlock(&engine_mutex);
        memcpy(PTR(params), reverb_params, size < REVERB_PARAMS_SIZE ? size : REVERB_PARAMS_SIZE);
    } else if (size >= METER_LEVELS_SIZE) {
        uint64_t peak = rd64(params + METER_PEAK_LEVELS);
        uint64_t rms = rd64(params + METER_RMS_LEVELS);
        uint32_t channels = rd32(params + METER_CHANNEL_COUNT);
        float peaks[8] = { 0 };
        float rms_levels[8] = { 0 };
        pthread_mutex_lock(&engine_mutex);
        for (uint32_t i = 0; i < xapo->meter_channels; i++) {
            peaks[i] = xapo->meter_peak[i];
            rms_levels[i] = xapo->meter_frames ? (float)sqrt(xapo->meter_sum_squares[i] / xapo->meter_frames) : 0;
            xapo->meter_peak[i] = 0;
            xapo->meter_sum_squares[i] = 0;
        }
        xapo->meter_frames = 0;
        pthread_mutex_unlock(&engine_mutex);
        for (uint32_t i = 0; i < channels && i < 64; i++) {
            if (peak)
                wrf(peak + 4ull * i, i < 8 ? peaks[i] : 0);
            if (rms)
                wrf(rms + 4ull * i, i < 8 ? rms_levels[i] : 0);
        }
    }
}
// SetEffectParameters(this, index, params, size, opset) / GetEffectParameters(this, index, params, size)
static void v_SetEffectParameters(CPU *c) {
    Voice *voice = THIS_V;
    if ((uint32_t)A1 >= (uint32_t)voice->fx_count) {
        RET(E_INVALIDARG);
        return;
    }
    fx_set_params(voice->fx[A1].ours, A2, (uint32_t)A3);
    RET(S_OK);
}
static void v_GetEffectParameters(CPU *c) {
    Voice *voice = THIS_V;
    if ((uint32_t)A1 >= (uint32_t)voice->fx_count) {
        RET(E_INVALIDARG);
        return;
    }
    fx_get_params(voice->fx[A1].ours, A2, (uint32_t)A3);
    RET(S_OK);
}
// XAUDIO2_FILTER_PARAMETERS: Type, Frequency, OneOverQ (12 bytes)
static void v_SetFilterParameters(CPU *c) {
    if (A1)
        memcpy(THIS_V->filter, PTR(A1), 12);
    RET(S_OK);
}
static void v_GetFilterParameters(CPU *c) {
    if (A1)
        memcpy(PTR(A1), THIS_V->filter, 12);
}
static void v_SetOutputFilterParameters(CPU *c) {
    RET(S_OK);
}
static void v_GetOutputFilterParameters(CPU *c) {
    if (A2)
        memcpy(PTR(A2), THIS_V->filter, 12);
}
static void v_SetVolume(CPU *c) {
    if (fx_trace() && AF(1) != THIS_V->volume) {
        static int logged;
        if (logged++ < 100)
            rt_log("[xaudio2] SetVolume(voice %p, %.3f)\n", (void *)THIS_V, AF(1));
    }
    THIS_V->volume = AF(1);
    RET(S_OK);
}
static void v_GetVolume(CPU *c) {
    if (A1)
        wrf(A1, THIS_V->volume);
}
// SetChannelVolumes(this, channels, const float *volumes, op) / GetChannelVolumes(this, channels, float *volumes)
static void v_SetChannelVolumes(CPU *c) {
    Voice *voice = THIS_V;
    for (uint32_t i = 0; i < (uint32_t)A1 && i < 8; i++)
        voice->channel_volumes[i] = rdf(A2 + 4ull * i);
    if (fx_trace()) {
        static int logged;
        if (logged++ < 100)
            rt_log("[xaudio2] SetChannelVolumes(voice %p, %u ch: %.3f %.3f) after %.2f s\n", (void *)voice,
                   (uint32_t)A1, voice->channel_volumes[0], voice->channel_volumes[1],
                   voice->played / (double)OUT_RATE);
    }
    RET(S_OK);
}
static void v_GetChannelVolumes(CPU *c) {
    Voice *voice = THIS_V;
    for (uint32_t i = 0; i < (uint32_t)A1; i++)
        wrf(A2 + 4ull * i, i < 8 ? voice->channel_volumes[i] : 1);
}
// SetOutputMatrix(this, dest, srcCh, dstCh, const float *levels, op) / GetOutputMatrix(this, dest, srcCh, dstCh, float
// *levels)
static void v_SetOutputMatrix(CPU *c) {
    Voice *voice = THIS_V;
    uint32_t in_channels = (uint32_t)A2;
    uint32_t out_channels = (uint32_t)A3;
    if (in_channels * out_channels > 64 || !AN(4)) {
        RET(E_INVALIDARG);
        return;
    }
    pthread_mutex_lock(&engine_mutex);
    int output = send_index(voice, (Voice *)PTR(A1));
    if (output >= 0) {
        memcpy(voice->send_matrix[output], PTR(AN(4)), 4ull * in_channels * out_channels);
        voice->send_matrix_inputs[output] = in_channels;
        voice->send_matrix_outputs[output] = out_channels;
        voice->send_matrix_set[output] = 1;
    }
    if (fx_trace()) {
        static int logged;
        if (logged++ < 100) {
            const float *levels = PTR(AN(4));
            rt_log("[xaudio2] SetOutputMatrix(voice %p -> %p, %ux%u, output %d): %.3f %.3f %.3f %.3f\n", (void *)voice,
                   PTR(A1), in_channels, out_channels, output, levels[0],
                   in_channels * out_channels > 1 ? levels[1] : 0, in_channels * out_channels > 2 ? levels[2] : 0,
                   in_channels * out_channels > 3 ? levels[3] : 0);
        }
    }
    pthread_mutex_unlock(&engine_mutex);
    RET(output >= 0 ? S_OK : E_INVALIDARG);
}
static void v_GetOutputMatrix(CPU *c) {
    Voice *voice = THIS_V;
    uint32_t in_channels = (uint32_t)A2;
    uint32_t out_channels = (uint32_t)A3;
    uint64_t out = AN(4);
    pthread_mutex_lock(&engine_mutex);
    int output = send_index(voice, (Voice *)PTR(A1));
    float gains[64];
    if (output >= 0 && voice->send_matrix_set[output] && voice->send_matrix_inputs[output] == in_channels &&
        voice->send_matrix_outputs[output] == out_channels)
        memcpy(gains, voice->send_matrix[output], 4ull * in_channels * out_channels);
    else if (in_channels * out_channels <= 64)
        default_matrix(in_channels, out_channels, gains);
    pthread_mutex_unlock(&engine_mutex);
    for (uint32_t k = 0; k < in_channels * out_channels && k < 64; k++)
        wrf(out + 4ull * k, gains[k]);
}
static void v_DestroyVoice(CPU *c) {
    Voice *voice = THIS_V;
    pthread_mutex_lock(&engine_mutex);
    voice->dead = 1;
    for (Voice **link = &g_engine->voices; *link; link = &(*link)->next)
        if (*link == voice) {
            *link = voice->next;
            break;
        }
    if (g_engine->master == voice)
        g_engine->master = NULL;
    while (g_engine->in_pass && !on_audio_thread)
        pthread_cond_wait(&pass_finished, &engine_mutex);   // the pass may still hold it
    pthread_mutex_unlock(&engine_mutex);
    if (!on_audio_thread)
        free(voice);   // from a callback (not allowed by XAudio2) it is leaked rather than freed under the pass
}

// ---------------- IXAudio2SourceVoice ----------------
static void s_Start(CPU *c) {
    pthread_mutex_lock(&engine_mutex);
    THIS_V->started = 1;
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
static void s_Stop(CPU *c) {
    pthread_mutex_lock(&engine_mutex);
    THIS_V->started = 0;
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
// SubmitSourceBuffer(this, const XAUDIO2_BUFFER*, const XAUDIO2_BUFFER_WMA*)
// XAUDIO2_BUFFER: Flags +0, AudioBytes +4, pAudioData +8, PlayBegin +16, PlayLength +20, LoopBegin +24,
// LoopLength +28, LoopCount +32, pContext +36
#define BUFFER_FLAGS 0
#define BUFFER_AUDIO_BYTES 4
#define BUFFER_AUDIO_DATA 8
#define BUFFER_PLAY_BEGIN 16
#define BUFFER_PLAY_LENGTH 20
#define BUFFER_LOOP_BEGIN 24
#define BUFFER_LOOP_LENGTH 28
#define BUFFER_LOOP_COUNT 32
#define BUFFER_CONTEXT 36
static void s_SubmitSourceBuffer(CPU *c) {
    Voice *voice = THIS_V;
    uint64_t guest_buffer = A1;
    if (!guest_buffer) {
        RET(E_INVALIDARG);
        return;
    }
    Buf buffer = {
        rd32(guest_buffer + BUFFER_FLAGS),       rd32(guest_buffer + BUFFER_AUDIO_BYTES),
        rd64(guest_buffer + BUFFER_AUDIO_DATA),  rd32(guest_buffer + BUFFER_PLAY_BEGIN),
        rd32(guest_buffer + BUFFER_PLAY_LENGTH), rd32(guest_buffer + BUFFER_LOOP_BEGIN),
        rd32(guest_buffer + BUFFER_LOOP_LENGTH), rd32(guest_buffer + BUFFER_LOOP_COUNT),
        rd64(guest_buffer + BUFFER_CONTEXT),     0,
    };
    buffer.samples = buf_samples(voice, buffer.bytes, A2);
    if (buffer.play_begin > buffer.samples)
        buffer.play_begin = (uint32_t)buffer.samples;
    if (play_end(&buffer) > buffer.samples && buffer.samples)
        buffer.play_len = (uint32_t)(buffer.samples - buffer.play_begin);
    pthread_mutex_lock(&engine_mutex);
    uint32_t result = S_OK;
    if (voice->queued == MAX_QUEUED)
        result = XAUDIO2_E_INVALID_CALL;
    else
        voice->queue[voice->queued++] = buffer;
    pthread_mutex_unlock(&engine_mutex);
    RET(result);
}
// pending buffers are dropped; their OnBufferEnd comes on the next pass, as on Windows
static void s_FlushSourceBuffers(CPU *c) {
    Voice *voice = THIS_V;
    pthread_mutex_lock(&engine_mutex);
    int keep = voice->current_started && voice->started ? 1 : 0;
    for (int i = keep; i < voice->queued && voice->flushed_count < MAX_QUEUED; i++)
        voice->flushed_contexts[voice->flushed_count++] = voice->queue[i].context;
    voice->queued = keep;
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
static void s_Discontinuity(CPU *c) {
    RET(S_OK);
}
static void s_ExitLoop(CPU *c) {
    pthread_mutex_lock(&engine_mutex);
    THIS_V->loops_left = 0;
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
// GetState(this, XAUDIO2_VOICE_STATE*): pCurrentBufferContext +0, BuffersQueued +8, SamplesPlayed +12
#define STATE_CURRENT_CONTEXT 0
#define STATE_BUFFERS_QUEUED 8
#define STATE_SAMPLES_PLAYED 12
static void s_GetState(CPU *c) {
    Voice *voice = THIS_V;
    pthread_mutex_lock(&engine_mutex);
    wr64(A1 + STATE_CURRENT_CONTEXT, voice->queued ? voice->queue[0].context : 0);
    wr32(A1 + STATE_BUFFERS_QUEUED, (uint32_t)voice->queued);
    wr64(A1 + STATE_SAMPLES_PLAYED, voice->played);
    pthread_mutex_unlock(&engine_mutex);
}
static void s_SetFrequencyRatio(CPU *c) {
    Voice *voice = THIS_V;
    float ratio = AF(1);
    if (ratio < 1.0f / 1024)
        ratio = 1.0f / 1024;
    if (ratio > voice->max_ratio)
        ratio = voice->max_ratio;
    voice->ratio = ratio;
    RET(S_OK);
}
static void s_GetFrequencyRatio(CPU *c) {
    if (A1)
        wrf(A1, THIS_V->ratio);
}
static void s_SetSourceSampleRate(CPU *c) {
    Voice *voice = THIS_V;
    if (voice->queued) {
        RET(XAUDIO2_E_INVALID_CALL);
        return;
    }
    voice->rate = (uint32_t)A1;
    RET(S_OK);
}

// ---------------- IXAudio2 ----------------
#define IID_IXAUDIO2_DATA1 0x8BCF1F58u
static void e_QueryInterface(CPU *c) {
    // IID_IXAudio2 (2.7) {8BCF1F58-9FE7-4583-8AC6-E2ADC465C8BB}; IUnknown {00000000-0000-0000-C000-000000000046}
    uint32_t iid_data1 = rd32(A1);
    if (iid_data1 == IID_IXAUDIO2_DATA1 || iid_data1 == 0 || version_2_9) {
        THIS_E->refs++;
        wr64(A2, A0);
        RET(S_OK);
        return;
    }
    wr64(A2, 0);
    RET(E_NOINTERFACE);
}
static void e_AddRef(CPU *c) {
    RET((uint32_t)++THIS_E->refs);
}
static void e_Release(CPU *c) {
    Engine *engine = THIS_E;
    int refs = --engine->refs;
    if (refs == 0) {
        pthread_mutex_lock(&engine_mutex);
        engine->running = 0;
        pthread_mutex_unlock(&engine_mutex);
        rt_log("[xaudio2] engine released\n");
    }
    RET((uint32_t)(refs > 0 ? refs : 0));
}
static void e_GetDeviceCount(CPU *c) {
    wr32(A1, 1);
    RET(S_OK);
}
// XAUDIO2_DEVICE_DETAILS: DeviceID[256] +0, DisplayName[256] +512, Role +1024, WAVEFORMATEXTENSIBLE OutputFormat +1028
#define DEVICE_ID 0
#define DEVICE_DISPLAY_NAME 512
#define DEVICE_ROLE 1024
#define DEVICE_OUTPUT_FORMAT 1028
#define DEVICE_DETAILS_SIZE 1068
#define GLOBAL_DEFAULT_DEVICE 0xF
static void e_GetDeviceDetails(CPU *c) {
    if ((uint32_t)A1 != 0) {
        RET(E_INVALIDARG);
        return;
    }
    uint64_t details = A2;
    memset(PTR(details), 0, DEVICE_DETAILS_SIZE);
    const char *id = "macOS-default-output";
    const char *name = "macOS Audio Output";
    for (int i = 0; id[i]; i++)
        wr16(details + DEVICE_ID + 2ull * i, (uint16_t)id[i]);
    for (int i = 0; name[i]; i++)
        wr16(details + DEVICE_DISPLAY_NAME + 2ull * i, (uint16_t)name[i]);
    wr32(details + DEVICE_ROLE, GLOBAL_DEFAULT_DEVICE);
    uint64_t format = details + DEVICE_OUTPUT_FORMAT;   // 48 kHz stereo float, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
    wr16(format + WAVEFORMAT_TAG, WAVE_FORMAT_EXTENSIBLE);
    wr16(format + WAVEFORMAT_CHANNELS, 2);
    wr32(format + WAVEFORMAT_RATE, 48000);
    wr32(format + WAVEFORMAT_BYTE_RATE, 48000 * 8);
    wr16(format + WAVEFORMAT_BLOCK_ALIGN, 8);
    wr16(format + WAVEFORMAT_BITS, 32);
    wr16(format + WAVEFORMAT_EXTRA_SIZE, WAVEFORMATEXTENSIBLE_EXTRA);
    wr16(format + WAVEFORMAT_VALID_BITS, 32);
    wr32(format + WAVEFORMAT_CHANNEL_MASK, KSAUDIO_SPEAKER_STEREO);
    static const uint8_t subtype[16] = { 3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
    memcpy(PTR(format + WAVEFORMAT_SUBFORMAT), subtype, 16);
    RET(S_OK);
}
static void e_Initialize(CPU *c) {
    RET(S_OK);
}
static void e_RegisterForCallbacks(CPU *c) {
    Engine *engine = THIS_E;
    pthread_mutex_lock(&engine_mutex);
    if (engine->callback_count < 8)
        engine->callbacks[engine->callback_count++] = A1;
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
static void e_UnregisterForCallbacks(CPU *c) {
    Engine *engine = THIS_E;
    pthread_mutex_lock(&engine_mutex);
    for (int i = 0; i < engine->callback_count; i++)
        if (engine->callbacks[i] == A1) {
            engine->callbacks[i] = engine->callbacks[--engine->callback_count];
            break;
        }
    pthread_mutex_unlock(&engine_mutex);
}
static Voice *new_voice(Engine *engine, int kind, uint32_t channels, uint32_t rate, uint32_t flags) {
    Voice *voice = calloc(1, sizeof *voice);
    voice->vtbl = G(kind == V_SOURCE ? source_vtable : voice_vtable);
    voice->kind = kind;
    voice->channels = channels;
    voice->rate = rate;
    voice->flags = flags;
    voice->volume = 1;
    voice->ratio = 1;
    voice->max_ratio = 2;
    voice->send_count = 1;
    voice->sends[0] = NULL;
    for (int i = 0; i < 8; i++)
        voice->channel_volumes[i] = 1;
    pthread_mutex_lock(&engine_mutex);
    voice->next = engine->voices;
    engine->voices = voice;
    pthread_mutex_unlock(&engine_mutex);
    return voice;
}
// CreateSourceVoice(this, **voice, const WAVEFORMATEX*, flags, float maxRatio, callback, sends, effects)
// WAVEFORMATEX: wFormatTag +0, nChannels +2, nSamplesPerSec +4, nAvgBytesPerSec +8, nBlockAlign +12, wBitsPerSample
// +14, cbSize +16
static void e_CreateSourceVoice(CPU *c) {
    // read now: parse_chain calls into the game (AddRef), which reuses this CPU's registers
    uint64_t format = A2;
    uint64_t out = A1;
    if (!format || !out) {
        RET(E_INVALIDARG);
        return;
    }
    Voice *voice =
        new_voice(THIS_E, V_SOURCE, rd16(format + WAVEFORMAT_CHANNELS), rd32(format + WAVEFORMAT_RATE), (uint32_t)A3);
    voice->format = rd16(format + WAVEFORMAT_TAG);
    voice->avg_bytes = rd32(format + WAVEFORMAT_BYTE_RATE);
    voice->block_align = rd16(format + WAVEFORMAT_BLOCK_ALIGN);
    if (voice->format == WAVE_FORMAT_ADPCM && rd16(format + WAVEFORMAT_EXTRA_SIZE) >= 2)
        voice->samples_per_block = rd16(format + ADPCMWAVEFORMAT_SAMPLES_PER_BLOCK);
    if (voice->format == WAVE_FORMAT_EXTENSIBLE && rd16(format + WAVEFORMAT_EXTRA_SIZE) >= WAVEFORMATEXTENSIBLE_EXTRA)
        // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
        voice->float_ext = rd8(format + WAVEFORMAT_SUBFORMAT) == WAVE_FORMAT_IEEE_FLOAT;
    float max_ratio = rdf(c->rsp + 8 + 8 * 4);
    voice->max_ratio = max_ratio >= 1 ? max_ratio : 2;
    voice->callback = AN(5);
    uint64_t sends = AN(6);
    uint64_t chain = AN(7);
    pthread_mutex_lock(&engine_mutex);
    parse_sends(voice, sends);
    parse_chain(voice, chain);
    pthread_mutex_unlock(&engine_mutex);
    wr64(out, G(voice));
    static int logged;
    if (logged++ < 8)
        rt_log("[xaudio2] source voice: format 0x%x, %u ch, %u Hz, block %u%s\n", voice->format, voice->channels,
               voice->rate, voice->block_align, voice->callback ? ", callback" : "");
    RET(S_OK);
}
// CreateSubmixVoice(this, **voice, channels, rate, flags, stage, sends, effects)
static void e_CreateSubmixVoice(CPU *c) {
    // read now: parse_chain calls into the game (see above)
    uint64_t out = A1;
    uint64_t sends = AN(6);
    uint64_t chain = AN(7);
    if (!out || !(uint32_t)A2 || (uint32_t)A2 > 8) {
        RET(E_INVALIDARG);
        return;
    }
    Voice *voice = new_voice(THIS_E, V_SUBMIX, (uint32_t)A2, (uint32_t)A3, (uint32_t)AN(4));
    pthread_mutex_lock(&engine_mutex);
    voice->stage = (uint32_t)AN(5);
    voice->bus = calloc((size_t)PASS_FRAMES * voice->channels, sizeof(float));
    parse_sends(voice, sends);
    parse_chain(voice, chain);
    pthread_mutex_unlock(&engine_mutex);
    static int logged;
    if (logged++ < 16)
        rt_log("[xaudio2] submix voice: %u ch, %u Hz, stage %u, %d output(s), %d effect(s)\n", voice->channels,
               voice->rate, voice->stage, voice->send_count, voice->fx_count);
    wr64(out, G(voice));
    RET(S_OK);
}
// CreateMasteringVoice(this, **voice, channels, rate, flags, deviceIndex, effects): 0 means the device default
static void e_CreateMasteringVoice(CPU *c) {
    Engine *engine = THIS_E;
    if (!A1) {
        RET(E_INVALIDARG);
        return;
    }
    uint32_t channels = (uint32_t)A2 ? (uint32_t)A2 : 2;
    uint32_t rate = (uint32_t)A3 ? (uint32_t)A3 : 48000;
    Voice *voice = new_voice(engine, V_MASTER, channels, rate, (uint32_t)AN(4));
    engine->master = voice;
    if (version_2_9)
        voice->vtbl = G(master29_vtable);
    if (rt_game.mastering_voice_starts_engine) {
        pthread_mutex_lock(&engine_mutex);
        engine->running = 1;
        pthread_mutex_unlock(&engine_mutex);
    }
    wr64(A1, G(voice));
    rt_log("[xaudio2] mastering voice: %u ch, %u Hz\n", channels, rate);
    RET(S_OK);
}
static void e_StartEngine(CPU *c) {
    pthread_mutex_lock(&engine_mutex);
    THIS_E->running = 1;
    pthread_mutex_unlock(&engine_mutex);
    RET(S_OK);
}
static void e_StopEngine(CPU *c) {
    pthread_mutex_lock(&engine_mutex);
    THIS_E->running = 0;
    pthread_mutex_unlock(&engine_mutex);
}
static void e_CommitChanges(CPU *c) {
    if (fx_trace()) {
        static int logged;
        if (logged++ < 100)
            rt_log("[xaudio2] CommitChanges(%u)\n", (uint32_t)A1);
    }
    RET(S_OK);
}
// XAUDIO2_PERFORMANCE_DATA (2.7, packed: 2 x UINT64 + 11 x UINT32 = 60 bytes): only the voice counts and latency are
// meaningful
#define PERF_DATA_SIZE 60
#define PERF_CURRENT_LATENCY 28
#define PERF_ACTIVE_SOURCE_VOICES 36
#define PERF_TOTAL_SOURCE_VOICES 40
#define PERF_ACTIVE_SUBMIX_VOICES 44
static void e_GetPerformanceData(CPU *c) {
    uint64_t data = A1;
    memset(PTR(data), 0, PERF_DATA_SIZE);
    uint32_t sources = 0;
    uint32_t active = 0;
    uint32_t submixes = 0;
    pthread_mutex_lock(&engine_mutex);
    for (Voice *voice = THIS_E->voices; voice; voice = voice->next) {
        if (voice->kind == V_SOURCE) {
            sources++;
            active += voice->started;
        } else if (voice->kind == V_SUBMIX)
            submixes++;
    }
    pthread_mutex_unlock(&engine_mutex);
    wr32(data + PERF_CURRENT_LATENCY, 480);
    wr32(data + PERF_ACTIVE_SOURCE_VOICES, active);
    wr32(data + PERF_TOTAL_SOURCE_VOICES, sources);
    wr32(data + PERF_ACTIVE_SUBMIX_VOICES, submixes);
}
static void e_SetDebugConfiguration(CPU *c) {
}

// ---------------- creation ----------------
static void build_vtables(void) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&engine_mutex, &attributes);
    static const gfn engine_methods[16] = { e_QueryInterface,
                                            e_AddRef,
                                            e_Release,
                                            e_GetDeviceCount,
                                            e_GetDeviceDetails,
                                            e_Initialize,
                                            e_RegisterForCallbacks,
                                            e_UnregisterForCallbacks,
                                            e_CreateSourceVoice,
                                            e_CreateSubmixVoice,
                                            e_CreateMasteringVoice,
                                            e_StartEngine,
                                            e_StopEngine,
                                            e_CommitChanges,
                                            e_GetPerformanceData,
                                            e_SetDebugConfiguration };
    static const gfn voice_methods[19] = { v_GetVoiceDetails,
                                           v_SetOutputVoices,
                                           v_SetEffectChain,
                                           v_EnableEffect,
                                           v_DisableEffect,
                                           v_GetEffectState,
                                           v_SetEffectParameters,
                                           v_GetEffectParameters,
                                           v_SetFilterParameters,
                                           v_GetFilterParameters,
                                           v_SetOutputFilterParameters,
                                           v_GetOutputFilterParameters,
                                           v_SetVolume,
                                           v_GetVolume,
                                           v_SetChannelVolumes,
                                           v_GetChannelVolumes,
                                           v_SetOutputMatrix,
                                           v_GetOutputMatrix,
                                           v_DestroyVoice };
    static const gfn source_methods[10] = {
        s_Start,    s_Stop,     s_SubmitSourceBuffer, s_FlushSourceBuffers, s_Discontinuity,
        s_ExitLoop, s_GetState, s_SetFrequencyRatio,  s_GetFrequencyRatio,  s_SetSourceSampleRate
    };
    for (int i = 0; i < 16; i++)
        engine_vtable[i] = rt_host_fn(engine_methods[i], "IXAudio2 (2.7)");
    for (int i = 0; i < 19; i++) {
        source_vtable[i] = rt_host_fn(voice_methods[i], "IXAudio2Voice");
        voice_vtable[i] = source_vtable[i];
    }
    for (int i = 0; i < 10; i++)
        source_vtable[19 + i] = rt_host_fn(source_methods[i], "IXAudio2SourceVoice");
    // 2.8/2.9: IXAudio2 without GetDeviceCount, GetDeviceDetails and Initialize; the mastering voice has GetChannelMask
    for (int i = 0; i < 3; i++)
        engine29_vtable[i] = engine_vtable[i];
    for (int i = 3; i < 13; i++)
        engine29_vtable[i] = engine_vtable[i + 3];
    for (int i = 0; i < 19; i++)
        master29_vtable[i] = voice_vtable[i];
    master29_vtable[19] = rt_host_fn(m_GetChannelMask, "IXAudio2MasteringVoice");
}
// IXAudio2MasteringVoice::GetChannelMask (2.8 on)
static void m_GetChannelMask(CPU *c) {
    Voice *voice = THIS_V;
    if (A1)
        wr32(A1, voice->channels == 1 ? 0x4 : voice->channels == 6 ? 0x3F : voice->channels == 8 ? 0x63F : 0x3);
    RET(S_OK);
}
// ---------------- XAPO effects (xaudio2fx: AudioReverb, AudioVolumeMeter) ----------------
// The silent engine ignores effect chains, so an effect only has to be a well-behaved object: IUnknown, IXAPO and
// IXAPOParameters, passing audio through. Games create these and hand them to SetEffectChain.

static void x_QueryInterface(CPU *c) {
    wr64(A2, A0);
    ((Xapo *)PTR(A0))->refs++;
    RET(S_OK);
}
static void x_AddRef(CPU *c) {
    RET(++((Xapo *)PTR(A0))->refs);
}
static void x_Release(CPU *c) {   // kept: a voice may still name it
    Xapo *xapo = PTR(A0);
    RET(xapo->refs ? --xapo->refs : 0);
}
static void x_GetRegistrationProperties(CPU *c) {
    if (A1)
        wr64(A1, 0);
    RET(E_NOTIMPL);
}
static void x_IsFormatSupported(CPU *c) {
    if (A3)
        wr64(A3, 0);
    RET(S_OK);
}
static void x_Initialize(CPU *c) {
    RET(S_OK);
}
static void x_Nothing(CPU *c) {
}
static void x_LockForProcess(CPU *c) {
    RET(S_OK);
}
static void x_CalcFrames(CPU *c) {
    RET((uint32_t)A1);
}
static void x_SetParameters(CPU *c) {
    fx_set_params((Xapo *)PTR(A0), A1, (uint32_t)A2);
}
static void x_GetParameters(CPU *c) {
    fx_get_params((Xapo *)PTR(A0), A1, (uint32_t)A2);
}
static void build_xapo_vtable(void) {
    static const gfn methods[15] = { x_QueryInterface,
                                     x_AddRef,
                                     x_Release,
                                     x_GetRegistrationProperties,
                                     x_IsFormatSupported,
                                     x_IsFormatSupported,
                                     x_Initialize,
                                     x_Nothing /* Reset */,
                                     x_LockForProcess,
                                     x_Nothing /* UnlockForProcess */,
                                     x_Nothing /* Process */,
                                     x_CalcFrames,
                                     x_CalcFrames,
                                     x_SetParameters,
                                     x_GetParameters };
    for (int i = 0; i < 15; i++)
        xapo_vtable[i] = rt_host_fn(methods[i], "IXAPO (pass-through)");
}

// Called by CoCreateInstance. Returns REGDB_E_CLASSNOTREG for classes that are not XAudio2.
uint32_t xaudio2_cocreate(uint64_t clsid, uint64_t iid, uint64_t ppv) {
    uint32_t clsid_data1 = rd32(clsid);
    // 2.7 effects: AudioReverb {6A93130E-...} (+ _Debug {C4F82DD4-...}), AudioVolumeMeter {CAC1105F-...} (+ _Debug
    // {2D9A0F9C-...})
    if (clsid_data1 == 0x6A93130Eu || clsid_data1 == 0xC4F82DD4u || clsid_data1 == 0xCAC1105Fu ||
        clsid_data1 == 0x2D9A0F9Cu) {
        static pthread_once_t xapo_vtable_once = PTHREAD_ONCE_INIT;
        pthread_once(&xapo_vtable_once, build_xapo_vtable);
        Xapo *xapo = calloc(1, sizeof *xapo);
        xapo->vtbl = G(xapo_vtable);
        xapo->refs = 1;
        xapo->kind = (clsid_data1 == 0x6A93130Eu || clsid_data1 == 0xC4F82DD4u) ? FX_REVERB : FX_METER;
        wr64(ppv, G(xapo));
        return S_OK;
    }
    // CLSID_XAudio2 (2.7) {5A508685-...}, CLSID_XAudio2_Debug (2.7) {DB05EA35-...}
    if (clsid_data1 != 0x5A508685u && clsid_data1 != 0xDB05EA35u)
        return REGDB_E_CLASSNOTREG;
    pthread_once(&vtables_once, build_vtables);
    if (!g_engine) {
        Engine *engine = calloc(1, sizeof *engine);
        engine->vtbl = G(engine_vtable);
        engine->running = 1;
        engine->cpu = cpu_new(1u << 20);
        pthread_create(&engine->thread, NULL, audio_main, engine);
        g_engine = engine;
        rt_log("[xaudio2] engine created (2.7)\n");
    }
    static int released_before;
    if (g_engine->refs == 0 && released_before++) {
        // The previous instance was fully released: hand out a fresh one, as XAudio2Create would. Its voices die with
        // it (unlinked, not freed: the guest may still hold stale pointers), and a new engine starts out running.
        pthread_mutex_lock(&engine_mutex);
        while (g_engine->in_pass)
            pthread_cond_wait(&pass_finished, &engine_mutex);
        for (Voice *voice = g_engine->voices; voice; voice = voice->next)
            voice->dead = 1;
        g_engine->voices = NULL;
        g_engine->master = NULL;
        g_engine->callback_count = 0;
        g_engine->running = 1;
        pthread_mutex_unlock(&engine_mutex);
        rt_log("[xaudio2] engine re-created (2.7)\n");
    }
    g_engine->refs++;
    wr64(ppv, G(g_engine));
    return S_OK;
}

// ---------------- XAudio2 2.8/2.9: the flat API of xaudio2_9.dll / xaudio2_9redist.dll ----------------
// HRESULT XAudio2Create(IXAudio2 **, UINT32 Flags, XAUDIO2_PROCESSOR): the same engine behind the later interface.
void I_xaudio2_9_dll_XAudio2Create(CPU *c) {
    uint64_t out = A0;
    if (!out) {
        RET(E_INVALIDARG);
        return;
    }
    pthread_once(&vtables_once, build_vtables);
    version_2_9 = 1;
    if (!g_engine) {
        Engine *engine = calloc(1, sizeof *engine);
        engine->vtbl = G(engine29_vtable);
        engine->running = 1;
        engine->cpu = cpu_new(1u << 20);
        pthread_create(&engine->thread, NULL, audio_main, engine);
        g_engine = engine;
        rt_log("[xaudio2] engine created (2.9)\n");
    } else if (g_engine->refs == 0) {
        pthread_mutex_lock(&engine_mutex);
        while (g_engine->in_pass)
            pthread_cond_wait(&pass_finished, &engine_mutex);
        for (Voice *voice = g_engine->voices; voice; voice = voice->next)
            voice->dead = 1;
        g_engine->voices = NULL;
        g_engine->master = NULL;
        g_engine->callback_count = 0;
        g_engine->running = 1;
        pthread_mutex_unlock(&engine_mutex);
        rt_log("[xaudio2] engine re-created (2.9)\n");
    }
    g_engine->refs++;
    wr64(out, G(g_engine));
    RET(S_OK);
}
static void new_xapo(CPU *c, int kind) {
    static pthread_once_t xapo_vtable_once = PTHREAD_ONCE_INIT;
    pthread_once(&xapo_vtable_once, build_xapo_vtable);
    Xapo *xapo = calloc(1, sizeof *xapo);
    xapo->vtbl = G(xapo_vtable);
    xapo->refs = 1;
    xapo->kind = kind;
    wr64(A0, G(xapo));
    RET(S_OK);
}
void I_xaudio2_9_dll_CreateAudioReverb(CPU *c) {
    new_xapo(c, FX_REVERB);
}
void I_xaudio2_9_dll_CreateAudioVolumeMeter(CPU *c) {
    new_xapo(c, FX_METER);
}
void I_xaudio2_9_dll_X3DAudioInitialize(CPU *c) {
    RET(S_OK);
}
