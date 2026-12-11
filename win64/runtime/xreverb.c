// The XAudio2 reverb effect (xaudio2fx: AudioReverb, XAUDIO2FX_REVERB_PARAMETERS), as used by xaudio2.c.
//
// Not Microsoft's algorithm, but one driven by the same parameters, so a game's presets (often converted from
// I3DL2 with ReverbConvertI3DL2ToNative) sound like rooms of the size and decay they describe:
//   - the room filter: a one-pole high shelf (RoomFilterFreq, RoomFilterHF) and an overall gain (RoomFilterMain);
//   - pre-delay: ReflectionsDelay to the early reflections, + ReverbDelay to the late field;
//   - early reflections: taps spread over a span set by RoomSize, alternating left / right, ReflectionsGain,
//     through an allpass whose strength is EarlyDiffusion;
//   - late field: series allpass diffusers (LateDiffusion, Density) feeding an 8-line feedback delay network with
//     Hadamard mixing; each line's gain gives an RT60 of DecayTime, and a lowpass in the loop makes high frequencies
//     die faster (HighEQGain, HighEQCutoff); a low shelf on the output (LowEQGain, LowEQCutoff); ReverbGain;
//   - WetDryMix: the share of reverb in the output, the rest being the input.
// Mono or stereo in; mono, stereo or more out (front pair, plus the rear pair at -3 dB for 5.1 / 7.1).
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// XAUDIO2FX_REVERB_PARAMETERS (52 bytes)
typedef struct {
    float WetDryMix;
    uint32_t ReflectionsDelay;
    uint8_t ReverbDelay;
    uint8_t RearDelay;
    uint8_t PositionLeft;
    uint8_t PositionRight;
    uint8_t PositionMatrixLeft;
    uint8_t PositionMatrixRight;
    uint8_t EarlyDiffusion;
    uint8_t LateDiffusion;
    uint8_t LowEQGain;
    uint8_t LowEQCutoff;
    uint8_t HighEQGain;
    uint8_t HighEQCutoff;
    float RoomFilterFreq;
    float RoomFilterMain;
    float RoomFilterHF;
    float ReflectionsGain;
    float ReverbGain;
    float DecayTime;
    float Density;
    float RoomSize;
} XReverbParams;
_Static_assert(sizeof(XReverbParams) == 52, "XAUDIO2FX_REVERB_PARAMETERS is 52 bytes");

#define LINE_COUNT 8
#define LINE_LEN 8192   // per FDN line (> 1.9x the longest base length at 48 kHz)
#define PREDELAY_LEN 32768   // pre-delay: 300 + 85 ms fits with room to spare at 48 kHz (the delay is clamped to it)
#define DIFFUSER_LEN 2048
#define DIFFUSER_COUNT 4
#define EARLY_TAP_COUNT 6

typedef struct {
    float *buffer;
    int length;
    int position;
    float gain;
} Allpass;
typedef struct XReverb {
    float rate;
    XReverbParams params;
    // derived from the parameters (delays and lengths in samples)
    int early_delay;
    int late_delay;
    int line_length[LINE_COUNT];
    int diffuser_length[DIFFUSER_COUNT];   // unused: the diffusers keep their own length
    int early_taps[EARLY_TAP_COUNT];
    float line_gain[LINE_COUNT];
    float damping;
    float room_coefficient;
    float room_hf_gain;
    float room_gain;
    float reflections_gain;
    float reverb_gain;
    float wet;
    float dry;
    float early_diffusion_gain;
    float late_diffusion_gain;
    float low_shelf_gain;
    float low_shelf_coefficient;
    // state
    float predelay[PREDELAY_LEN];
    int predelay_position;
    float line[LINE_COUNT][LINE_LEN];
    int line_position[LINE_COUNT];
    float line_lowpass[LINE_COUNT];
    float diffuser_buffers[DIFFUSER_COUNT][DIFFUSER_LEN];
    Allpass diffusers[DIFFUSER_COUNT];
    float early_diffuser_buffer[DIFFUSER_LEN];
    Allpass early_diffuser;
    float room_lowpass;
    float low_shelf_lowpass[2];
} XReverb;

static float db(float decibels) {
    return powf(10.0f, decibels / 20.0f);
}
static float flush(float value) {
    return fabsf(value) < 1e-15f ? 0.0f : value;
}
static float allpass(Allpass *filter, float x) {
    float delayed = filter->buffer[filter->position];
    float y = delayed - filter->gain * x;
    filter->buffer[filter->position] = flush(x + filter->gain * y);
    if (++filter->position >= filter->length)
        filter->position = 0;
    return y;
}

void xreverb_set(XReverb *reverb, const void *params) {
    memcpy(&reverb->params, params, sizeof reverb->params);
    const XReverbParams *reverb_params = &reverb->params;
    float sample_rate = reverb->rate;
    float size = fminf(fmaxf(reverb_params->RoomSize, 1.0f), 100.0f);
    float scale = 0.35f + 0.65f * size / 100.0f;   // small rooms: shorter lines, denser echoes
    // mutually prime-ish
    static const int line_base_lengths[LINE_COUNT] = { 1557, 1617, 1491, 1422, 1277, 1356, 1188, 1116 };
    float decay = fmaxf(reverb_params->DecayTime, 0.1f);
    for (int i = 0; i < LINE_COUNT; i++) {
        int length = (int)(line_base_lengths[i] * scale * sample_rate / 44100.0f);
        if (length < 16)
            length = 16;
        if (length > LINE_LEN - 1)
            length = LINE_LEN - 1;
        reverb->line_length[i] = length;
        reverb->line_gain[i] = powf(10.0f, -3.0f * (float)length / (decay * sample_rate));   // -60 dB after DecayTime
    }
    // high-frequency decay: HighEQGain 8 = as fast as the mids (no damping), 0 = much faster; cutoff 1-8 kHz
    float hf_damping_off = fminf(fmaxf(reverb_params->HighEQGain / 8.0f, 0.0f), 1.0f);
    float cutoff_hz = 1000.0f + 500.0f * fminf(reverb_params->HighEQCutoff, 14);
    reverb->damping = (1.0f - hf_damping_off) * expf(-2.0f * (float)M_PI * cutoff_hz / sample_rate);
    // input room filter: high shelf at RoomFilterFreq by RoomFilterHF dB, then RoomFilterMain dB
    reverb->room_coefficient =
        expf(-2.0f * (float)M_PI * fminf(fmaxf(reverb_params->RoomFilterFreq, 20.0f), 20000.0f) / sample_rate);
    reverb->room_hf_gain = db(fminf(reverb_params->RoomFilterHF, 0.0f));
    reverb->room_gain = db(fminf(reverb_params->RoomFilterMain, 0.0f));
    reverb->reflections_gain = db(fminf(reverb_params->ReflectionsGain, 20.0f));
    // 0.35 normalises the 8-line network's output
    reverb->reverb_gain = db(fminf(reverb_params->ReverbGain, 20.0f)) * 0.35f;
    float wet_share = fminf(fmaxf(reverb_params->WetDryMix, 0.0f), 100.0f) / 100.0f;
    reverb->wet = wet_share;
    reverb->dry = 1.0f - wet_share;
    // pre-delays
    float early_ms = fminf((float)reverb_params->ReflectionsDelay, 300.0f);
    float late_ms = early_ms + fminf((float)reverb_params->ReverbDelay, 85.0f);
    reverb->early_delay = (int)(early_ms * sample_rate / 1000.0f);
    reverb->late_delay = (int)(late_ms * sample_rate / 1000.0f);
    if (reverb->late_delay > PREDELAY_LEN - 1)
        reverb->late_delay = PREDELAY_LEN - 1;
    if (reverb->early_delay > reverb->late_delay)
        reverb->early_delay = reverb->late_delay;
    // early reflections spread over 5-40 ms with the room size
    static const float early_tap_fractions[EARLY_TAP_COUNT] = { 0.11f, 0.23f, 0.37f, 0.52f, 0.71f, 0.95f };
    float span = (5.0f + 35.0f * size / 100.0f) * sample_rate / 1000.0f;
    for (int i = 0; i < EARLY_TAP_COUNT; i++) {
        int tap = reverb->early_delay + (int)(early_tap_fractions[i] * span);
        reverb->early_taps[i] = tap < PREDELAY_LEN - 1 ? tap : PREDELAY_LEN - 1;
    }
    // diffusion (0-15) and density (0-100)
    float density = fminf(fmaxf(reverb_params->Density, 0.0f), 100.0f) / 100.0f;
    reverb->early_diffusion_gain = 0.6f * fminf(reverb_params->EarlyDiffusion, 15) / 15.0f;
    reverb->late_diffusion_gain = 0.7f * fminf(reverb_params->LateDiffusion, 15) / 15.0f * (0.4f + 0.6f * density);
    static const int diffuser_base_lengths[DIFFUSER_COUNT] = { 142, 107, 379, 277 };
    for (int i = 0; i < DIFFUSER_COUNT; i++) {
        int length = (int)(diffuser_base_lengths[i] * scale * sample_rate / 44100.0f);
        if (length < 8)
            length = 8;
        if (length > DIFFUSER_LEN - 1)
            length = DIFFUSER_LEN - 1;
        reverb->diffusers[i].length = length;
        reverb->diffusers[i].gain = reverb->late_diffusion_gain;
        if (reverb->diffusers[i].position >= length)
            reverb->diffusers[i].position = 0;
    }
    reverb->early_diffuser.length = (int)(225 * scale * sample_rate / 44100.0f);
    if (reverb->early_diffuser.length < 8)
        reverb->early_diffuser.length = 8;
    reverb->early_diffuser.gain = reverb->early_diffusion_gain;
    if (reverb->early_diffuser.position >= reverb->early_diffuser.length)
        reverb->early_diffuser.position = 0;
    // output low shelf: LowEQGain 8 = 0 dB (0-12 -> -8..+4 dB), cutoff 50-500 Hz
    reverb->low_shelf_gain = db((float)fminf(reverb_params->LowEQGain, 12) - 8.0f);
    reverb->low_shelf_coefficient =
        expf(-2.0f * (float)M_PI * (50.0f + 50.0f * fminf(reverb_params->LowEQCutoff, 9)) / sample_rate);
    for (int i = 0; i < LINE_COUNT; i++)
        if (reverb->line_position[i] >= reverb->line_length[i])
            reverb->line_position[i] = 0;
}

// XAUDIO2FX_REVERB_DEFAULT_* values
static const XReverbParams defaults = { 100.0f, 5, 5, 5,       6,    6,    27,   27,   8,    8,      8,
                                        4,      8, 4, 5000.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 100.0f, 100.0f };

XReverb *xreverb_new(float rate) {
    XReverb *reverb = calloc(1, sizeof *reverb);
    if (!reverb)
        return NULL;
    reverb->rate = rate > 0 ? rate : 48000.0f;
    for (int i = 0; i < DIFFUSER_COUNT; i++)
        reverb->diffusers[i].buffer = reverb->diffuser_buffers[i];
    reverb->early_diffuser.buffer = reverb->early_diffuser_buffer;
    xreverb_set(reverb, &defaults);
    return reverb;
}
void xreverb_free(XReverb *reverb) {
    free(reverb);
}
void xreverb_get(const XReverb *reverb, void *params) {
    memcpy(params, &reverb->params, sizeof reverb->params);
}

// `frames` frames: in (in_channels interleaved) -> out (out_channels interleaved, overwritten)
void xreverb_process(XReverb *reverb, const float *in, int in_channels, float *out, int out_channels, int frames) {
    const float inv_sqrt8 = 0.35355339f;
    for (int frame = 0; frame < frames; frame++) {
        // dry, as the output channels see it
        float dry_left;
        float dry_right;
        if (in_channels == 1) {
            dry_right = in[frame];
            dry_left = dry_right;
        } else {
            dry_left = in[(size_t)frame * in_channels];
            dry_right = in[(size_t)frame * in_channels + 1];
        }
        float x = in_channels == 1 ? in[frame] : 0.5f * (dry_left + dry_right);
        // room filter: one-pole split, the high band scaled
        reverb->room_lowpass = flush(x + reverb->room_coefficient * (reverb->room_lowpass - x));
        x = (reverb->room_lowpass + (x - reverb->room_lowpass) * reverb->room_hf_gain) * reverb->room_gain;
        // pre-delay line
        reverb->predelay[reverb->predelay_position] = x;
#define PRE(samples_ago) \
    reverb->predelay[(reverb->predelay_position - (samples_ago) + PREDELAY_LEN) & (PREDELAY_LEN - 1)]
        // early reflections, alternating sides
        float early_left = 0;
        float early_right = 0;
        for (int i = 0; i < EARLY_TAP_COUNT; i++) {
            float tap = PRE(reverb->early_taps[i]) * (1.0f - 0.1f * i);
            if (i & 1)
                early_right += tap;
            else
                early_left += tap;
        }
        float early_diffused = allpass(&reverb->early_diffuser, 0.5f * (early_left + early_right));
        early_left = (0.7f * early_left + 0.3f * early_diffused) * reverb->reflections_gain * 0.5f;
        early_right = (0.7f * early_right + 0.3f * early_diffused) * reverb->reflections_gain * 0.5f;
        // late field: diffusers, then the feedback network
        float late_in = PRE(reverb->late_delay);
        for (int i = 0; i < DIFFUSER_COUNT; i++)
            late_in = allpass(&reverb->diffusers[i], late_in);
#undef PRE
        reverb->predelay_position = (reverb->predelay_position + 1) & (PREDELAY_LEN - 1);
        float line_out[LINE_COUNT];
        for (int i = 0; i < LINE_COUNT; i++) {
            float delayed = reverb->line[i][reverb->line_position[i]];
            // the lowpass in the loop: high frequencies die faster
            reverb->line_lowpass[i] = flush(delayed + reverb->damping * (reverb->line_lowpass[i] - delayed));
            line_out[i] = reverb->line_lowpass[i] * reverb->line_gain[i];
        }
        // 8-point Hadamard (in place, butterflies)
        float mixed[LINE_COUNT];
        memcpy(mixed, line_out, sizeof mixed);
        for (int len = 1; len < LINE_COUNT; len <<= 1)
            for (int i = 0; i < LINE_COUNT; i += len << 1)
                for (int j = i; j < i + len; j++) {
                    float a = mixed[j];
                    float b = mixed[j + len];
                    mixed[j] = a + b;
                    mixed[j + len] = a - b;
                }
        for (int i = 0; i < LINE_COUNT; i++) {
            reverb->line[i][reverb->line_position[i]] = flush(mixed[i] * inv_sqrt8 + late_in);
            if (++reverb->line_position[i] >= reverb->line_length[i])
                reverb->line_position[i] = 0;
        }
        float late_left =
            (line_out[0] - line_out[2] + line_out[4] - line_out[6] + line_out[1] + line_out[5]) * reverb->reverb_gain;
        float late_right =
            (line_out[1] - line_out[3] + line_out[5] - line_out[7] + line_out[2] + line_out[6]) * reverb->reverb_gain;
        // output low shelf on the wet signal
        float wet_left = early_left + late_left;
        float wet_right = early_right + late_right;
        reverb->low_shelf_lowpass[0] =
            flush(wet_left + reverb->low_shelf_coefficient * (reverb->low_shelf_lowpass[0] - wet_left));
        wet_left += reverb->low_shelf_lowpass[0] * (reverb->low_shelf_gain - 1.0f);
        reverb->low_shelf_lowpass[1] =
            flush(wet_right + reverb->low_shelf_coefficient * (reverb->low_shelf_lowpass[1] - wet_right));
        wet_right += reverb->low_shelf_lowpass[1] * (reverb->low_shelf_gain - 1.0f);
        float out_left = reverb->dry * dry_left + reverb->wet * wet_left;
        float out_right = reverb->dry * dry_right + reverb->wet * wet_right;
        float *frame_out = out + (size_t)frame * out_channels;
        if (out_channels == 1) {
            frame_out[0] = 0.5f * (out_left + out_right);
            continue;
        }
        frame_out[0] = out_left;
        frame_out[1] = out_right;
        for (int channel = 2; channel < out_channels; channel++)
            frame_out[channel] = 0;
        if (out_channels >= 6) {   // rear pair of 5.1 / 7.1
            frame_out[4] = 0.7071f * out_left;
            frame_out[5] = 0.7071f * out_right;
        }
    }
}
