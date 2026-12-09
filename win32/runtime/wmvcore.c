// Windows Media Format SDK (wmvcore.dll) for 32-bit guests: IWMSyncReader on FFmpeg (third_party/ffmpeg, built
// by ffmpeg.mk: the ASF demuxer and the WMV / VC-1 / WMA decoders).
//
// The reader reads the guest's own IStream (OpenStream) or a file (Open) through an AVIOContext, and offers per
// stream the outputs a WMF reader offers: video as YV12 or RGB32 (VIDEOINFOHEADER), audio as 16-bit PCM
// (WAVEFORMATEX). GetNextSample decodes on demand; samples of other outputs read meanwhile wait in per-output
// queues. Samples are INSSBuffer objects over guest memory. IWMHeaderInfo answers "Duration" and "Seekable".
#include "com32.h"
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>

#define S_OK 0
#define E_FAIL 0x80004005u
#define E_INVALIDARG 0x80070057u
#define E_NOINTERFACE 0x80004002u
#define NS_E_NO_MORE_SAMPLES 0xC00D0BCFu
#define ASF_E_BUFFERTOOSMALL 0xC00D07D2u
#define ASF_E_NOTFOUND 0xC00D07F0u
#define NS_E_INVALID_OUTPUT_FORMAT 0xC00D0BC3u
#define HRESULT_FILE_NOT_FOUND 0x80070002u   // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)

typedef struct {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
} Guid;
static const Guid MT_Video = { 0x73646976, 0, 0x10, { 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 } };
static const Guid MT_Audio = { 0x73647561, 0, 0x10, { 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 } };
static const Guid ST_YV12 = { 0x32315659, 0, 0x10, { 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 } };
static const Guid ST_RGB32 = { 0xE436EB7E, 0x524F, 0x11CE, { 0x9F, 0x53, 0, 0x20, 0xAF, 0x0B, 0xA7, 0x70 } };
static const Guid ST_PCM = { 0x00000001, 0, 0x10, { 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 } };
static const Guid FT_VideoInfo = { 0x05589F80, 0xC356, 0x11CE, { 0xBF, 0x01, 0, 0xAA, 0, 0x55, 0x59, 0x5A } };
static const Guid FT_WaveFormatEx = { 0x05589F81, 0xC356, 0x11CE, { 0xBF, 0x01, 0, 0xAA, 0, 0x55, 0x59, 0x5A } };
static const Guid IID_IWMHeaderInfo = { 0x96406BDA, 0x2B2B, 0x11D3, { 0xB3, 0x6B, 0, 0xC0, 0x4F, 0x61, 0x08, 0xFF } };

// ---------------- INSSBuffer ----------------
typedef struct {
    ComObj base;
    uint32_t buffer;   // guest memory
    uint32_t length;
    uint32_t max_length;
} Sample;
static void sample_destroy(ComObj *object) {
    gfree(((Sample *)object)->buffer);
    free(object);
}
static uint32_t sb_GetLength(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wr32(M(1), ((Sample *)self)->length);
    return S_OK;
}
static uint32_t sb_SetLength(CPU *c, ComObj *self, const ComMethod *m) {
    Sample *sample = (Sample *)self;
    if (M(1) > sample->max_length)
        return E_INVALIDARG;
    sample->length = M(1);
    return S_OK;
}
static uint32_t sb_GetMaxLength(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wr32(M(1), ((Sample *)self)->max_length);
    return S_OK;
}
static uint32_t sb_GetBuffer(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wr32(M(1), ((Sample *)self)->buffer);
    return S_OK;
}
static uint32_t sb_GetBufferAndLength(CPU *c, ComObj *self, const ComMethod *m) {
    Sample *sample = (Sample *)self;
    if (M(1))
        wr32(M(1), sample->buffer);
    if (M(2))
        wr32(M(2), sample->length);
    return S_OK;
}
static const ComMethod sample_m[] = { COM_IUNKNOWN,
                                      { "GetLength", 2, sb_GetLength, 0, 0, 0 },
                                      { "SetLength", 2, sb_SetLength, 0, 0, 0 },
                                      { "GetMaxLength", 2, sb_GetMaxLength, 0, 0, 0 },
                                      { "GetBuffer", 2, sb_GetBuffer, 0, 0, 0 },
                                      { "GetBufferAndLength", 3, sb_GetBufferAndLength, 0, 0, 0 } };
static ComClass sample_cls = { "INSSBuffer", sizeof sample_m / sizeof *sample_m, sample_m, 0, sample_destroy };

// ---------------- the reader ----------------
typedef struct Queued {
    struct Queued *next;
    uint32_t buffer;   // guest memory
    uint32_t length;
    uint64_t time;   // 100 ns
    uint64_t duration;
    uint32_t flags;
} Queued;
typedef struct {
    int stream;   // FFmpeg stream index
    int video;   // 1 video, 0 audio
    int format;   // video: 0 YV12, 1 RGB32 (the output format the game chose)
    AVCodecContext *decoder;
    struct SwsContext *sws;
    SwrContext *swr;
    int width;
    int height;
    int channels;
    int rate;
    Queued *head;
    Queued *tail;
    int eof;
} Output;
typedef struct {
    ComObj base;
    CPU *cpu;
    uint32_t istream;   // guest IStream (OpenStream) or 0
    FILE *file;   // Open(filename)
    uint32_t io_buf;   // guest buffer for IStream::Read
    AVFormatContext *format_context;
    AVIOContext *avio;
    Output outputs[8];
    int output_count;
    int64_t duration;   // 100 ns
    int ended;
} Reader;

// guest IStream: 3 Read(pv, cb, *pcbRead), 5 Seek(LARGE_INTEGER, origin, ULARGE_INTEGER *), 12 Stat(STATSTG *, flags)
#define VT_ADD_REF 1
#define VT_RELEASE 2
#define ISTREAM_READ 3
#define ISTREAM_SEEK 5
#define ISTREAM_STAT 12
#define STATSTG_SIZE_FIELD 8   // cbSize
#define STATFLAG_NONAME 1
static uint32_t is_call(Reader *reader, int slot, int count, const uint32_t *args) {
    uint32_t vtable = rd32(reader->istream);
    uint32_t call_args[8];
    call_args[0] = reader->istream;
    for (int i = 0; i < count; i++)
        call_args[i + 1] = args[i];
    return guest_call(reader->cpu, rd32(vtable + 4u * (uint32_t)slot), count + 1, call_args);
}
#define IO_CHUNK 65536
static int io_read(void *opaque, uint8_t *buf, int size) {
    Reader *reader = opaque;
    if (reader->file) {
        size_t count = fread(buf, 1, (size_t)size, reader->file);
        return count ? (int)count : AVERROR_EOF;
    }
    if (size > IO_CHUNK)
        size = IO_CHUNK;
    uint32_t got = reader->io_buf + IO_CHUNK;   // the count goes right after the data buffer
    wr32(got, 0);
    uint32_t args[3] = { reader->io_buf, (uint32_t)size, got };
    uint32_t hr = is_call(reader, ISTREAM_READ, 3, args);
    uint32_t count = rd32(got);
    if ((int32_t)hr < 0 || count == 0)
        return AVERROR_EOF;
    memcpy(buf, G2H(reader->io_buf), count);
    return (int)count;
}
static int64_t io_seek(void *opaque, int64_t offset, int whence) {
    Reader *reader = opaque;
    if (reader->file) {
        if (whence == AVSEEK_SIZE) {
            long position = ftell(reader->file);
            fseek(reader->file, 0, SEEK_END);
            long size = ftell(reader->file);
            fseek(reader->file, position, SEEK_SET);
            return size;
        }
        return fseeko(reader->file, offset, whence & 3) ? -1 : ftello(reader->file);
    }
    uint32_t scratch = reader->io_buf + IO_CHUNK + 8;
    if (whence == AVSEEK_SIZE) {
        memset(G2H(scratch), 0, 80);
        uint32_t args[2] = { scratch, STATFLAG_NONAME };
        if ((int32_t)is_call(reader, ISTREAM_STAT, 2, args) < 0)
            return -1;
        return (int64_t)rd64(scratch + STATSTG_SIZE_FIELD);
    }
    // STREAM_SEEK_SET/CUR/END match
    uint32_t args[4] = { (uint32_t)offset, (uint32_t)((uint64_t)offset >> 32), (uint32_t)(whence & 3), scratch };
    if ((int32_t)is_call(reader, ISTREAM_SEEK, 4, args) < 0)
        return -1;
    return (int64_t)rd64(scratch);
}

static void out_flush(Output *output) {
    while (output->head) {
        Queued *queued = output->head;
        output->head = queued->next;
        gfree(queued->buffer);
        free(queued);
    }
    output->tail = NULL;
    output->eof = 0;
    if (output->decoder)
        avcodec_flush_buffers(output->decoder);
}
static void reader_close(Reader *reader) {
    for (int i = 0; i < reader->output_count; i++) {
        out_flush(&reader->outputs[i]);
        avcodec_free_context(&reader->outputs[i].decoder);
        if (reader->outputs[i].sws)
            sws_freeContext(reader->outputs[i].sws);
        swr_free(&reader->outputs[i].swr);
    }
    reader->output_count = 0;
    if (reader->format_context)
        avformat_close_input(&reader->format_context);
    if (reader->avio) {
        av_freep(&reader->avio->buffer);
        avio_context_free(&reader->avio);
    }
    if (reader->file) {
        fclose(reader->file);
        reader->file = NULL;
    }
    if (reader->istream) {
        uint32_t vt = rd32(reader->istream);
        guest_call(reader->cpu, rd32(vt + 4 * VT_RELEASE), 1, &reader->istream);
        reader->istream = 0;
    }
    if (reader->io_buf) {
        gfree(reader->io_buf);
        reader->io_buf = 0;
    }
}

static uint32_t reader_open(Reader *reader) {
    reader->io_buf = gmalloc(IO_CHUNK + 128);
    unsigned char *io_buffer = av_malloc(IO_CHUNK);
    reader->avio = avio_alloc_context(io_buffer, IO_CHUNK, 0, reader, io_read, NULL, io_seek);
    reader->format_context = avformat_alloc_context();
    reader->format_context->pb = reader->avio;
    if (avformat_open_input(&reader->format_context, NULL, NULL, NULL) < 0 ||
        avformat_find_stream_info(reader->format_context, NULL) < 0) {
        rt_log("[wmv] not a readable ASF/WMV stream");
        reader_close(reader);
        return E_FAIL;
    }
    // AV_TIME_BASE (us) -> 100 ns
    reader->duration = reader->format_context->duration > 0 ? reader->format_context->duration * 10 : 0;
    for (unsigned i = 0; i < reader->format_context->nb_streams && reader->output_count < 8; i++) {
        AVStream *stream = reader->format_context->streams[i];
        enum AVMediaType type = stream->codecpar->codec_type;
        if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO) {
            stream->discard = AVDISCARD_ALL;
            continue;
        }
        const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!codec) {
            rt_log("[wmv] no decoder for %s", avcodec_get_name(stream->codecpar->codec_id));
            stream->discard = AVDISCARD_ALL;
            continue;
        }
        Output *output = &reader->outputs[reader->output_count++];
        memset(output, 0, sizeof *output);
        output->stream = (int)i;
        output->video = type == AVMEDIA_TYPE_VIDEO;
        output->decoder = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(output->decoder, stream->codecpar);
        output->decoder->thread_count = 0;   // automatic frame/slice threads
        if (avcodec_open2(output->decoder, codec, NULL) < 0) {
            rt_log("[wmv] can't open the %s decoder", codec->name);
            reader->output_count--;
            continue;
        }
        if (output->video) {
            output->width = stream->codecpar->width;
            output->height = stream->codecpar->height;
        } else {
            output->channels =
                stream->codecpar->ch_layout.nb_channels > 2 ? 2 : stream->codecpar->ch_layout.nb_channels;
            output->rate = stream->codecpar->sample_rate;
        }
        rt_log("[wmv] output %d: stream %d (ASF #%d) %s %s %dx%d %d ch %d Hz", reader->output_count - 1, i, stream->id,
               output->video ? "video" : "audio", codec->name, output->width, output->height, output->channels,
               output->rate);
    }
    return reader->output_count ? S_OK : E_FAIL;
}

static void enqueue(Output *output, uint32_t buf, uint32_t length, uint64_t time, uint64_t duration, uint32_t flags) {
    Queued *queued = calloc(1, sizeof *queued);
    queued->buffer = buf;
    queued->length = length;
    queued->time = time;
    queued->duration = duration;
    queued->flags = flags;
    if (output->tail)
        output->tail->next = queued;
    else
        output->head = queued;
    output->tail = queued;
}
static uint64_t to_100ns(int64_t timestamp, AVRational time_base) {
    return timestamp == AV_NOPTS_VALUE ? 0 : (uint64_t)av_rescale_q(timestamp, time_base, (AVRational){ 1, 10000000 });
}

static void convert(Reader *reader, Output *output, AVFrame *frame) {
    AVRational time_base = reader->format_context->streams[output->stream]->time_base;
    uint64_t time = to_100ns(frame->best_effort_timestamp, time_base);
    uint64_t duration = to_100ns(frame->duration, time_base);
    if (output->video) {
        int w = output->width;
        int h = output->height;
        if (output->format == 0) {   // YV12: Y, then V, then U, pitch = width
            uint32_t luma_size = (uint32_t)(w * h);
            uint32_t chroma_size = (uint32_t)((w / 2) * (h / 2));
            uint32_t buffer = gmalloc(luma_size + 2 * chroma_size);
            uint8_t *dst = G2H(buffer);
            if (frame->format == AV_PIX_FMT_YUV420P) {
                for (int y = 0; y < h; y++)
                    memcpy(dst + y * w, frame->data[0] + y * frame->linesize[0], (size_t)w);
                for (int y = 0; y < h / 2; y++)
                    memcpy(dst + luma_size + y * (w / 2), frame->data[2] + y * frame->linesize[2], (size_t)(w / 2));
                for (int y = 0; y < h / 2; y++)
                    memcpy(dst + luma_size + chroma_size + y * (w / 2), frame->data[1] + y * frame->linesize[1],
                           (size_t)(w / 2));
            } else {
                output->sws = sws_getCachedContext(output->sws, frame->width, frame->height, frame->format, w, h,
                                                   AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
                uint8_t *planes[3] = { dst, dst + luma_size + chroma_size, dst + luma_size };
                int strides[3] = { w, w / 2, w / 2 };
                sws_scale(output->sws, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height, planes,
                          strides);
            }
            enqueue(output, buffer, luma_size + 2 * chroma_size, time, duration, frame->key_frame ? 1 : 0);
        } else {   // RGB32, bottom-up like a DIB
            uint32_t length = (uint32_t)(w * h * 4);
            uint32_t buffer = gmalloc(length);
            output->sws = sws_getCachedContext(output->sws, frame->width, frame->height, frame->format, w, h,
                                               AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
            uint8_t *dst = (uint8_t *)G2H(buffer) + (size_t)(h - 1) * (size_t)w * 4;
            uint8_t *planes[1] = { dst };
            int strides[1] = { -w * 4 };
            sws_scale(output->sws, (const uint8_t *const *)frame->data, frame->linesize, 0, frame->height, planes,
                      strides);
            enqueue(output, buffer, length, time, duration, frame->key_frame ? 1 : 0);
        }
    } else {
        if (!output->swr) {
            AVChannelLayout out_layout;
            av_channel_layout_default(&out_layout, output->channels);
            swr_alloc_set_opts2(&output->swr, &out_layout, AV_SAMPLE_FMT_S16, output->rate, &frame->ch_layout,
                                frame->format, frame->sample_rate, 0, NULL);
            swr_init(output->swr);
        }
        int max_samples = swr_get_out_samples(output->swr, frame->nb_samples);
        uint32_t buffer = gmalloc((uint32_t)(max_samples * output->channels * 2 + 16));
        uint8_t *dst[1] = { G2H(buffer) };
        int converted =
            swr_convert(output->swr, dst, max_samples, (const uint8_t **)frame->extended_data, frame->nb_samples);
        if (converted <= 0) {
            gfree(buffer);
            return;
        }
        if (!duration)
            duration = (uint64_t)converted * 10000000ull / (uint64_t)output->rate;
        enqueue(output, buffer, (uint32_t)(converted * output->channels * 2), time, duration, 1);
    }
}

static void drain(Reader *reader, Output *output, int send_eof) {
    AVFrame *frame = av_frame_alloc();
    if (send_eof)
        avcodec_send_packet(output->decoder, NULL);
    while (avcodec_receive_frame(output->decoder, frame) == 0) {
        convert(reader, output, frame);
        av_frame_unref(frame);
    }
    av_frame_free(&frame);
}

// read and decode until output `want` (or any, -1) has a sample; 0 when everything has ended
static int pump(Reader *reader, int want) {
    AVPacket *packet = av_packet_alloc();
    for (;;) {
        if (want >= 0 && reader->outputs[want].head)
            break;
        if (want < 0) {
            int any = 0;
            for (int i = 0; i < reader->output_count; i++)
                any |= reader->outputs[i].head != NULL;
            if (any)
                break;
        }
        if (reader->ended)
            break;
        int result = av_read_frame(reader->format_context, packet);
        if (result < 0) {   // end of the file: flush every decoder
            reader->ended = 1;
            for (int i = 0; i < reader->output_count; i++)
                drain(reader, &reader->outputs[i], 1);
            continue;
        }
        for (int i = 0; i < reader->output_count; i++)
            if (reader->outputs[i].stream == packet->stream_index) {
                if (avcodec_send_packet(reader->outputs[i].decoder, packet) == 0)
                    drain(reader, &reader->outputs[i], 0);
                break;
            }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    if (want >= 0)
        return reader->outputs[want].head != NULL;
    for (int i = 0; i < reader->output_count; i++)
        if (reader->outputs[i].head)
            return 1;
    return 0;
}

// ---------------- IWMOutputMediaProps ----------------
typedef struct {
    ComObj base;
    Reader *reader;
    int output_index;
    int format;
} Props;
// WM_MEDIA_TYPE (32-bit)
#define MEDIA_TYPE_MAJOR 0
#define MEDIA_TYPE_SUBTYPE 16
#define MEDIA_TYPE_FIXED_SIZE_SAMPLES 32
#define MEDIA_TYPE_TEMPORAL_COMPRESSION 36
#define MEDIA_TYPE_SAMPLE_SIZE 40
#define MEDIA_TYPE_FORMAT_TYPE 44
#define MEDIA_TYPE_UNKNOWN 60
#define MEDIA_TYPE_FORMAT_SIZE 64
#define MEDIA_TYPE_FORMAT 68
#define MEDIA_TYPE_SIZE 72
// VIDEOINFOHEADER: rcSource +0, rcTarget +16, dwBitRate +32, dwBitErrorRate +36, AvgTimePerFrame +40, bmiHeader +48
#define VIDEOINFO_SOURCE_RIGHT 8
#define VIDEOINFO_SOURCE_BOTTOM 12
#define VIDEOINFO_TARGET_RIGHT 24
#define VIDEOINFO_TARGET_BOTTOM 28
#define VIDEOINFO_TIME_PER_FRAME 40
#define VIDEOINFO_BITMAP_HEADER 48
#define VIDEOINFO_SIZE 88
// BITMAPINFOHEADER
#define BITMAP_HEADER_SIZE_FIELD 0
#define BITMAP_WIDTH 4
#define BITMAP_HEIGHT 8
#define BITMAP_PLANES 12
#define BITMAP_BIT_COUNT 14
#define BITMAP_COMPRESSION 16
#define BITMAP_IMAGE_SIZE 20
#define BITMAP_HEADER_SIZE 40
#define FOURCC_YV12 0x32315659u
#define BI_RGB 0
// WAVEFORMATEX
#define WAVEFORMAT_TAG 0
#define WAVEFORMAT_CHANNELS 2
#define WAVEFORMAT_RATE 4
#define WAVEFORMAT_BYTE_RATE 8
#define WAVEFORMAT_BLOCK_ALIGN 12
#define WAVEFORMAT_BITS 14
#define WAVEFORMAT_EXTRA_SIZE 16
#define WAVEFORMATEX_SIZE 18
#define WAVE_FORMAT_PCM 1
static int props_type(Props *props, uint32_t addr) {   // writes WM_MEDIA_TYPE + format block at addr; returns size
    Output *output = &props->reader->outputs[props->output_index];
    const uint32_t media_type_size = MEDIA_TYPE_SIZE;
    if (output->video) {
        uint32_t format_size = VIDEOINFO_SIZE;
        uint32_t size = media_type_size + format_size;
        if (!addr)
            return (int)size;
        memset(G2H(addr), 0, size);
        memcpy(G2H(addr + MEDIA_TYPE_MAJOR), &MT_Video, 16);
        memcpy(G2H(addr + MEDIA_TYPE_SUBTYPE), props->format == 0 ? &ST_YV12 : &ST_RGB32, 16);
        uint32_t image_size = props->format == 0 ? (uint32_t)(output->width * output->height * 3 / 2)
                                                 : (uint32_t)(output->width * output->height * 4);
        wr32(addr + MEDIA_TYPE_FIXED_SIZE_SAMPLES, 1);
        wr32(addr + MEDIA_TYPE_TEMPORAL_COMPRESSION, 0);
        wr32(addr + MEDIA_TYPE_SAMPLE_SIZE, image_size);
        memcpy(G2H(addr + MEDIA_TYPE_FORMAT_TYPE), &FT_VideoInfo, 16);
        wr32(addr + MEDIA_TYPE_UNKNOWN, 0);
        wr32(addr + MEDIA_TYPE_FORMAT_SIZE, format_size);
        wr32(addr + MEDIA_TYPE_FORMAT, addr + media_type_size);
        uint32_t video_info = addr + media_type_size;   // VIDEOINFOHEADER
        wr32(video_info + VIDEOINFO_SOURCE_RIGHT, (uint32_t)output->width);
        wr32(video_info + VIDEOINFO_SOURCE_BOTTOM, (uint32_t)output->height);
        wr32(video_info + VIDEOINFO_TARGET_RIGHT, (uint32_t)output->width);
        wr32(video_info + VIDEOINFO_TARGET_BOTTOM, (uint32_t)output->height);
        AVRational frame_rate = props->reader->format_context->streams[output->stream]->avg_frame_rate;
        wr64(video_info + VIDEOINFO_TIME_PER_FRAME,
             frame_rate.num ? (uint64_t)(10000000.0 * frame_rate.den / frame_rate.num) : 333333);
        uint32_t bitmap_header = video_info + VIDEOINFO_BITMAP_HEADER;
        wr32(bitmap_header + BITMAP_HEADER_SIZE_FIELD, BITMAP_HEADER_SIZE);
        wr32(bitmap_header + BITMAP_WIDTH, (uint32_t)output->width);
        wr32(bitmap_header + BITMAP_HEIGHT, (uint32_t)output->height);
        wr16(bitmap_header + BITMAP_PLANES, 1);
        wr16(bitmap_header + BITMAP_BIT_COUNT, props->format == 0 ? 12 : 32);
        wr32(bitmap_header + BITMAP_COMPRESSION, props->format == 0 ? FOURCC_YV12 : BI_RGB);
        wr32(bitmap_header + BITMAP_IMAGE_SIZE, image_size);
        return (int)size;
    }
    uint32_t format_size = WAVEFORMATEX_SIZE;
    uint32_t size = media_type_size + format_size;
    if (!addr)
        return (int)size;
    memset(G2H(addr), 0, size);
    memcpy(G2H(addr + MEDIA_TYPE_MAJOR), &MT_Audio, 16);
    memcpy(G2H(addr + MEDIA_TYPE_SUBTYPE), &ST_PCM, 16);
    wr32(addr + MEDIA_TYPE_FIXED_SIZE_SAMPLES, 1);
    wr32(addr + MEDIA_TYPE_TEMPORAL_COMPRESSION, 0);
    wr32(addr + MEDIA_TYPE_SAMPLE_SIZE, (uint32_t)(output->channels * 2));
    memcpy(G2H(addr + MEDIA_TYPE_FORMAT_TYPE), &FT_WaveFormatEx, 16);
    wr32(addr + MEDIA_TYPE_FORMAT_SIZE, format_size);
    wr32(addr + MEDIA_TYPE_FORMAT, addr + media_type_size);
    uint32_t wave_format = addr + media_type_size;   // WAVEFORMATEX
    wr16(wave_format + WAVEFORMAT_TAG, WAVE_FORMAT_PCM);
    wr16(wave_format + WAVEFORMAT_CHANNELS, (uint16_t)output->channels);
    wr32(wave_format + WAVEFORMAT_RATE, (uint32_t)output->rate);
    wr32(wave_format + WAVEFORMAT_BYTE_RATE, (uint32_t)(output->rate * output->channels * 2));
    wr16(wave_format + WAVEFORMAT_BLOCK_ALIGN, (uint16_t)(output->channels * 2));
    wr16(wave_format + WAVEFORMAT_BITS, 16);
    wr16(wave_format + WAVEFORMAT_EXTRA_SIZE, 0);
    return (int)size;
}
static uint32_t mp_GetType(CPU *c, ComObj *self, const ComMethod *m) {
    Props *props = (Props *)self;
    if (M(1))
        memcpy(G2H(M(1)), props->reader->outputs[props->output_index].video ? &MT_Video : &MT_Audio, 16);
    return S_OK;
}
static uint32_t mp_GetMediaType(CPU *c, ComObj *self, const ComMethod *m) {
    Props *props = (Props *)self;
    uint32_t need = (uint32_t)props_type(props, 0);
    if (!M(2))
        return E_INVALIDARG;
    if (!M(1)) {
        wr32(M(2), need);
        return S_OK;
    }
    if (rd32(M(2)) < need) {
        wr32(M(2), need);
        return ASF_E_BUFFERTOOSMALL;
    }
    props_type(props, M(1));
    wr32(M(2), need);
    return S_OK;
}
static uint32_t mp_SetMediaType(CPU *c, ComObj *self, const ComMethod *m) {
    Props *props = (Props *)self;
    if (!M(1))
        return E_INVALIDARG;
    Guid subtype;
    memcpy(&subtype, G2H(M(1) + 16), 16);
    if (!memcmp(&subtype, &ST_YV12, 16))
        props->format = 0;
    else if (!memcmp(&subtype, &ST_RGB32, 16))
        props->format = 1;
    return S_OK;
}
static uint32_t mp_name(CPU *c, ComObj *self, const ComMethod *m) {
    Props *props = (Props *)self;
    const char *name = props->reader->outputs[props->output_index].video ? "Video" : "Audio";
    uint32_t len = (uint32_t)strlen(name) + 1;
    if (!M(2))
        return E_INVALIDARG;
    if (!M(1)) {
        wr16(M(2), (uint16_t)len);
        return S_OK;
    }
    if (rd16(M(2)) < len) {
        wr16(M(2), (uint16_t)len);
        return ASF_E_BUFFERTOOSMALL;
    }
    for (uint32_t i = 0; i < len; i++)
        wr16(M(1) + 2 * i, (uint8_t)name[i]);
    return S_OK;
}
static const ComMethod props_m[] = { COM_IUNKNOWN,
                                     { "GetType", 2, mp_GetType, 0, 0, 0 },
                                     { "GetMediaType", 3, mp_GetMediaType, 0, 0, 0 },
                                     { "SetMediaType", 2, mp_SetMediaType, 0, 0, 0 },
                                     { "GetStreamGroupName", 3, mp_name, 0, 0, 0 },
                                     { "GetConnectionName", 3, mp_name, 0, 0, 0 } };
static ComClass props_cls = { "IWMOutputMediaProps", sizeof props_m / sizeof *props_m, props_m, 0, NULL };
static uint32_t new_props(Reader *reader, int output_index, int format) {
    Props *props = calloc(1, sizeof *props);
    props->reader = reader;
    props->output_index = output_index;
    props->format = format;
    return com_wrap(&props->base, &props_cls);
}

// ---------------- IWMHeaderInfo ----------------
typedef struct {
    ComObj base;
    Reader *reader;
} Header;
// GetAttributeByName(WORD *pwStreamNum, LPCWSTR name, WMT_ATTR_DATATYPE *type, BYTE *value, WORD *pcbLength)
static uint32_t hi_GetAttributeByName(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = ((Header *)self)->reader;
    char name[64];
    w_to_utf8(gp(M(2)), name, sizeof name);
    uint32_t type;
    uint32_t length;
    uint64_t value;
    if (!strcmp(name, "Duration")) {   // WMT_TYPE_QWORD
        type = 4;
        length = 8;
        value = (uint64_t)reader->duration;
    } else if (!strcmp(name, "Seekable") || !strcmp(name, "Stridable")) {   // WMT_TYPE_BOOL
        type = 2;
        length = 4;
        value = 1;
    } else
        return ASF_E_NOTFOUND;
    if (M(3))
        wr32(M(3), type);
    if (!M(5))
        return E_INVALIDARG;
    if (!M(4)) {
        wr16(M(5), (uint16_t)length);
        return S_OK;
    }
    if (rd16(M(5)) < length) {
        wr16(M(5), (uint16_t)length);
        return ASF_E_BUFFERTOOSMALL;
    }
    if (length == 8)
        wr64(M(4), value);
    else
        wr32(M(4), (uint32_t)value);
    wr16(M(5), (uint16_t)length);
    return S_OK;
}
static uint32_t hi_GetAttributeCount(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(2))
        wr16(M(2), 2);
    return S_OK;
}
static const ComMethod header_m[] = { COM_IUNKNOWN,
                                      { "GetAttributeCount", 3, hi_GetAttributeCount, 0, 0, 0 },
                                      { "GetAttributeByIndex", 8, NULL, ASF_E_NOTFOUND, 0, 0 },
                                      { "GetAttributeByName", 6, hi_GetAttributeByName, 0, 0, 0 },
                                      { "SetAttribute", 6, NULL, E_FAIL, 0, 0 },
                                      { "GetMarkerCount", 2, NULL, E_FAIL, 0, 0 },
                                      { "GetMarker", 5, NULL, E_FAIL, 0, 0 },
                                      { "AddMarker", 3, NULL, E_FAIL, 0, 0 },
                                      { "RemoveMarker", 2, NULL, E_FAIL, 0, 0 },
                                      { "GetScriptCount", 2, NULL, E_FAIL, 0, 0 },
                                      { "GetScript", 7, NULL, E_FAIL, 0, 0 },
                                      { "AddScript", 5, NULL, E_FAIL, 0, 0 },
                                      { "RemoveScript", 2, NULL, E_FAIL, 0, 0 } };
static ComClass header_cls = { "IWMHeaderInfo", sizeof header_m / sizeof *header_m, header_m, 0, NULL };

// ---------------- IWMSyncReader ----------------
static int out_of_stream(Reader *reader, uint32_t asf_stream) {
    for (int i = 0; i < reader->output_count; i++)
        if ((uint32_t)reader->format_context->streams[reader->outputs[i].stream]->id == asf_stream)
            return i;
    return -1;
}
static uint32_t sr_QueryInterface(CPU *c, ComObj *self, const ComMethod *m) {
    Guid iid;
    memcpy(&iid, G2H(M(1)), 16);
    if (!memcmp(&iid, &IID_IWMHeaderInfo, 12)) {   // IWMHeaderInfo, 2, 3 share the first 12 bytes' layout family
        Header *header = calloc(1, sizeof *header);
        header->reader = (Reader *)self;
        wr32(M(2), com_wrap(&header->base, &header_cls));
        return S_OK;
    }
    return com_QueryInterface(c, self, m);
}
static uint32_t sr_Open(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    char win_path[1024];
    char host_path[1200];
    w_to_utf8(gp(M(1)), win_path, sizeof win_path);
    reader->cpu = c;
    reader->file = fopen(rt_host_path(win_path, host_path, sizeof host_path), "rb");
    if (!reader->file)
        return HRESULT_FILE_NOT_FOUND;
    return reader_open(reader);
}
static uint32_t sr_OpenStream(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (!M(1))
        return E_INVALIDARG;
    reader->cpu = c;
    reader->istream = M(1);
    uint32_t vt = rd32(reader->istream);
    guest_call(c, rd32(vt + 4 * VT_ADD_REF), 1, &reader->istream);
    return reader_open(reader);
}
static uint32_t sr_Close(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    reader->cpu = c;
    reader_close(reader);
    return S_OK;
}
// SetRange(QWORD cnsStartTime, LONGLONG cnsDuration)
static uint32_t sr_SetRange(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (!reader->format_context)
        return E_FAIL;
    reader->cpu = c;
    uint64_t start = ARG64(1);
    av_seek_frame(reader->format_context, -1, (int64_t)(start / 10), AVSEEK_FLAG_BACKWARD);
    for (int i = 0; i < reader->output_count; i++)
        out_flush(&reader->outputs[i]);
    reader->ended = 0;
    return S_OK;
}
// GetNextSample(WORD wStreamNum, INSSBuffer **, QWORD *time, QWORD *duration, DWORD *flags,
// DWORD *output, WORD *stream)
static uint32_t sr_GetNextSample(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (!reader->format_context)
        return E_FAIL;
    reader->cpu = c;
    int want = (M(1) & 0xFFFF) ? out_of_stream(reader, M(1) & 0xFFFF) : -1;
    if ((M(1) & 0xFFFF) && want < 0)
        return E_INVALIDARG;
    if (!pump(reader, want))
        return NS_E_NO_MORE_SAMPLES;
    int output_index = want;
    if (output_index < 0) {   // any stream: the earliest queued sample
        uint64_t best = UINT64_MAX;
        for (int i = 0; i < reader->output_count; i++)
            if (reader->outputs[i].head && reader->outputs[i].head->time < best) {
                best = reader->outputs[i].head->time;
                output_index = i;
            }
    }
    Output *output = &reader->outputs[output_index];
    Queued *queued = output->head;
    output->head = queued->next;
    if (!output->head)
        output->tail = NULL;
    Sample *sample = calloc(1, sizeof *sample);
    sample->buffer = queued->buffer;
    sample->length = queued->length;
    sample->max_length = queued->length;
    if (M(2))
        wr32(M(2), com_wrap(&sample->base, &sample_cls));
    else
        sample_destroy(&sample->base);
    if (M(3))
        wr64(M(3), queued->time);
    if (M(4))
        wr64(M(4), queued->duration);
    if (M(5))
        wr32(M(5), queued->flags);
    if (M(6))
        wr32(M(6), (uint32_t)output_index);
    if (M(7))
        wr16(M(7), (uint16_t)reader->format_context->streams[output->stream]->id);
    free(queued);
    static int samples_delivered;
    if (rt_verbose && (++samples_delivered == 1 || samples_delivered % 100 == 0))
        rt_log("[wmv] %d samples delivered", samples_delivered);
    return S_OK;
}
static uint32_t sr_ok(CPU *c, ComObj *self, const ComMethod *m) {
    return S_OK;
}
static uint32_t sr_GetOutputCount(CPU *c, ComObj *self, const ComMethod *m) {
    if (M(1))
        wr32(M(1), (uint32_t)((Reader *)self)->output_count);
    return S_OK;
}
static uint32_t sr_GetOutputProps(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (M(1) >= (uint32_t)reader->output_count || !M(2))
        return E_INVALIDARG;
    wr32(M(2), new_props(reader, (int)M(1), reader->outputs[M(1)].format));
    return S_OK;
}
static uint32_t sr_SetOutputProps(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (M(1) >= (uint32_t)reader->output_count)
        return E_INVALIDARG;
    Props *host_path = (Props *)com_host(M(2));
    if (!host_path)
        return NS_E_INVALID_OUTPUT_FORMAT;
    reader->outputs[M(1)].format = host_path->format;
    return S_OK;
}
static uint32_t sr_GetOutputFormatCount(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (M(1) >= (uint32_t)reader->output_count)
        return E_INVALIDARG;
    if (M(2))
        wr32(M(2), reader->outputs[M(1)].video ? 2 : 1);   // video: YV12, RGB32; audio: PCM
    return S_OK;
}
static uint32_t sr_GetOutputFormat(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (M(1) >= (uint32_t)reader->output_count || !M(3))
        return E_INVALIDARG;
    if (M(2) >= (reader->outputs[M(1)].video ? 2u : 1u))
        return E_INVALIDARG;
    wr32(M(3), new_props(reader, (int)M(1), (int)M(2)));
    return S_OK;
}
static uint32_t sr_GetOutputNumberForStream(CPU *c, ComObj *self, const ComMethod *m) {
    int output_index = out_of_stream((Reader *)self, M(1) & 0xFFFF);
    if (output_index < 0)
        return E_INVALIDARG;
    if (M(2))
        wr32(M(2), (uint32_t)output_index);
    return S_OK;
}
static uint32_t sr_GetStreamNumberForOutput(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (M(1) >= (uint32_t)reader->output_count)
        return E_INVALIDARG;
    if (M(2))
        wr16(M(2), (uint16_t)reader->format_context->streams[reader->outputs[M(1)].stream]->id);
    return S_OK;
}
static uint32_t sr_GetMaxOutputSampleSize(CPU *c, ComObj *self, const ComMethod *m) {
    Reader *reader = (Reader *)self;
    if (M(1) >= (uint32_t)reader->output_count)
        return E_INVALIDARG;
    Output *output_index = &reader->outputs[M(1)];
    if (M(2))
        wr32(M(2), output_index->video ? (uint32_t)(output_index->width * output_index->height * 4)
                                       : (uint32_t)(output_index->rate * output_index->channels * 2));
    return S_OK;
}
static void reader_destroy(ComObj *output_index) {
    Reader *reader = (Reader *)output_index;
    reader->cpu = rt_cpu();
    reader_close(reader);
    free(reader);
}
static const ComMethod reader_m[] = {
    { "QueryInterface", 3, sr_QueryInterface, 0, 0, 0 },
    { "AddRef", 1, com_AddRef, 0, 0, 0 },
    { "Release", 1, com_Release, 0, 0, 0 },
    { "Open", 2, sr_Open, 0, 0, 0 },
    { "Close", 1, sr_Close, 0, 0, 0 },
    { "SetRange", 5, sr_SetRange, 0, 0, 0 },
    { "SetRangeByFrame", 6, NULL, E_FAIL, 0, 0 },
    { "GetNextSample", 8, sr_GetNextSample, 0, 0, 0 },
    { "SetStreamsSelected", 4, sr_ok, 0, 0, 0 },
    { "GetStreamSelected", 3, NULL, E_FAIL, 0, 0 },
    { "SetReadStreamSamples", 3, sr_ok, 0, 0, 0 },
    { "GetReadStreamSamples", 3, NULL, E_FAIL, 0, 0 },
    { "GetOutputSetting", 6, NULL, E_FAIL, 0, 0 },
    { "SetOutputSetting", 6, sr_ok, 0, 0, 0 },
    { "GetOutputCount", 2, sr_GetOutputCount, 0, 0, 0 },
    { "GetOutputProps", 3, sr_GetOutputProps, 0, 0, 0 },
    { "SetOutputProps", 3, sr_SetOutputProps, 0, 0, 0 },
    { "GetOutputFormatCount", 3, sr_GetOutputFormatCount, 0, 0, 0 },
    { "GetOutputFormat", 4, sr_GetOutputFormat, 0, 0, 0 },
    { "GetOutputNumberForStream", 3, sr_GetOutputNumberForStream, 0, 0, 0 },
    { "GetStreamNumberForOutput", 3, sr_GetStreamNumberForOutput, 0, 0, 0 },
    { "GetMaxOutputSampleSize", 3, sr_GetMaxOutputSampleSize, 0, 0, 0 },
    { "GetMaxStreamSampleSize", 3, sr_GetMaxOutputSampleSize, 0, 0, 0 },
    { "OpenStream", 2, sr_OpenStream, 0, 0, 0 },
};
static ComClass reader_cls = { "IWMSyncReader", sizeof reader_m / sizeof *reader_m, reader_m, 0, reader_destroy };

// WMCreateSyncReader(IUnknown *pUnkCert, DWORD dwRights, IWMSyncReader **ppSyncReader)
SHIM(wmvcore_WMCreateSyncReader, 3) {
    if (!ARG(2))
        return E_INVALIDARG;
    Reader *reader = calloc(1, sizeof *reader);
    wr32(ARG(2), com_wrap(&reader->base, &reader_cls));
    if (rt_verbose)
        rt_log("[wmv] WMCreateSyncReader -> 0x%x", rd32(ARG(2)));
    return S_OK;
}
