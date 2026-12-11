// FMOD Ex replacement (the subset games used so far need), on CoreAudio.
//
// Sounds are read completely at creation time through the engine's own file callbacks
// (System::setFileSystem, or per-sound callbacks in FMOD_CREATESOUNDEXINFO) and decoded to
// float PCM: Ogg Vorbis via stb_vorbis, or raw PCM16 (voice: the engine decodes Speex in its
// read callback). Mixing happens on the CoreAudio thread using only host data; channel-end
// callbacks into guest code are delivered from System::update on the engine's thread.
#define STB_VORBIS_HEADER_ONLY
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_PUSHDATA_API
#include "../third_party/stb_vorbis.c"   // declarations only; implementation in vorbis.c
#include "rt.h"
#include "tables.h"
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include "host/audio.h"

#define RET(v) (c->eax = (uint32_t)(v))
#define FMOD_OK 0
#define FMOD_ERR_FILE_NOTFOUND 23
#define FMOD_ERR_FORMAT 25

// FMOD Ex mode flags / enums used by the game
#define M_LOOP_NORMAL 0x2
#define M_OPENRAW 0x1000
#define TU_MS 1
#define TU_PCM 2
#define TU_PCMBYTES 4

static int trace = -1;
// RT32_TRACE_FMOD=1: log the game's FMOD calls
#define FMOD_TRACE(...)                                                                                                \
    do {                                                                                                               \
        if (trace < 0)                                                                                                 \
            trace = getenv("RT32_TRACE_FMOD") != NULL;                                                                 \
        if (trace)                                                                                                     \
            fprintf(stderr, "[fmod] " __VA_ARGS__);                                                                    \
    } while (0)

// ---------- objects ----------
enum { K_SYSTEM = 1, K_SOUND, K_CHANNEL, K_GROUP };
#define MAXSND 4096
#define MAXCH 64
#define MAXGRP 64
typedef struct DecodeJob DecodeJob;
typedef struct {
    int used;
    uint32_t handle;
    float *pcm;
    uint32_t frames;
    int nch;
    float rate;
    int loopcount;
    int ready;
    DecodeJob *job;
} Snd;
typedef struct {
    int used;
    int sound;
    int group;
    int paused;
    int playing;
    int ended;
    uint32_t handle;
    uint32_t callback;
    uint32_t userdata;
    double pos;   // in source frames
    float vol;
    float freq;
    int loops_left;
} Chan;
typedef struct {
    int used;
    uint32_t handle;
    float vol;
    int mute;
    int paused;
    int parent;
} Grp;

static Snd snds[MAXSND];
static Chan chans[MAXCH];
static Grp grps[MAXGRP];
static pthread_mutex_t fmod_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_system;
// the file callbacks System::setFileSystem installed
static uint32_t fs_open;
static uint32_t fs_close;
static uint32_t fs_read;
static uint32_t fs_seek;
static int master_group = -1;
static float out_rate = 48000;

// a guest handle: { HANDLE_MAGIC +0, kind +4, index +8 } (16 bytes)
#define HANDLE_MAGIC 0x464D4F44u   // 'FMOD'
#define HANDLE_MAGIC_FIELD 0
#define HANDLE_KIND 4
#define HANDLE_INDEX 8
#define HANDLE_SIZE 16
static uint32_t new_handle(int kind, int index) {
    uint32_t handle = gmalloc(HANDLE_SIZE);
    wr32(handle + HANDLE_MAGIC_FIELD, HANDLE_MAGIC);
    wr32(handle + HANDLE_KIND, (uint32_t)kind);
    wr32(handle + HANDLE_INDEX, (uint32_t)index);
    return handle;
}
static int idx_of(uint32_t handle, int kind) {
    if (!handle || rd32(handle + HANDLE_MAGIC_FIELD) != HANDLE_MAGIC || (int)rd32(handle + HANDLE_KIND) != kind)
        return -1;
    return (int)rd32(handle + HANDLE_INDEX);
}
#define SND(g) idx_of((g), K_SOUND)
#define CH(g) idx_of((g), K_CHANNEL)
#define GRP(g) idx_of((g), K_GROUP)

static int new_group(void) {
    for (int i = 0; i < MAXGRP; i++)
        if (!grps[i].used) {
            grps[i] = (Grp){ 1, new_handle(K_GROUP, i), 1.0f, 0, 0, master_group };
            return i;
        }
    return -1;
}

// ---------- mixer (CoreAudio thread; host data only) ----------
static void group_state(int group, float *vol, int *mute, int *paused) {
    *vol = 1;
    *mute = 0;
    *paused = 0;
    for (int k = 0; group >= 0 && k < 16; k++, group = grps[group].parent) {
        *vol *= grps[group].vol;
        *mute |= grps[group].mute;
        *paused |= grps[group].paused;
        if (group == master_group)
            break;
    }
}
static void render(void *context, float *const *channels, uint32_t frames) {
    (void)context;
    float *left = channels[0];
    float *right = channels[1];
    memset(left, 0, frames * sizeof(float));
    if (right)
        memset(right, 0, frames * sizeof(float));
    if (pthread_mutex_trylock(&fmod_lock))
        return;   // never block the audio thread for long
    for (int i = 0; i < MAXCH; i++) {
        Chan *ch = &chans[i];
        if (!ch->used || !ch->playing || ch->paused || ch->sound < 0)
            continue;
        Snd *snd = &snds[ch->sound];
        if (!snd->pcm || !snd->frames || !snd->ready)
            continue;   // still decoding: stays silent until ready
        float group_volume;
        int group_muted;
        int group_paused;
        group_state(ch->group, &group_volume, &group_muted, &group_paused);
        if (group_paused)
            continue;
        float volume = group_muted ? 0 : ch->vol * group_volume;
        double step = ch->freq / out_rate;
        for (uint32_t k = 0; k < frames; k++) {
            if (ch->pos >= snd->frames) {
                if (ch->loops_left != 0) {
                    ch->pos -= snd->frames;
                    if (ch->loops_left > 0)
                        ch->loops_left--;
                } else {
                    ch->playing = 0;
                    ch->ended = 1;
                    break;
                }
            }
            // linear interpolation between this frame and the next (the loop start when looping)
            uint32_t frame = (uint32_t)ch->pos;
            uint32_t next = frame + 1 < snd->frames ? frame + 1 : (ch->loops_left ? 0 : frame);
            float fraction = (float)(ch->pos - frame);
            float left_here = snd->pcm[frame * snd->nch];
            float left_next = snd->pcm[next * snd->nch];
            float right_here = snd->nch > 1 ? snd->pcm[frame * snd->nch + 1] : left_here;
            float right_next = snd->nch > 1 ? snd->pcm[next * snd->nch + 1] : left_next;
            left[k] += (left_here + (left_next - left_here) * fraction) * volume;
            if (right)
                right[k] += (right_here + (right_next - right_here) * fraction) * volume;
            ch->pos += step;
        }
    }
    pthread_mutex_unlock(&fmod_lock);
    if (trace > 0) {   // level meter: peak of each ~1 s of output
        static float peak;
        static uint32_t frames_metered;
        for (uint32_t k = 0; k < frames; k++) {
            float level = fabsf(left[k]);
            if (level > peak)
                peak = level;
        }
        if ((frames_metered += frames) >= (uint32_t)out_rate) {
            fprintf(stderr, "[fmod] output peak %.3f\n", peak);
            peak = 0;
            frames_metered = 0;
        }
    }
    for (uint32_t k = 0; k < frames; k++) {
        if (left[k] > 1)
            left[k] = 1;
        if (left[k] < -1)
            left[k] = -1;
        if (right) {
            if (right[k] > 1)
                right[k] = 1;
            if (right[k] < -1)
                right[k] = -1;
        }
    }
}
static HostAudioStream *stream;
static void audio_start(void) {
    stream = host_audio_stream_open(out_rate, HOST_AUDIO_PLANAR, render, NULL);
    if (!stream) {
        fprintf(stderr, "[fmod] no audio output\n");
        return;
    }
    host_audio_stream_start(stream);
}

// ---------- loading through the engine's file callbacks ----------
// returns host buffer with the file contents from `offset`, or NULL
// the callbacks' out-parameters, in one guest block
#define OUT_FILE_SIZE 0
#define OUT_HANDLE 4
#define OUT_USERDATA 8
#define OUT_BYTES_READ 12
static uint8_t *read_all(CPU *c, uint32_t name, uint32_t offset, uint32_t open_cb, uint32_t close_cb, uint32_t read_cb,
                         uint32_t seek_cb, uint32_t *out_size) {
    uint32_t tmp = gmalloc(32);
    memset(M + tmp, 0, 32);
    uint32_t open_args[5] = { name, 0, tmp + OUT_FILE_SIZE, tmp + OUT_HANDLE, tmp + OUT_USERDATA };
    uint32_t open_failed = guest_call(c, open_cb, 5, open_args);
    if (open_failed) {
        gfree(tmp);
        return NULL;
    }
    uint32_t file_size = rd32(tmp + OUT_FILE_SIZE);
    uint32_t file = rd32(tmp + OUT_HANDLE);
    uint32_t userdata = rd32(tmp + OUT_USERDATA);
    if (offset) {
        uint32_t seek_args[3] = { file, offset, userdata };
        guest_call(c, seek_cb, 3, seek_args);
    }
    uint32_t cap = file_size > offset ? file_size - offset : 1 << 16;
    uint32_t size = 0;
    uint8_t *buf = malloc(cap + 1);
    uint32_t chunk = 1 << 16;
    uint32_t guest_buf = gmalloc(chunk);
    // Like FMOD, never read past the size the open callback reported: the engine's read callbacks
    // (e.g. Speex voice) do not detect end-of-file themselves.
    uint32_t limit = file_size > offset ? file_size - offset : 0xFFFFFFFFu;
    while (size < limit) {
        uint32_t want = limit - size < chunk ? limit - size : chunk;
        wr32(tmp + OUT_BYTES_READ, 0);
        uint32_t read_args[5] = { file, guest_buf, want, tmp + OUT_BYTES_READ, userdata };
        uint32_t read_failed = guest_call(c, read_cb, 5, read_args);
        uint32_t got = rd32(tmp + OUT_BYTES_READ);
        if (got) {
            if (size + got > cap) {
                cap = (size + got) * 2;
                buf = realloc(buf, cap + 1);
            }
            memcpy(buf + size, M + guest_buf, got);
            size += got;
        }
        if (read_failed || !got)
            break;
    }
    uint32_t close_args[2] = { file, userdata };
    guest_call(c, close_cb, 2, close_args);
    gfree(guest_buf);
    gfree(tmp);
    *out_size = size;
    return buf;
}

// ---------- background Ogg decoding ----------
struct DecodeJob {
    int snd;
    int abandoned;
    uint8_t *data;
    uint32_t len;
    float *pcm;
    uint32_t frames;
    int nch;
};
static void *decode_thread(void *arg) {
    DecodeJob *job = arg;
    int err = 0;
    stb_vorbis *vorbis = stb_vorbis_open_memory(job->data, (int)job->len, &err, NULL);
    uint32_t done = 0;
    if (vorbis) {
        while (done < job->frames) {
            int got = stb_vorbis_get_samples_float_interleaved(vorbis, job->nch, job->pcm + (size_t)done * job->nch,
                                                               (int)((job->frames - done) * (uint32_t)job->nch));
            if (got <= 0)
                break;
            done += (uint32_t)got;
            pthread_mutex_lock(&fmod_lock);
            int stop = job->abandoned;
            pthread_mutex_unlock(&fmod_lock);
            if (stop)
                break;
        }
        stb_vorbis_close(vorbis);
    }
    free(job->data);
    pthread_mutex_lock(&fmod_lock);
    if (job->abandoned)
        free(job->pcm);   // the sound was released while decoding
    else {
        snds[job->snd].ready = 1;
        snds[job->snd].job = NULL;
        if (done < job->frames)
            snds[job->snd].frames = done;
    }
    pthread_mutex_unlock(&fmod_lock);
    free(job);
    return NULL;
}
static void start_decode(int sound, uint8_t *data, uint32_t len) {   // called with fmod_lock held
    DecodeJob *job = calloc(1, sizeof *job);
    job->snd = sound;
    job->data = data;
    job->len = len;
    job->pcm = snds[sound].pcm;
    job->frames = snds[sound].frames;
    job->nch = snds[sound].nch;
    snds[sound].job = job;
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&thread, &attr, decode_thread, job);
}

// createSound/createStream(this, name_or_data, mode, exinfo*, Sound**)
// FMOD_CREATESOUNDEXINFO (32-bit)
#define EXINFO_SIZE 0x00
#define EXINFO_FILE_OFFSET 0x08
#define EXINFO_NUM_CHANNELS 0x0C
#define EXINFO_DEFAULT_FREQUENCY 0x10
#define EXINFO_USER_OPEN 0x4C
#define EXINFO_USER_CLOSE 0x50
#define EXINFO_USER_READ 0x54
#define EXINFO_USER_SEEK 0x58
static void create(CPU *c) {
    uint32_t name = ARG(1);
    uint32_t mode = ARG(2);
    uint32_t exinfo = ARG(3);
    uint32_t out = ARG(4);
    uint32_t cbsize = exinfo ? rd32(exinfo + EXINFO_SIZE) : 0;
    uint32_t offset = cbsize > EXINFO_FILE_OFFSET ? rd32(exinfo + EXINFO_FILE_OFFSET) : 0;
    uint32_t open_cb = fs_open;
    uint32_t close_cb = fs_close;
    uint32_t read_cb = fs_read;
    uint32_t seek_cb = fs_seek;
    if (cbsize > EXINFO_USER_SEEK && rd32(exinfo + EXINFO_USER_OPEN)) {
        open_cb = rd32(exinfo + EXINFO_USER_OPEN);
        close_cb = rd32(exinfo + EXINFO_USER_CLOSE);
        read_cb = rd32(exinfo + EXINFO_USER_READ);
        seek_cb = rd32(exinfo + EXINFO_USER_SEEK);
    }
    if (!open_cb) {
        fprintf(stderr, "[fmod] no file system for %s\n", (char *)G2H(name));
        RET(FMOD_ERR_FILE_NOTFOUND);
        return;
    }
    uint32_t len = 0;
    uint8_t *data = read_all(c, name, offset, open_cb, close_cb, read_cb, seek_cb, &len);
    if (!data) {
        RET(FMOD_ERR_FILE_NOTFOUND);
        return;
    }
    float *pcm = NULL;
    uint32_t frames = 0;
    int nch = 1;
    float rate = 44100;
    if (mode & M_OPENRAW) {   // raw PCM16 described by exinfo
        nch = (int)rd32(exinfo + EXINFO_NUM_CHANNELS);
        rate = (float)rd32(exinfo + EXINFO_DEFAULT_FREQUENCY);
        if (nch < 1)
            nch = 1;
        frames = len / (2u * (uint32_t)nch);
        pcm = malloc((size_t)frames * nch * sizeof(float) + 4);
        const int16_t *samples = (const int16_t *)data;
        for (uint32_t i = 0; i < frames * (uint32_t)nch; i++)
            pcm[i] = samples[i] / 32768.0f;
        free(data);
        data = NULL;
    } else {
        // Ogg Vorbis: header gives format and exact length now; the audio decodes in the background
        // (like FMOD's non-blocking streams) so opening music never stalls the game thread.
        int err = 0;
        stb_vorbis *vorbis = stb_vorbis_open_memory(data, (int)len, &err, NULL);
        if (!vorbis) {
            fprintf(stderr, "[fmod] cannot decode %s (%u bytes)\n", (char *)G2H(name), len);
            free(data);
            RET(FMOD_ERR_FORMAT);
            return;
        }
        stb_vorbis_info info = stb_vorbis_get_info(vorbis);
        nch = info.channels;
        rate = (float)info.sample_rate;
        frames = stb_vorbis_stream_length_in_samples(vorbis);
        pcm = calloc((size_t)frames * nch + 4, sizeof(float));
        stb_vorbis_close(vorbis);
    }
    pthread_mutex_lock(&fmod_lock);
    int i;
    for (i = 0; i < MAXSND && snds[i].used; i++)
        ;
    if (i == MAXSND) {
        pthread_mutex_unlock(&fmod_lock);
        free(pcm);
        free(data);
        RET(FMOD_ERR_FORMAT);
        return;
    }
    snds[i] =
        (Snd){ 1, new_handle(K_SOUND, i), pcm, frames, nch, rate, (mode & M_LOOP_NORMAL) ? -1 : 0, data == NULL, NULL };
    if (data)
        start_decode(i, data, len);
    pthread_mutex_unlock(&fmod_lock);
    FMOD_TRACE("create %s: %u frames, %d ch, %.0f Hz\n", (char *)G2H(name), frames, nch, rate);
    wr32(out, snds[i].handle);
    RET(FMOD_OK);
}

// ---------- C API ----------
void I__FMOD_Debug_SetLevel(CPU *c) {
    RET(FMOD_OK);
}
void I__FMOD_Memory_Initialize(CPU *c) {
    RET(FMOD_OK);
}
void I__FMOD_Memory_GetStats(CPU *c) {
    if (ARG(0))
        wr32(ARG(0), 0);
    if (ARG(1))
        wr32(ARG(1), 0);
    RET(FMOD_OK);
}
void I__FMOD_System_Create(CPU *c) {
    if (!g_system)
        g_system = new_handle(K_SYSTEM, 0);
    wr32(ARG(0), g_system);
    RET(FMOD_OK);
}

// ---------- System ----------
void I___ZN4FMOD6System10getVersionEPj(CPU *c) {
    wr32(ARG(1), 0x00043400);
    RET(FMOD_OK);
}
void I___ZN4FMOD6System4initEijPv(CPU *c) {
    pthread_mutex_lock(&fmod_lock);
    if (master_group < 0) {
        master_group = 0;
        grps[0] = (Grp){ 1, new_handle(K_GROUP, 0), 1.0f, 0, 0, -1 };
    }
    pthread_mutex_unlock(&fmod_lock);
    audio_start();
    RET(FMOD_OK);
}
void I___ZN4FMOD6System11setCallbackEPF11FMOD_RESULTP11FMOD_SYSTEM24FMOD_SYSTEM_CALLBACKTYPEPvS5_E(CPU *c) {
    RET(FMOD_OK);
}
void I___ZN4FMOD6System13setFileSystemEPF11FMOD_RESULTPKciPjPPvS6_EPFS1_S5_S5_EPFS1_S5_S5_jS4_S5_EPFS1_S5_jS5_EPFS1_P18FMOD_ASYNCREADINFOS5_ESA_i(
    CPU *c) {
    fs_open = ARG(1);
    fs_close = ARG(2);
    fs_read = ARG(3);
    fs_seek = ARG(4);
    RET(FMOD_OK);
}
void I___ZN4FMOD6System19setReverbPropertiesEPK22FMOD_REVERB_PROPERTIES(CPU *c) {
    RET(FMOD_OK);
}
void I___ZN4FMOD6System11createSoundEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE(CPU *c) {
    create(c);
}
void I___ZN4FMOD6System12createStreamEPKcjP22FMOD_CREATESOUNDEXINFOPPNS_5SoundE(CPU *c) {
    create(c);
}
void I___ZN4FMOD6System18createChannelGroupEPKcPPNS_12ChannelGroupE(CPU *c) {
    pthread_mutex_lock(&fmod_lock);
    int group = new_group();
    pthread_mutex_unlock(&fmod_lock);
    wr32(ARG(2), group >= 0 ? grps[group].handle : 0);
    RET(FMOD_OK);
}
void I___ZN4FMOD6System21getMasterChannelGroupEPPNS_12ChannelGroupE(CPU *c) {
    wr32(ARG(1), master_group >= 0 ? grps[master_group].handle : 0);
    RET(FMOD_OK);
}
void I___ZN4FMOD6System7releaseEv(CPU *c) {
    if (stream) {
        host_audio_stream_stop(stream);
    }
    RET(FMOD_OK);
}
// playSound(this, FMOD_CHANNELINDEX, Sound*, bool paused, Channel**)
void I___ZN4FMOD6System9playSoundE17FMOD_CHANNELINDEXPNS_5SoundEbPPNS_7ChannelE(CPU *c) {
    int32_t index = (int32_t)ARG(1);
    int sound = SND(ARG(2));
    int paused = ARG(3) & 0xFF;
    uint32_t out = ARG(4);
    if (sound < 0) {
        RET(FMOD_ERR_FORMAT);
        return;
    }
    pthread_mutex_lock(&fmod_lock);
    int i = -1;
    if (index == -2 && out)
        i = CH(rd32(out));   // FMOD_CHANNEL_REUSE
    if (i < 0)
        for (int k = 0; k < MAXCH; k++)
            if (!chans[k].used) {
                i = k;
                break;
            }
    if (i < 0)
        for (int k = 0; k < MAXCH; k++)
            if (!chans[k].playing) {   // steal a finished one
                i = k;
                break;
            }
    if (i < 0) {
        pthread_mutex_unlock(&fmod_lock);
        RET(FMOD_ERR_FORMAT);
        return;
    }
    uint32_t handle = chans[i].used ? chans[i].handle : new_handle(K_CHANNEL, i);
    chans[i] = (Chan){ .used = 1,
                       .sound = sound,
                       .group = master_group,
                       .paused = paused,
                       .playing = 1,
                       .handle = handle,
                       .pos = 0,
                       .vol = 1.0f,
                       .freq = snds[sound].rate,
                       .loops_left = snds[sound].loopcount };
    pthread_mutex_unlock(&fmod_lock);
    FMOD_TRACE("play sound %d on channel %d%s (loops %d)\n", sound, i, paused ? " paused" : "", snds[sound].loopcount);
    if (out)
        wr32(out, handle);
    RET(FMOD_OK);
}
// update: deliver end-of-playback callbacks on the engine's thread
void I___ZN4FMOD6System6updateEv(CPU *c) {
    for (int i = 0; i < MAXCH; i++) {
        pthread_mutex_lock(&fmod_lock);
        int fire = chans[i].used && chans[i].ended;
        uint32_t callback = chans[i].callback;
        uint32_t handle = chans[i].handle;
        if (fire)
            chans[i].ended = 0;
        pthread_mutex_unlock(&fmod_lock);
        if (fire && callback) {
            uint32_t args[4] = { handle, 0 /* FMOD_CHANNEL_CALLBACKTYPE_END */, 0, 0 };
            guest_call(c, callback, 4, args);
        }
    }
    RET(FMOD_OK);
}

// ---------- Sound ----------
void I___ZN4FMOD5Sound11getDefaultsEPfS1_S1_Pi(CPU *c) {   // (freq*, volume*, pan*, priority*)
    int sound = SND(ARG(0));
    if (ARG(1))
        wrf(ARG(1), sound >= 0 ? snds[sound].rate : 44100.0f);
    if (ARG(2))
        wrf(ARG(2), 1.0f);
    if (ARG(3))
        wrf(ARG(3), 0.0f);
    if (ARG(4))
        wr32(ARG(4), 128);
    RET(FMOD_OK);
}
void I___ZN4FMOD5Sound12getOpenStateEP14FMOD_OPENSTATEPjPbS4_(CPU *c) {
    int sound = SND(ARG(0));
    int ready = sound < 0 || snds[sound].ready;
    if (ARG(1))
        wr32(ARG(1), ready ? 0 : 1);   // FMOD_OPENSTATE_READY / LOADING
    if (ARG(2))
        wr32(ARG(2), ready ? 100 : 0);
    if (ARG(3))
        wr8(ARG(3), 0);
    if (ARG(4))
        wr8(ARG(4), 0);
    RET(FMOD_OK);
}
void I___ZN4FMOD5Sound12setLoopCountEi(CPU *c) {
    int sound = SND(ARG(0));
    if (sound >= 0)
        snds[sound].loopcount = (int32_t)ARG(1);
    RET(FMOD_OK);
}
void I___ZN4FMOD5Sound9getLengthEPjj(CPU *c) {
    int sound = SND(ARG(0));
    uint32_t unit = ARG(2);
    uint32_t length = 0;
    if (sound >= 0) {
        Snd *snd = &snds[sound];
        length = unit == TU_MS         ? (uint32_t)((double)snd->frames * 1000.0 / snd->rate)
                 : unit == TU_PCMBYTES ? snd->frames * 2u * (uint32_t)snd->nch
                                       : snd->frames;
    }
    wr32(ARG(1), length);
    RET(FMOD_OK);
}
void I___ZN4FMOD5Sound7releaseEv(CPU *c) {
    int sound = SND(ARG(0));
    if (sound >= 0) {
        pthread_mutex_lock(&fmod_lock);
        for (int i = 0; i < MAXCH; i++)
            if (chans[i].used && chans[i].sound == sound) {
                chans[i].playing = 0;
                chans[i].sound = -1;
            }
        if (snds[sound].job) {   // decode thread frees pcm
            snds[sound].job->abandoned = 1;
            snds[sound].job = NULL;
        } else
            free(snds[sound].pcm);
        snds[sound].pcm = NULL;
        snds[sound].used = 0;
        pthread_mutex_unlock(&fmod_lock);
    }
    RET(FMOD_OK);
}

// ---------- Channel ----------
#define CHAN_OR_OK(var)                                                                                                \
    int var = CH(ARG(0));                                                                                              \
    if (var < 0) {                                                                                                     \
        RET(FMOD_OK);                                                                                                  \
        return;                                                                                                        \
    }
void I___ZN4FMOD7Channel9setVolumeEf(CPU *c) {
    CHAN_OR_OK(i);
    chans[i].vol = ARGF(1);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel9setPausedEb(CPU *c) {
    CHAN_OR_OK(i);
    chans[i].paused = ARG(1) & 0xFF;
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel12setFrequencyEf(CPU *c) {
    CHAN_OR_OK(i);
    float frequency = ARGF(1);
    if (frequency > 0)
        chans[i].freq = frequency;
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel12setLoopCountEi(CPU *c) {
    CHAN_OR_OK(i);
    chans[i].loops_left = (int32_t)ARG(1);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel15setChannelGroupEPNS_12ChannelGroupE(CPU *c) {
    CHAN_OR_OK(i);
    int group = GRP(ARG(1));
    chans[i].group = group >= 0 ? group : master_group;
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel19setReverbPropertiesEPK29FMOD_REVERB_CHANNELPROPERTIES(CPU *c) {
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel11setUserDataEPv(CPU *c) {
    CHAN_OR_OK(i);
    chans[i].userdata = ARG(1);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel11getUserDataEPPv(CPU *c) {
    int i = CH(ARG(0));
    wr32(ARG(1), i >= 0 ? chans[i].userdata : 0);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel11setCallbackEPF11FMOD_RESULTP12FMOD_CHANNEL25FMOD_CHANNEL_CALLBACKTYPEPvS5_E(CPU *c) {
    CHAN_OR_OK(i);
    chans[i].callback = ARG(1);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel9isPlayingEPb(CPU *c) {
    int i = CH(ARG(0));
    wr8(ARG(1), i >= 0 && chans[i].playing);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel4stopEv(CPU *c) {
    CHAN_OR_OK(i);
    pthread_mutex_lock(&fmod_lock);
    int was_playing = chans[i].playing;
    chans[i].playing = 0;
    if (was_playing)
        chans[i].ended = 1;
    pthread_mutex_unlock(&fmod_lock);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel11getPositionEPjj(CPU *c) {
    int i = CH(ARG(0));
    uint32_t value = 0;
    if (i >= 0 && chans[i].sound >= 0) {
        Snd *snd = &snds[chans[i].sound];
        double position = chans[i].pos;
        value = ARG(2) == TU_MS         ? (uint32_t)(position * 1000.0 / snd->rate)
                : ARG(2) == TU_PCMBYTES ? (uint32_t)position * 2u * (uint32_t)snd->nch
                                        : (uint32_t)position;
    }
    wr32(ARG(1), value);
    RET(FMOD_OK);
}
void I___ZN4FMOD7Channel11setPositionEjj(CPU *c) {
    CHAN_OR_OK(i);
    if (chans[i].sound >= 0) {
        Snd *snd = &snds[chans[i].sound];
        uint32_t value = ARG(1);
        double position = ARG(2) == TU_MS         ? value * (double)snd->rate / 1000.0
                          : ARG(2) == TU_PCMBYTES ? value / (2.0 * snd->nch)
                                                  : value;
        pthread_mutex_lock(&fmod_lock);
        chans[i].pos = position < snd->frames ? position : 0;
        pthread_mutex_unlock(&fmod_lock);
    }
    RET(FMOD_OK);
}

// ---------- ChannelGroup ----------
#define GRP_OR_OK(var)                                                                                                 \
    int var = GRP(ARG(0));                                                                                             \
    if (var < 0) {                                                                                                     \
        RET(FMOD_OK);                                                                                                  \
        return;                                                                                                        \
    }
void I___ZN4FMOD12ChannelGroup9setVolumeEf(CPU *c) {
    GRP_OR_OK(group);
    grps[group].vol = ARGF(1);
    RET(FMOD_OK);
}
void I___ZN4FMOD12ChannelGroup9getVolumeEPf(CPU *c) {
    int group = GRP(ARG(0));
    wrf(ARG(1), group >= 0 ? grps[group].vol : 1.0f);
    RET(FMOD_OK);
}
void I___ZN4FMOD12ChannelGroup7setMuteEb(CPU *c) {
    GRP_OR_OK(group);
    grps[group].mute = ARG(1) & 0xFF;
    RET(FMOD_OK);
}
void I___ZN4FMOD12ChannelGroup7getMuteEPb(CPU *c) {
    int group = GRP(ARG(0));
    wr8(ARG(1), group >= 0 && grps[group].mute);
    RET(FMOD_OK);
}
void I___ZN4FMOD12ChannelGroup9setPausedEb(CPU *c) {
    GRP_OR_OK(group);
    grps[group].paused = ARG(1) & 0xFF;
    RET(FMOD_OK);
}
void I___ZN4FMOD12ChannelGroup9getPausedEPb(CPU *c) {
    int group = GRP(ARG(0));
    wr8(ARG(1), group >= 0 && grps[group].paused);
    RET(FMOD_OK);
}
void I___ZN4FMOD12ChannelGroup8addGroupEPS0_(CPU *c) {
    GRP_OR_OK(group);
    int child = GRP(ARG(1));
    if (child >= 0 && child != group)
        grps[child].parent = group;
    RET(FMOD_OK);
}
void I___ZN4FMOD12ChannelGroup7releaseEv(CPU *c) {
    GRP_OR_OK(group);
    if (group != master_group)
        grps[group].used = 0;
    RET(FMOD_OK);
}
