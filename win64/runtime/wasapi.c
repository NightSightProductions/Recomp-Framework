// WASAPI (shared-mode render) on the host's audio output. The game's audio engine (Wwise, FMOD, ...) mixes everything
// itself and writes finished PCM into IAudioRenderClient buffers; this plays them through a host audio stream
// (host/audio.h). The stream is the clock: as it consumes audio it signals the client's buffer event, which
// is what drives the engine's rendering. Capture devices are reported as absent.
//
// Objects are guest-visible COM objects (vtable pointer at +0) whose methods are host functions.
#include "rt.h"
#include "host/time.h"
#include "handles.h"
#include "host/audio.h"
#include <pthread.h>

#define S_OK 0
#define S_FALSE 1
#define E_NOTIMPL 0x80004001u
#define E_NOINTERFACE 0x80004002u
#define E_POINTER 0x80004003u
#define E_FAIL 0x80004005u
#define E_INVALIDARG 0x80070057u
#define E_NOTFOUND 0x80070490u
#define REGDB_E_CLASSNOTREG 0x80040154u
#define AUDCLNT_E_NOT_INITIALIZED 0x88890001u
#define AUDCLNT_E_BUFFER_TOO_LARGE 0x88890006u
#define AUDCLNT_E_UNSUPPORTED_FORMAT 0x88890008u
#define AUDCLNT_BUFFERFLAGS_SILENT 2
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x40000
#define REFTIMES_PER_SEC 10000000   // REFERENCE_TIME counts 100 ns units
#define RATE 48000
#define MAXFRAMES (RATE * 2)   // ring capacity: up to 2 s

typedef struct {
    uint64_t vtbl;
    int refs;
} Obj;
static uint64_t enumerator_vtable[8];
static uint64_t device_vtable[7];
static uint64_t collection_vtable[5];
static uint64_t property_store_vtable[8];
static uint64_t client_vtable[18];
static uint64_t activation_vtable[4];
static uint64_t render_client_vtable[5];
static uint64_t clock_vtable[6];
static Obj enumerator;
static Obj device;
static Obj collection_render;
static Obj collection_empty;
static Obj property_store;
static Obj render_client;
static Obj audio_clock;

// ---------------- the audio client (one stream) ----------------
static struct {
    Obj obj;
    int initialized;
    int running;
    // the client's format
    uint32_t channels;
    uint32_t bits;
    uint32_t is_float;
    uint32_t block_align;
    uint32_t buffer_frames;
    uint64_t event;   // guest event handle (SetEventHandle)
    float ring[MAXFRAMES * 2];   // stereo float
    _Atomic uint64_t frames_written;
    _Atomic uint64_t frames_played;
    uint8_t scratch[MAXFRAMES * 32];   // GetBuffer hands this out (client format)
    HostAudioStream *stream;
    uint64_t played_total;
} client;

static void signal_event(uint64_t event_handle) {
    if (!event_handle)
        return;
    h_lock();
    HObj *object = h_get(event_handle);
    if (object && object->type == HT_EVENT) {
        object->state = 1;
        h_wake(object);
    }
    h_unlock();
}
static void render_cb(void *context, float *const *channels, uint32_t frames) {
    float *out = channels[0];
    uint64_t read = client.frames_played;
    uint64_t written = client.frames_written;
    uint64_t have = written - read;
    uint64_t count = have < frames ? have : frames;
    for (uint64_t i = 0; i < count; i++) {
        uint64_t slot = (read + i) % MAXFRAMES;
        out[2 * i] = client.ring[2 * slot];
        out[2 * i + 1] = client.ring[2 * slot + 1];
    }
    memset(out + 2 * count, 0, (frames - count) * 8);   // stereo float frames
    client.frames_played = read + count;
    client.played_total += frames;
    signal_event(client.event);   // room for more: wake the renderer
}
static int unit_open(void) {
    if (client.stream)
        return 1;
    client.stream = host_audio_stream_open(RATE, HOST_AUDIO_INTERLEAVED, render_cb, NULL);
    if (!client.stream) {
        rt_log("[wasapi] no audio output\n");
        return 0;
    }
    return 1;
}

// client format -> stereo float into the ring
static float sample(const uint8_t *frame, uint32_t channel) {
    if (client.is_float) {
        float value;
        memcpy(&value, frame + 4 * channel, 4);
        return value;
    }
    if (client.bits == 16) {
        int16_t value;
        memcpy(&value, frame + 2 * channel, 2);
        return value / 32768.0f;
    }
    if (client.bits == 32) {
        int32_t value;
        memcpy(&value, frame + 4 * channel, 4);
        return value / 2147483648.0f;
    }
    return 0;
}
static void push_frames(const uint8_t *src, uint32_t frames, int silent) {
    uint64_t written = client.frames_written;
    for (uint32_t i = 0; i < frames; i++) {
        float left = 0;
        float right = 0;
        if (!silent) {
            const uint8_t *frame = src + (size_t)i * client.block_align;
            if (client.channels == 1) {
                right = sample(frame, 0);
                left = right;
            } else {
                left = sample(frame, 0);
                right = sample(frame, 1);
                if (client.channels >= 3) {   // center
                    float center = 0.707f * sample(frame, 2);
                    left += center;
                    right += center;
                }
                if (client.channels >= 6) {   // back L/R (5.1)
                    left += 0.5f * sample(frame, 4);
                    right += 0.5f * sample(frame, 5);
                }
                if (client.channels >= 8) {   // side L/R (7.1)
                    left += 0.5f * sample(frame, 6);
                    right += 0.5f * sample(frame, 7);
                }
            }
        }
        uint64_t slot = (written + i) % MAXFRAMES;
        client.ring[2 * slot] = left;
        client.ring[2 * slot + 1] = right;
    }
    client.frames_written = written + frames;
}

// ---------------- formats ----------------
// WAVEFORMATEX, then the WAVEFORMATEXTENSIBLE fields after it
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
#define WAVEFORMATEXTENSIBLE_SIZE 40
#define WAVEFORMATEXTENSIBLE_EXTRA 22
#define WAVE_FORMAT_IEEE_FLOAT 3
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE
#define SPEAKER_FRONT_LEFT_RIGHT 3
// 48 kHz stereo float, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
static uint64_t mix_format(void) {
    uint8_t *host_format = calloc(1, WAVEFORMATEXTENSIBLE_SIZE);
    uint64_t format = G(host_format);
    wr16(format + WAVEFORMAT_TAG, WAVE_FORMAT_EXTENSIBLE);
    wr16(format + WAVEFORMAT_CHANNELS, 2);
    wr32(format + WAVEFORMAT_RATE, RATE);
    wr32(format + WAVEFORMAT_BYTE_RATE, RATE * 8);
    wr16(format + WAVEFORMAT_BLOCK_ALIGN, 8);
    wr16(format + WAVEFORMAT_BITS, 32);
    wr16(format + WAVEFORMAT_EXTRA_SIZE, WAVEFORMATEXTENSIBLE_EXTRA);
    wr16(format + WAVEFORMAT_VALID_BITS, 32);
    wr32(format + WAVEFORMAT_CHANNEL_MASK, SPEAKER_FRONT_LEFT_RIGHT);
    static const uint8_t subtype[16] = { 3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
    memcpy(host_format + WAVEFORMAT_SUBFORMAT, subtype, 16);
    return format;
}
// is a guest WAVEFORMATEX(TENSIBLE) something we can play? sets the client format fields if so
static int accept_format(uint64_t format, int apply) {
    uint16_t tag = rd16(format + WAVEFORMAT_TAG);
    uint16_t channels = rd16(format + WAVEFORMAT_CHANNELS);
    uint16_t bits = rd16(format + WAVEFORMAT_BITS);
    uint32_t rate = rd32(format + WAVEFORMAT_RATE);
    int is_float = tag == WAVE_FORMAT_IEEE_FLOAT;
    if (tag == WAVE_FORMAT_EXTENSIBLE && rd16(format + WAVEFORMAT_EXTRA_SIZE) >= WAVEFORMATEXTENSIBLE_EXTRA)
        is_float = rd8(format + WAVEFORMAT_SUBFORMAT) == WAVE_FORMAT_IEEE_FLOAT;
    int ok = rate == RATE && channels >= 1 && channels <= 8 &&
             ((is_float && bits == 32) || (!is_float && (bits == 16 || bits == 32)));
    if (ok && apply) {
        client.channels = channels;
        client.bits = bits;
        client.is_float = is_float;
        client.block_align = rd16(format + WAVEFORMAT_BLOCK_ALIGN);
    }
    return ok;
}

// ---------------- IUnknown helpers ----------------
static void obj_addref(CPU *c) {
    RET((uint32_t)++((Obj *)PTR(A0))->refs);
}
static void obj_release(CPU *c) {
    Obj *object = PTR(A0);
    RET((uint32_t)(object->refs > 1 ? --object->refs : 1));
}
static void obj_qi(CPU *c) {
    ((Obj *)PTR(A0))->refs++;
    wr64(A2, A0);
    RET(S_OK);
}
static void ok(CPU *c) {
    RET(S_OK);
}
static void notimpl(CPU *c) {
    RET(E_NOTIMPL);
}

// ---------------- IMMDeviceEnumerator ----------------
// the EDataFlow values
#define E_RENDER 0
#define E_ALL 2
// EnumAudioEndpoints(flow, mask, **collection): render -> one device, capture -> none
static void en_EnumAudioEndpoints(CPU *c) {
    wr64(A3, (uint32_t)A1 == E_RENDER || (uint32_t)A1 == E_ALL ? G(&collection_render) : G(&collection_empty));
    RET(S_OK);
}
// GetDefaultAudioEndpoint(flow, role, **device)
static void en_GetDefaultAudioEndpoint(CPU *c) {
    if ((uint32_t)A1 != E_RENDER) {   // no capture device
        wr64(A3, 0);
        RET(E_NOTFOUND);
        return;
    }
    wr64(A3, G(&device));
    RET(S_OK);
}
static void en_GetDevice(CPU *c) {
    wr64(A2, G(&device));
    RET(S_OK);
}

// ---------------- IMMDeviceCollection ----------------
static void co_GetCount(CPU *c) {
    wr32(A1, A0 == G(&collection_render) ? 1 : 0);
    RET(S_OK);
}
static void co_Item(CPU *c) {
    if (A0 != G(&collection_render) || A1) {
        wr64(A2, 0);
        RET(E_INVALIDARG);
        return;
    }
    wr64(A2, G(&device));
    RET(S_OK);
}

// ---------------- IMMEndpoint (QueryInterface of a device): GetDataFlow ----------------
static Obj endpoint;
static uint64_t endpoint_vtable[4];
static void ep_GetDataFlow(CPU *c) {
    wr32(A1, E_RENDER);
    RET(S_OK);
}
// IMMDevice::QueryInterface: IMMEndpoint {1BE09788-...} is another object; the device answers to IUnknown and its own
static void dv_qi(CPU *c) {
    uint32_t iid_data1 = rd32(A1);
    if (iid_data1 == 0x1BE09788u) {
        endpoint.refs++;
        wr64(A2, G(&endpoint));
        RET(S_OK);
        return;
    }
    if (iid_data1 == 0 || iid_data1 == 0xD666063Fu) {
        ((Obj *)PTR(A0))->refs++;
        wr64(A2, A0);
        RET(S_OK);
        return;
    }
    wr64(A2, 0);
    RET(E_NOINTERFACE);
}
// ---------------- IMMDevice ----------------
// Activate(iid, clsctx, params, **iface)
#define IID_IAUDIOCLIENT 0x1CB9AD4Cu    // {1CB9AD4C-...}
#define IID_IAUDIOCLIENT2 0x726778CDu   // {726778CD-...}: IAudioClient and three more methods (XAudio2 2.9 asks for it)
static void dv_Activate(CPU *c) {
    uint32_t iid_data1 = rd32(A1);
    if (iid_data1 == IID_IAUDIOCLIENT || iid_data1 == IID_IAUDIOCLIENT2) {
        client.obj.refs++;
        wr64(AN(4), G(&client.obj));
        RET(S_OK);
        return;
    }
    rt_log("[wasapi] IMMDevice::Activate({%08X-...}) not supported\n", iid_data1);
    if (AN(4))
        wr64(AN(4), 0);
    RET(E_NOINTERFACE);
}
static void dv_OpenPropertyStore(CPU *c) {
    wr64(A2, G(&property_store));
    RET(S_OK);
}
static void dv_GetId(CPU *c) {
    wr64(A1, G(utf8_to_w16("{0.0.0.00000000}.{macos-default-output}")));
    RET(S_OK);
}
#define DEVICE_STATE_ACTIVE 1
static void dv_GetState(CPU *c) {
    wr32(A1, DEVICE_STATE_ACTIVE);
    RET(S_OK);
}

// ---------------- IPropertyStore: friendly name and device format ----------------
// GetValue(PROPERTYKEY { fmtid, pid }*, PROPVARIANT*)
#define PROPERTYKEY_PID 16
#define PROPVARIANT_SIZE 24
#define PROPVARIANT_VT 0
#define PROPVARIANT_VALUE 8
#define PROPVARIANT_BLOB_SIZE 8
#define PROPVARIANT_BLOB_DATA 16
#define VT_LPWSTR 31
#define VT_BLOB 65
// the first field of each PROPERTYKEY's fmtid
#define PKEY_DEVICE_FRIENDLY_NAME 0xA45C254Eu
#define PKEY_DEVICE_DEVICE_DESC 0xB3F8FA53u
#define PKEY_DEVICE_INTERFACE_FRIENDLY_NAME 0x026E516Eu
#define PKEY_AUDIO_ENGINE_DEVICE_FORMAT 0xF19F064Du
static void ps_GetValue(CPU *c) {
    uint64_t key = A1;
    uint64_t variant = A2;
    uint32_t fmtid_data1 = rd32(key);
    uint32_t pid = rd32(key + PROPERTYKEY_PID);
    memset(PTR(variant), 0, PROPVARIANT_SIZE);   // VT_EMPTY, unless the key is one of these
    if (fmtid_data1 == PKEY_DEVICE_FRIENDLY_NAME || fmtid_data1 == PKEY_DEVICE_DEVICE_DESC ||
        fmtid_data1 == PKEY_DEVICE_INTERFACE_FRIENDLY_NAME) {
        wr16(variant + PROPVARIANT_VT, VT_LPWSTR);
        wr64(variant + PROPVARIANT_VALUE, G(utf8_to_w16("Speakers (macOS)")));
        RET(S_OK);
        return;
    }
    if (fmtid_data1 == PKEY_AUDIO_ENGINE_DEVICE_FORMAT && pid == 0) {
        wr16(variant + PROPVARIANT_VT, VT_BLOB);
        wr32(variant + PROPVARIANT_BLOB_SIZE, WAVEFORMATEXTENSIBLE_SIZE);
        wr64(variant + PROPVARIANT_BLOB_DATA, mix_format());
        RET(S_OK);
        return;
    }
    RET(S_OK);
}
static void ps_GetCount(CPU *c) {
    wr32(A1, 0);
    RET(S_OK);
}

// ---------------- IAudioClient ----------------
// Initialize(this, shareMode, flags, bufferDuration, periodicity, format, session)
static void ac_Initialize(CPU *c) {
    if (!accept_format(AN(5), 1)) {
        rt_log("[wasapi] Initialize: unsupported format\n");
        RET(AUDCLNT_E_UNSUPPORTED_FORMAT);
        return;
    }
    int64_t duration = (int64_t)A3;
    uint32_t frames = (uint32_t)(duration > 0 ? (uint64_t)duration * RATE / REFTIMES_PER_SEC : RATE / 10);
    if (frames < RATE / 50)
        frames = RATE / 50;   // at least 20 ms
    if (frames > MAXFRAMES / 2)
        frames = MAXFRAMES / 2;
    client.buffer_frames = frames;
    client.frames_played = 0;
    client.frames_written = 0;
    client.initialized = unit_open();
    rt_log("[wasapi] Initialize: %u ch, %u-bit %s, %u Hz, buffer %u frames%s -> %s\n", client.channels, client.bits,
           client.is_float ? "float" : "int", RATE, frames,
           ((uint32_t)A2 & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) ? ", event-driven" : "",
           client.initialized ? "CoreAudio" : "no output");
    RET(client.initialized ? S_OK : E_FAIL);
}
static void ac_GetBufferSize(CPU *c) {
    if (!client.initialized) {
        RET(AUDCLNT_E_NOT_INITIALIZED);
        return;
    }
    wr32(A1, client.buffer_frames);
    RET(S_OK);
}
static void ac_GetStreamLatency(CPU *c) {   // 10 ms (100 ns units)
    wr64(A1, 100000);
    RET(S_OK);
}
static void ac_GetCurrentPadding(CPU *c) {
    if (!client.initialized) {
        RET(AUDCLNT_E_NOT_INITIALIZED);
        return;
    }
    uint64_t padding = client.frames_written - client.frames_played;
    wr32(A1, (uint32_t)(padding < client.buffer_frames ? padding : client.buffer_frames));
    RET(S_OK);
}
// IsFormatSupported(shareMode, format, **closest)
static void ac_IsFormatSupported(CPU *c) {
    if (accept_format(A2, 0)) {
        if (A3)
            wr64(A3, 0);
        RET(S_OK);
        return;
    }
    if (A3)
        wr64(A3, mix_format());
    RET(S_FALSE);
}
static void ac_GetMixFormat(CPU *c) {
    wr64(A1, mix_format());
    RET(S_OK);
}
static void ac_GetDevicePeriod(CPU *c) {
    if (A1)
        wr64(A1, 100000);
    if (A2)
        wr64(A2, 30000);
    RET(S_OK);
}
static void ac_Start(CPU *c) {
    if (!client.initialized) {
        RET(AUDCLNT_E_NOT_INITIALIZED);
        return;
    }
    if (!client.running && host_audio_stream_start(client.stream))
        client.running = 1;
    signal_event(client.event);
    RET(S_OK);
}
static void ac_Stop(CPU *c) {
    if (client.running) {
        host_audio_stream_stop(client.stream);
        client.running = 0;
    }
    RET(S_OK);
}
static void ac_Reset(CPU *c) {
    client.frames_played = client.frames_written;
    RET(S_OK);
}
static void ac_SetEventHandle(CPU *c) {
    client.event = A1;
    RET(S_OK);
}
// GetService(riid, **svc)
#define IID_IAUDIORENDERCLIENT 0xF294ACFCu   // {F294ACFC-...}
#define IID_IAUDIOCLOCK 0xCD63314Fu   // {CD63314F-...}
// IAudioClient2. Offload (the sound hardware mixing a stream itself) is never on offer, so the buffer limits for it
// are refused the way Windows refuses them for a stream that isn't offloaded.
#define AUDCLNT_E_OFFLOAD_MODE_ONLY 0x88890024u
// IsOffloadCapable(category, BOOL *capable)
static void ac_IsOffloadCapable(CPU *c) {
    wr32(A2, 0);
    RET(S_OK);
}
// SetClientProperties(AudioClientProperties *): the stream's category and options, which change nothing here
static void ac_SetClientProperties(CPU *c) {
    RET(S_OK);
}
// GetBufferSizeLimits(format, event_driven, *min, *max)
static void ac_GetBufferSizeLimits(CPU *c) {
    RET(AUDCLNT_E_OFFLOAD_MODE_ONLY);
}
static void ac_GetService(CPU *c) {
    uint32_t iid_data1 = rd32(A1);
    if (iid_data1 == IID_IAUDIORENDERCLIENT) {
        wr64(A2, G(&render_client));
        RET(S_OK);
        return;
    }
    if (iid_data1 == IID_IAUDIOCLOCK) {
        wr64(A2, G(&audio_clock));
        RET(S_OK);
        return;
    }
    wr64(A2, 0);
    RET(E_NOINTERFACE);
}

// ---------------- IAudioRenderClient ----------------
static uint32_t pending_frames;
// GetBuffer(frames, **data)
static void rc_GetBuffer(CPU *c) {
    uint32_t frames = (uint32_t)A1;
    uint64_t padding = client.frames_written - client.frames_played;
    if (frames + padding > client.buffer_frames || (uint64_t)frames * client.block_align > sizeof client.scratch) {
        RET(AUDCLNT_E_BUFFER_TOO_LARGE);
        return;
    }
    pending_frames = frames;
    wr64(A2, G(client.scratch));
    RET(S_OK);
}
// ReleaseBuffer(frames, flags)
static void rc_ReleaseBuffer(CPU *c) {
    uint32_t frames = (uint32_t)A1;
    if (frames > pending_frames)
        frames = pending_frames;
    push_frames(client.scratch, frames, ((uint32_t)A2 & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
    pending_frames = 0;
    RET(S_OK);
}

// ---------------- IAudioClock: position in frames ----------------
static void ck_GetFrequency(CPU *c) {
    wr64(A1, RATE);
    RET(S_OK);
}
static void ck_GetPosition(CPU *c) {
    wr64(A1, client.frames_played);
    if (A2)
        wr64(A2, host_uptime_ns() / 100);
    RET(S_OK);
}
static void ck_GetCharacteristics(CPU *c) {
    wr32(A1, 0);
    RET(S_OK);
}

// ---------------- creation ----------------
// IActivateAudioInterfaceAsyncOperation, what ActivateAudioInterfaceAsync (below) hands out
static Obj activation;
// GetActivateResult(HRESULT *result, IUnknown **interface)
static void activation_GetActivateResult(CPU *c) {
    client.obj.refs++;
    wr32(A1, S_OK);
    wr64(A2, G(&client.obj));
    RET(S_OK);
}

static void fill(uint64_t *vtable, int count, const gfn *methods, const char *name) {
    for (int i = 0; i < count; i++)
        vtable[i] = rt_host_fn(methods[i], name);
}
static pthread_once_t build_once = PTHREAD_ONCE_INIT;
static void build(void) {
    const gfn enumerator_methods[8] = {
        obj_qi, obj_addref, obj_release, en_EnumAudioEndpoints, en_GetDefaultAudioEndpoint, en_GetDevice, ok, ok
    };
    const gfn endpoint_methods[4] = { obj_qi, obj_addref, obj_release, ep_GetDataFlow };
    const gfn device_methods[7] = { dv_qi,    obj_addref, obj_release, dv_Activate, dv_OpenPropertyStore,
                                    dv_GetId, dv_GetState };
    const gfn collection_methods[5] = { obj_qi, obj_addref, obj_release, co_GetCount, co_Item };
    const gfn property_store_methods[8] = { obj_qi,  obj_addref,  obj_release, ps_GetCount,
                                            notimpl, ps_GetValue, notimpl,     notimpl };
    const gfn client_methods[18] = { obj_qi,
                                     obj_addref,
                                     obj_release,
                                     ac_Initialize,
                                     ac_GetBufferSize,
                                     ac_GetStreamLatency,
                                     ac_GetCurrentPadding,
                                     ac_IsFormatSupported,
                                     ac_GetMixFormat,
                                     ac_GetDevicePeriod,
                                     ac_Start,
                                     ac_Stop,
                                     ac_Reset,
                                     ac_SetEventHandle,
                                     ac_GetService,
                                     ac_IsOffloadCapable,
                                     ac_SetClientProperties,
                                     ac_GetBufferSizeLimits };
    const gfn render_client_methods[5] = { obj_qi, obj_addref, obj_release, rc_GetBuffer, rc_ReleaseBuffer };
    const gfn clock_methods[6] = { obj_qi,          obj_addref,     obj_release,
                                   ck_GetFrequency, ck_GetPosition, ck_GetCharacteristics };
    fill(enumerator_vtable, 8, enumerator_methods, "IMMDeviceEnumerator");
    fill(device_vtable, 7, device_methods, "IMMDevice");
    fill(collection_vtable, 5, collection_methods, "IMMDeviceCollection");
    fill(property_store_vtable, 8, property_store_methods, "IPropertyStore");
    fill(client_vtable, 18, client_methods, "IAudioClient");
    fill(render_client_vtable, 5, render_client_methods, "IAudioRenderClient");
    fill(clock_vtable, 6, clock_methods, "IAudioClock");
    const gfn activation_methods[4] = { obj_qi, obj_addref, obj_release, activation_GetActivateResult };
    fill(activation_vtable, 4, activation_methods, "IActivateAudioInterfaceAsyncOperation");
    activation = (Obj){ G(activation_vtable), 1 };
    fill(endpoint_vtable, 4, endpoint_methods, "IMMEndpoint");
    endpoint = (Obj){ G(endpoint_vtable), 1 };
    enumerator = (Obj){ G(enumerator_vtable), 1 };
    device = (Obj){ G(device_vtable), 1 };
    collection_render = (Obj){ G(collection_vtable), 1 };
    collection_empty = (Obj){ G(collection_vtable), 1 };
    property_store = (Obj){ G(property_store_vtable), 1 };
    client.obj = (Obj){ G(client_vtable), 1 };
    render_client = (Obj){ G(render_client_vtable), 1 };
    audio_clock = (Obj){ G(clock_vtable), 1 };
}

// ---------------- ActivateAudioInterfaceAsync (mmdevapi.dll's export 17) ----------------
// ActivateAudioInterfaceAsync(device path, iid, params, IActivateAudioInterfaceCompletionHandler *handler,
// IActivateAudioInterfaceAsyncOperation **operation): XAudio2 2.9 gets its audio client this way. Windows activates
// on another thread and then calls handler->ActivateCompleted(operation); the client here is ready at once, so the
// handler is called before this returns. The operation's GetActivateResult then hands the client over.
#define VT_ACTIVATE_COMPLETED 3
void I_mmdevapi_dll__17(CPU *c) {
    uint32_t iid = rd32(A1);
    uint64_t handler = A3;
    uint64_t operation_out = AN(4);
    if (iid != IID_IAUDIOCLIENT && iid != IID_IAUDIOCLIENT2) {
        rt_log("[wasapi] ActivateAudioInterfaceAsync({%08X-...}) not supported\n", iid);
        RET(E_NOINTERFACE);
        return;
    }
    pthread_once(&build_once, build);
    activation.refs++;
    if (operation_out)
        wr64(operation_out, G(&activation));
    uint64_t arguments[2] = { handler, G(&activation) };
    guest_call(c, rd64(rd64(handler) + 8 * VT_ACTIVATE_COMPLETED), 2, arguments);
    RET(S_OK);
}

// CoCreateInstance hook
#define CLSID_MMDEVICEENUMERATOR 0xBCDE0395u   // {BCDE0395-E52F-467C-8E3D-C4579291692E}
uint32_t wasapi_cocreate(uint64_t clsid, uint64_t iid, uint64_t ppv) {
    if (rd32(clsid) != CLSID_MMDEVICEENUMERATOR)
        return REGDB_E_CLASSNOTREG;
    pthread_once(&build_once, build);
    enumerator.refs++;
    wr64(ppv, G(&enumerator));
    return S_OK;
}
