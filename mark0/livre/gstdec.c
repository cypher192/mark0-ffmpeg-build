/*
 * Decodificadores que só chamam o GStreamer do sistema (H.264, H.265 e AAC no Linux), para a versão livre do Castelo de
 * Cobertas: nenhum código de decodificação desses formatos vai neste FFmpeg; quem decodifica são os plugins instalados
 * na máquina. O GStreamer é carregado na hora (dlopen): sem ele, o resto do FFmpeg funciona igual.
 *
 * This file is meant to be built as part of FFmpeg.
 *
 * FFmpeg is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * FFmpeg is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with FFmpeg; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include <dlfcn.h>
#include <stdint.h>

#include "config_components.h"
#include "libavutil/bprint.h"
#include "libavutil/channel_layout.h"
#include "libavutil/imgutils.h"
#include "libavutil/mem.h"
#include "libavutil/thread.h"
#include "libavutil/time.h"
#include "avcodec.h"
#include "bsf.h"
#include "codec_internal.h"
#include "decode.h"
#include "internal.h"
#include "sistema_ps.h"

/* ---- O pouco da interface do GStreamer 1.x que se usa aqui; ela é estável em toda a série 1.x. ---- */

typedef struct GError { uint32_t domain; int code; char *message; } GError;

// Só para ler e escrever os tempos, que o GStreamer não oferece por função.
typedef struct GstBufferPublic {
    struct {
        size_t type;
        int refcount, lockstate;
        unsigned flags;
        void *copy, *dispose, *free;
        unsigned priv_uint;
        void *priv_pointer;
    } mini_object;
    void *pool;
    uint64_t pts, dts, duration, offset, offset_end;
} GstBufferPublic;

typedef struct GstMapInfo {
    void *memory;
    int flags;
    uint8_t *data;
    size_t size, maxsize;
    void *user_data[4], *reserved[4];
} GstMapInfo;

#define GST_CLOCK_TIME_NONE UINT64_MAX
#define GST_SECOND          UINT64_C(1000000000)
#define GST_MAP_READ        1
#define GST_STATE_NULL      1
#define GST_STATE_PLAYING   4
#define GST_STATE_CHANGE_FAILURE 0
#define GST_MESSAGE_ERROR   (1 << 1)
#define GST_PAD_SINK        2
#define GST_FACTORY_DECODER 1
#define GST_RANK_MARGINAL   64
#define GST_FORMAT_TIME     3

#define GST_FUNCS(X)                                                                        \
    X(gst, int,          gst_init_check, (int *, char ***, GError **))                      \
    X(gst, void *,       gst_parse_launch, (const char *, GError **))                       \
    X(gst, void *,       gst_bin_get_by_name, (void *, const char *))                       \
    X(gst, int,          gst_element_set_state, (void *, int))                              \
    X(gst, void *,       gst_element_get_bus, (void *))                                     \
    X(gst, void *,       gst_bus_timed_pop_filtered, (void *, uint64_t, int))               \
    X(gst, void,         gst_message_parse_error, (void *, GError **, char **))             \
    X(gst, void,         gst_mini_object_unref, (void *))                                   \
    X(gst, void *,       gst_mini_object_ref, (void *))                                     \
    X(gst, void,         gst_object_unref, (void *))                                        \
    X(gst, void *,       gst_caps_from_string, (const char *))                              \
    X(gst, void *,       gst_caps_get_structure, (void *, unsigned))                        \
    X(gst, int,          gst_structure_get_int, (void *, const char *, int *))              \
    X(gst, const char *, gst_structure_get_string, (void *, const char *))                  \
    X(gst, const void *, gst_structure_get_value, (void *, const char *))                   \
    X(gst, uint64_t,     gst_value_get_bitmask, (const void *))                             \
    X(gst, void *,       gst_element_factory_list_get_elements, (uint64_t, int))            \
    X(gst, void *,       gst_element_factory_list_filter, (void *, const void *, int, int)) \
    X(gst, void,         gst_plugin_feature_list_free, (void *))                            \
    X(gst, void *,       gst_buffer_new_allocate, (void *, size_t, void *))                 \
    X(gst, size_t,       gst_buffer_fill, (void *, size_t, const void *, size_t))           \
    X(gst, int,          gst_buffer_map, (void *, GstMapInfo *, int))                       \
    X(gst, void,         gst_buffer_unmap, (void *, GstMapInfo *))                          \
    X(gst, void *,       gst_sample_get_buffer, (void *))                                   \
    X(gst, void *,       gst_sample_get_caps, (void *))                                     \
    X(app, void,         gst_app_src_set_caps, (void *, const void *))                      \
    X(app, int,          gst_app_src_push_buffer, (void *, void *))                         \
    X(app, int,          gst_app_src_end_of_stream, (void *))                               \
    X(app, uint64_t,     gst_app_src_get_current_level_bytes, (void *))                     \
    X(app, void *,       gst_app_sink_try_pull_sample, (void *, uint64_t))                  \
    X(app, int,          gst_app_sink_is_eos, (void *))                                     \
    X(glib, void,        g_error_free, (GError *))                                          \
    X(glib, void,        g_free, (void *))

static struct {
#define X(lib, ret, name, args) ret (*name) args;
    GST_FUNCS(X)
#undef X
    uint64_t (*gst_app_src_get_current_level_buffers)(void *);  // só no 1.20 ou mais novo
    int ok;
    char error[256];
} G;

static void load_gst(void)
{
    // Ficam carregadas até o fim do processo: o GStreamer não pode ser descarregado.
    void *glib = dlopen("libglib-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
    void *gst  = dlopen("libgstreamer-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
    void *app  = dlopen("libgstapp-1.0.so.0", RTLD_NOW | RTLD_LOCAL);
    GError *err = NULL;

    if (!glib || !gst || !app) {
        snprintf(G.error, sizeof(G.error), "este Linux não tem o GStreamer 1.x instalado");
        return;
    }
#define X(lib, ret, name, args)                                                             \
    if (!(*(void **)&G.name = dlsym(lib, #name))) {                                         \
        snprintf(G.error, sizeof(G.error), "GStreamer sem " #name);                         \
        return;                                                                             \
    }
    GST_FUNCS(X)
#undef X
    *(void **)&G.gst_app_src_get_current_level_buffers = dlsym(app, "gst_app_src_get_current_level_buffers");
    if (!G.gst_init_check(NULL, NULL, &err)) {
        snprintf(G.error, sizeof(G.error), "o GStreamer não iniciou: %s", err ? err->message : "?");
        if (err)
            G.g_error_free(err);
        return;
    }
    G.ok = 1;
}

static AVOnce gst_once = AV_ONCE_INIT;

/* ---- decodificador ---- */

#define MAX_PENDING 64
#define MAX_QUEUED  8                   // pacotes esperando na entrada do GStreamer
#define NO_OUTPUT_LIMIT (15 * 1000000)  // sem nada sair no fim do fluxo, desiste
static const AVRational gst_tb = { 1, 1000000000 };
// Os tempos do GStreamer não têm sinal, e o som do MP4 começa um pouco antes do zero.
#define PTS_OFFSET ((int64_t)(3600 * GST_SECOND))

typedef struct GstDecContext {
    void *pipeline, *src, *sink, *bus;
    void *caps;                         // da última saída, para reler só quando muda
    AVPacket *pkt;
    int have_pkt, draining;
    int have_pts;                       // algum pacote trouxe tempo; se não, o GStreamer inventa um a partir do zero
    int64_t last_progress;
    char caps_str[8192];

    enum AVPixelFormat pix_fmt;
    int w, h, interlaced, tff;
    int channels, rate;

    // Arquivos sem tempo de exibição (AVI): os tempos de decodificação, que saem em ordem crescente.
    int64_t pending[MAX_PENDING];
    int nb_pending;
} GstDecContext;

static AVRational stream_tb(AVCodecContext *avctx)
{
    return avctx->pkt_timebase.num ? avctx->pkt_timebase : (AVRational){ 1, AV_TIME_BASE };
}

static void close_pipeline(GstDecContext *c)
{
    if (c->caps)
        G.gst_mini_object_unref(c->caps);
    if (c->pipeline)
        G.gst_element_set_state(c->pipeline, GST_STATE_NULL);
    if (c->src)
        G.gst_object_unref(c->src);
    if (c->sink)
        G.gst_object_unref(c->sink);
    if (c->bus)
        G.gst_object_unref(c->bus);
    if (c->pipeline)
        G.gst_object_unref(c->pipeline);
    c->caps = c->pipeline = c->src = c->sink = c->bus = NULL;
}

static av_cold int gstdec_close(AVCodecContext *avctx)
{
    GstDecContext *c = avctx->priv_data;
    close_pipeline(c);
    av_packet_free(&c->pkt);
    return 0;
}

static int open_pipeline(AVCodecContext *avctx)
{
    GstDecContext *c = avctx->priv_data;
    int video = avctx->codec_type == AVMEDIA_TYPE_VIDEO;
    GError *err = NULL;
    void *caps;

    c->pipeline = G.gst_parse_launch(video
        ? "appsrc name=src format=time max-bytes=0 ! decodebin ! videoconvert ! video/x-raw,format=(string){I420,I420_10LE} ! "
          "appsink name=sink sync=false max-buffers=4 enable-last-sample=false"
        : "appsrc name=src format=time max-bytes=0 ! decodebin ! audioconvert ! audio/x-raw,format=F32LE,layout=interleaved ! "
          "appsink name=sink sync=false max-buffers=16 enable-last-sample=false", &err);
    if (err) {
        av_log(avctx, AV_LOG_ERROR, "o GStreamer não montou o decodificador: %s\n", err->message);
        G.g_error_free(err);
        close_pipeline(c);
        return AVERROR_DECODER_NOT_FOUND;
    }
    if (!c->pipeline)
        return AVERROR_EXTERNAL;
    c->src  = G.gst_bin_get_by_name(c->pipeline, "src");
    c->sink = G.gst_bin_get_by_name(c->pipeline, "sink");
    c->bus  = G.gst_element_get_bus(c->pipeline);
    caps = G.gst_caps_from_string(c->caps_str);
    if (!c->src || !c->sink || !c->bus || !caps) {
        if (caps)
            G.gst_mini_object_unref(caps);
        close_pipeline(c);
        return AVERROR_EXTERNAL;
    }
    G.gst_app_src_set_caps(c->src, caps);
    G.gst_mini_object_unref(caps);
    if (G.gst_element_set_state(c->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        av_log(avctx, AV_LOG_ERROR, "o GStreamer não iniciou o decodificador\n");
        close_pipeline(c);
        return AVERROR_EXTERNAL;
    }
    c->last_progress = av_gettime_relative();
    return 0;
}

// Há plugin instalado que aceite isto?
static int have_decoder(const char *caps_str)
{
    void *caps = G.gst_caps_from_string(caps_str), *all, *ok;
    int found;

    if (!caps)
        return 0;
    all = G.gst_element_factory_list_get_elements(GST_FACTORY_DECODER, GST_RANK_MARGINAL);
    ok = G.gst_element_factory_list_filter(all, caps, GST_PAD_SINK, 0);
    found = ok != NULL;
    G.gst_plugin_feature_list_free(ok);
    G.gst_plugin_feature_list_free(all);
    G.gst_mini_object_unref(caps);
    return found;
}

static const char *profile_name(enum AVCodecID id, const SistemaPS *p)
{
    if (id == AV_CODEC_ID_H264)
        switch (p->profile) {
        case 66:  return "baseline";
        case 77:  return "main";
        case 100: return "high";
        case 110: return "high-10";
        case 122: return "high-4:2:2";
        case 244: return "high-4:4:4";
        }
    else
        switch (p->profile) {
        case 1: return "main";
        case 2: return "main-10";
        case 4: return p->chroma == 3 ? "main-444" : p->chroma == 2 ? "main-422-10" : "main-12";
        }
    return NULL;
}

static int video_caps(AVCodecContext *avctx, SistemaPS *info)
{
    GstDecContext *c = avctx->priv_data;
    // Depois do filtro (*_mp4toannexb), que põe os parâmetros do MP4 e do MKV na forma do fluxo.
    AVCodecParameters *par = avctx->internal->bsf ? avctx->internal->bsf->par_out : NULL;
    int h264 = avctx->codec_id == AV_CODEC_ID_H264;

    snprintf(c->caps_str, sizeof(c->caps_str), "video/x-h26%c,stream-format=(string)byte-stream,alignment=(string)au", h264 ? '4' : '5');
    if (par && par->extradata_size) {
        H2645Packet pkt = { 0 };
        HEVCParamSets vps = { 0 };
        if (ff_h2645_packet_split(&pkt, par->extradata, par->extradata_size, avctx, 0, avctx->codec_id, 0) >= 0)
            for (int i = 0; i < pkt.nb_nals; i++) {
                H2645NAL *n = &pkt.nals[i];
                if (n->nuh_layer_id > 0)
                    continue;
                if (!h264 && n->type == HEVC_NAL_VPS)
                    ff_hevc_decode_nal_vps(&n->gb, avctx, &vps);
                else if (n->type == (h264 ? H264_NAL_SPS : HEVC_NAL_SPS) && !info->valid)
                    sistema_parse_sps(avctx, n, &vps, info);
            }
        ff_h2645_packet_uninit(&pkt);
        ff_hevc_ps_uninit(&vps);
    }
    return 0;
}

static void audio_caps(AVCodecContext *avctx)
{
    GstDecContext *c = avctx->priv_data;
    AVBPrint b;

    av_bprint_init_for_buffer(&b, c->caps_str, sizeof(c->caps_str));
    av_bprintf(&b, "audio/mpeg,mpegversion=(int)4,framed=(boolean)true,stream-format=(string)%s",
               avctx->extradata_size >= 2 ? "raw" : "adts");
    if (avctx->extradata_size >= 2) {
        if (avctx->sample_rate > 0)
            av_bprintf(&b, ",rate=(int)%d", avctx->sample_rate);
        if (avctx->ch_layout.nb_channels > 0)
            av_bprintf(&b, ",channels=(int)%d", avctx->ch_layout.nb_channels);
        av_bprintf(&b, ",codec_data=(buffer)");
        for (int i = 0; i < FFMIN(avctx->extradata_size, 1024); i++)
            av_bprintf(&b, "%02x", avctx->extradata[i]);
    }
}

static av_cold int gstdec_init(AVCodecContext *avctx)
{
    GstDecContext *c = avctx->priv_data;
    int video = avctx->codec_type == AVMEDIA_TYPE_VIDEO;
    char *name = c->caps_str;
    SistemaPS info = { 0 };

    if (!(c->pkt = av_packet_alloc()))
        return AVERROR(ENOMEM);
    ff_thread_once(&gst_once, load_gst);
    if (!G.ok) {
        av_log(avctx, AV_LOG_ERROR, "%s\n", G.error);
        return AVERROR_DECODER_NOT_FOUND;
    }
    if (video)
        video_caps(avctx, &info);
    else
        audio_caps(avctx);
    if (!have_decoder(name)) {
        av_log(avctx, AV_LOG_ERROR, "o GStreamer deste Linux não tem plugin para %s\n", avcodec_get_name(avctx->codec_id));
        return AVERROR_DECODER_NOT_FOUND;
    }
    if (video) {
        const char *profile = info.valid ? profile_name(avctx->codec_id, &info) : NULL;
        if (profile) {
            char with_profile[sizeof(c->caps_str) + 64];
            snprintf(with_profile, sizeof(with_profile), "%s,profile=(string)%s", c->caps_str, profile);
            if (!have_decoder(with_profile)) {
                av_log(avctx, AV_LOG_ERROR, "nenhum plugin do GStreamer aceita %s no perfil %s\n",
                       avcodec_get_name(avctx->codec_id), profile);
                return AVERROR_PATCHWELCOME;
            }
        }
        avctx->pix_fmt = info.depth > 8 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
        avctx->has_b_frames = FFMAX(avctx->has_b_frames, info.reorder);
        sistema_set_colors(avctx, &info);
    } else
        avctx->sample_fmt = AV_SAMPLE_FMT_FLT;
    return open_pipeline(avctx);
}

static void push_dts(GstDecContext *c, int64_t v)
{
    int i;
    if (c->nb_pending == MAX_PENDING)
        memmove(c->pending, c->pending + 1, --c->nb_pending * sizeof(*c->pending));
    for (i = c->nb_pending++; i > 0 && c->pending[i - 1] > v; i--)
        c->pending[i] = c->pending[i - 1];
    c->pending[i] = v;
}

static uint64_t to_gst(AVCodecContext *avctx, int64_t v)
{
    if (v == AV_NOPTS_VALUE)
        return GST_CLOCK_TIME_NONE;
    v = av_rescale_q(v, stream_tb(avctx), gst_tb) + PTS_OFFSET;
    return v < 0 ? 0 : v;
}

static int send_packet(AVCodecContext *avctx)
{
    GstDecContext *c = avctx->priv_data;
    void *buf = G.gst_buffer_new_allocate(NULL, c->pkt->size, NULL);
    GstBufferPublic *b = buf;

    if (!buf)
        return AVERROR(ENOMEM);
    G.gst_buffer_fill(buf, 0, c->pkt->data, c->pkt->size);
    b->pts = to_gst(avctx, c->pkt->pts);
    b->dts = to_gst(avctx, c->pkt->dts);
    c->have_pts |= c->pkt->pts != AV_NOPTS_VALUE;
    if (c->pkt->duration > 0)
        b->duration = av_rescale_q(c->pkt->duration, stream_tb(avctx), gst_tb);
    if (c->pkt->pts == AV_NOPTS_VALUE && c->pkt->dts != AV_NOPTS_VALUE)
        push_dts(c, c->pkt->dts);
    av_packet_unref(c->pkt);
    c->have_pkt = 0;
    c->last_progress = av_gettime_relative();
    return G.gst_app_src_push_buffer(c->src, buf) ? AVERROR_EXTERNAL : 0;   // fica com o buffer
}

static int input_full(GstDecContext *c)
{
    if (G.gst_app_src_get_current_level_buffers)
        return G.gst_app_src_get_current_level_buffers(c->src) >= MAX_QUEUED;
    return G.gst_app_src_get_current_level_bytes(c->src) > 0;
}

// Erro que o GStreamer avisou, ou 0.
static int check_bus(AVCodecContext *avctx)
{
    GstDecContext *c = avctx->priv_data;
    void *msg = G.gst_bus_timed_pop_filtered(c->bus, 0, GST_MESSAGE_ERROR);
    GError *err = NULL;
    char *debug = NULL;

    if (!msg)
        return 0;
    G.gst_message_parse_error(msg, &err, &debug);
    av_log(avctx, AV_LOG_ERROR, "o decodificador de %s do GStreamer falhou: %s\n",
           avcodec_get_name(avctx->codec_id), err ? err->message : "?");
    if (debug)
        av_log(avctx, AV_LOG_VERBOSE, "%s\n", debug);
    if (err)
        G.g_error_free(err);
    G.g_free(debug);
    G.gst_mini_object_unref(msg);
    return AVERROR_EXTERNAL;
}

static int read_caps(AVCodecContext *avctx, void *caps)
{
    GstDecContext *c = avctx->priv_data;
    void *s;

    if (!caps)
        return AVERROR_EXTERNAL;
    if (caps == c->caps)
        return 0;
    s = G.gst_caps_get_structure(caps, 0);
    if (avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        const char *f = G.gst_structure_get_string(s, "format");
        const char *il = G.gst_structure_get_string(s, "interlace-mode");
        const char *order = G.gst_structure_get_string(s, "field-order");
        c->pix_fmt = f && !strcmp(f, "I420_10LE") ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
        c->interlaced = il && !strcmp(il, "interleaved");
        c->tff = !order || strcmp(order, "bottom-field-first");
        if (!G.gst_structure_get_int(s, "width", &c->w) || !G.gst_structure_get_int(s, "height", &c->h) ||
            c->w <= 0 || c->h <= 0 || c->w > 16384 || c->h > 16384)
            return AVERROR_EXTERNAL;
    } else {
        const void *mask = G.gst_structure_get_value(s, "channel-mask");
        uint64_t m = mask ? G.gst_value_get_bitmask(mask) : 0;
        if (!G.gst_structure_get_int(s, "rate", &c->rate) || !G.gst_structure_get_int(s, "channels", &c->channels) ||
            c->rate <= 0 || c->rate > 768000 || c->channels <= 0 || c->channels > 64)
            return AVERROR_EXTERNAL;
        avctx->sample_rate = c->rate;
        av_channel_layout_uninit(&avctx->ch_layout);
        if (av_popcount64(m) != c->channels || av_channel_layout_from_mask(&avctx->ch_layout, m) < 0)
            av_channel_layout_default(&avctx->ch_layout, c->channels);
    }
    if (c->caps)
        G.gst_mini_object_unref(c->caps);
    c->caps = G.gst_mini_object_ref(caps);
    return 0;
}

static int copy_video(AVCodecContext *avctx, AVFrame *frame, const GstMapInfo *map)
{
    GstDecContext *c = avctx->priv_data;
    // Sem outra combinação, o GStreamer usa linhas de múltiplos de 4 bytes e altura par.
    int bps = c->pix_fmt == AV_PIX_FMT_YUV420P10LE ? 2 : 1, rows = FFALIGN(c->h, 2), ret;
    int stride = FFALIGN(c->w * bps, 4), cstride = FFALIGN((c->w + 1) / 2 * bps, 4);
    size_t luma = (size_t)stride * rows, chroma = (size_t)cstride * (rows / 2);
    uint8_t *src[4] = { map->data, map->data + luma, map->data + luma + chroma };
    int linesize[4] = { stride, cstride, cstride };

    if (map->size < luma + 2 * chroma) {
        av_log(avctx, AV_LOG_ERROR, "quadro do GStreamer menor que o anunciado\n");
        return AVERROR_EXTERNAL;
    }
    if (avctx->width != c->w || avctx->height != c->h || avctx->pix_fmt != c->pix_fmt) {
        if ((ret = ff_set_dimensions(avctx, c->w, c->h)) < 0)
            return ret;
        avctx->pix_fmt = c->pix_fmt;
    }
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    av_image_copy2(frame->data, frame->linesize, src, linesize, c->pix_fmt, c->w, c->h);
    if (c->interlaced)
        frame->flags |= AV_FRAME_FLAG_INTERLACED | (c->tff ? AV_FRAME_FLAG_TOP_FIELD_FIRST : 0);
    return 0;
}

static int copy_audio(AVCodecContext *avctx, AVFrame *frame, const GstMapInfo *map)
{
    GstDecContext *c = avctx->priv_data;
    int block = 4 * c->channels, ret;

    frame->nb_samples = map->size / block;
    if (!frame->nb_samples)
        return AVERROR(EAGAIN);
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    memcpy(frame->data[0], map->data, (size_t)frame->nb_samples * block);
    return 0;
}

// Um quadro (ou bloco de som). EAGAIN = nada pronto em [wait] ns.
static int receive_output(AVCodecContext *avctx, AVFrame *frame, uint64_t wait)
{
    GstDecContext *c = avctx->priv_data;
    void *sample = G.gst_app_sink_try_pull_sample(c->sink, wait), *buf;
    GstMapInfo map = { 0 };
    uint64_t pts;
    int ret;

    if (!sample)
        return AVERROR(EAGAIN);
    c->last_progress = av_gettime_relative();
    buf = G.gst_sample_get_buffer(sample);
    if ((ret = read_caps(avctx, G.gst_sample_get_caps(sample))) < 0)
        goto end;
    if (!buf || !G.gst_buffer_map(buf, &map, GST_MAP_READ)) {
        ret = AVERROR_EXTERNAL;
        goto end;
    }
    ret = avctx->codec_type == AVMEDIA_TYPE_VIDEO ? copy_video(avctx, frame, &map) : copy_audio(avctx, frame, &map);
    G.gst_buffer_unmap(buf, &map);
    if (ret < 0)
        goto end;
    pts = ((GstBufferPublic *)buf)->pts;
    frame->pts = frame->pkt_dts = AV_NOPTS_VALUE;
    if (c->nb_pending) {
        frame->pts = c->pending[0];
        memmove(c->pending, c->pending + 1, --c->nb_pending * sizeof(*c->pending));
    } else if (c->have_pts && pts != GST_CLOCK_TIME_NONE)
        frame->pts = av_rescale_q((int64_t)pts - PTS_OFFSET, gst_tb, stream_tb(avctx));
end:
    G.gst_mini_object_unref(sample);
    return ret;
}

static int gstdec_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    GstDecContext *c = avctx->priv_data;
    int ret, full;

    if (!c->pipeline && !c->draining && (ret = open_pipeline(avctx)) < 0)
        return ret;                     // depois de um salto
    for (;;) {
        full = c->draining || (c->have_pkt && input_full(c));
        ret = receive_output(avctx, frame, full ? 5 * GST_SECOND / 1000 : 0);
        if (ret != AVERROR(EAGAIN))
            return ret;
        if ((ret = check_bus(avctx)) < 0)
            return ret;
        if (c->draining && G.gst_app_sink_is_eos(c->sink))
            return AVERROR_EOF;
        if (full) {
            if (av_gettime_relative() - c->last_progress > NO_OUTPUT_LIMIT) {
                av_log(avctx, AV_LOG_ERROR, "o decodificador do GStreamer parou de responder\n");
                return c->draining ? AVERROR_EOF : AVERROR_EXTERNAL;
            }
            continue;
        }
        if (!c->have_pkt) {
            ret = ff_decode_get_packet(avctx, c->pkt);
            if (ret == AVERROR_EOF) {
                G.gst_app_src_end_of_stream(c->src);
                c->last_progress = av_gettime_relative();
                c->draining = 1;
                continue;
            }
            if (ret < 0)
                return ret;
            if (!c->pkt->size) {
                av_packet_unref(c->pkt);
                continue;
            }
            c->have_pkt = 1;
            continue;                   // confere antes se há lugar na entrada
        }
        if ((ret = send_packet(avctx)) < 0) {
            int e = check_bus(avctx);
            return e < 0 ? e : ret;
        }
    }
}

static av_cold void gstdec_flush(AVCodecContext *avctx)
{
    GstDecContext *c = avctx->priv_data;
    // Refeito no próximo pacote: serve também para depois do fim do fluxo.
    close_pipeline(c);
    av_packet_unref(c->pkt);
    c->have_pkt = c->have_pts = c->draining = c->nb_pending = 0;
}

#define GST_DECODER(TYPE, NAME, ID, BSFS, CAPS)                                 \
    const FFCodec ff_ ## NAME ## _gst_decoder = {                               \
        .p.name         = #NAME "_gst",                                         \
        CODEC_LONG_NAME(#ID " via GStreamer"),                                  \
        .p.type         = AVMEDIA_TYPE_ ## TYPE,                                \
        .p.id           = AV_CODEC_ID_ ## ID,                                   \
        .priv_data_size = sizeof(GstDecContext),                                \
        .init           = gstdec_init,                                          \
        .close          = gstdec_close,                                         \
        .flush          = gstdec_flush,                                         \
        FF_CODEC_RECEIVE_FRAME_CB(gstdec_receive_frame),                        \
        .bsfs           = BSFS,                                                 \
        .p.capabilities = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_DR1 | CAPS,         \
        .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP | FF_CODEC_CAP_NOT_INIT_THREADSAFE, \
        .p.wrapper_name = "gstreamer",                                          \
    }

#if CONFIG_H264_GST_DECODER
GST_DECODER(VIDEO, h264, H264, "h264_mp4toannexb", 0);
#endif
#if CONFIG_HEVC_GST_DECODER
GST_DECODER(VIDEO, hevc, HEVC, "hevc_mp4toannexb", 0);
#endif
#if CONFIG_AAC_GST_DECODER
// CHANNEL_CONF: abre sem a taxa e faz o leitor do arquivo decodificar um bloco, de onde vêm a taxa e os canais de verdade.
GST_DECODER(AUDIO, aac, AAC, NULL, AV_CODEC_CAP_CHANNEL_CONF);
#endif
