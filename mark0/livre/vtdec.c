/*
 * Decodificadores que só chamam o VideoToolbox do macOS (H.264 e H.265), para a versão livre do Castelo de Cobertas:
 * nenhum código de decodificação desses formatos vai neste FFmpeg; quem decodifica é o sistema operacional. O AAC usa o
 * aac_at do próprio FFmpeg, que chama o AudioToolbox.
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

#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>

#include "config.h"
#include "config_components.h"
#include "libavutil/imgutils.h"
#include "libavutil/intreadwrite.h"
#include "libavutil/mem.h"
#include "avcodec.h"
#include "bsf.h"
#include "codec_internal.h"
#include "decode.h"
#include "internal.h"
#include "sistema_ps.h"

#define MAX_QUEUE 20
#define MAX_PS    64

typedef struct ParamSet {
    int type, id, size;
    uint8_t *data;
} ParamSet;

typedef struct Saida {
    CVPixelBufferRef buf;
    int64_t order, pts;
    int key;
} Saida;

typedef struct VTDecContext {
    CMVideoFormatDescriptionRef fmt;
    VTDecompressionSessionRef session;
    OSType session_pixfmt;

    H2645Packet split;
    HEVCParamSets vps;                  // só os VPS, para ler o SPS do H.265
    ParamSet ps[MAX_PS];
    int nb_ps, ps_changed;
    SistemaPS info;

    AVCodecParserContext *parser;       // ordem de exibição dos arquivos sem tempo de exibição (AVI)
    int64_t epoch;
    int64_t pending[MAX_QUEUE * 2];
    int nb_pending;

    AVPacket *pkt;
    Saida queue[MAX_QUEUE];
    int nb_queue, draining, decoded, failures;
} VTDecContext;

typedef struct Resultado {
    OSStatus status;
    CVPixelBufferRef buf;
} Resultado;

static void vt_output(void *opaque, void *ref, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef buf,
                      CMTime pts, CMTime duration)
{
    Resultado *r = ref;
    if (!r)
        return;
    r->status = status;
    if (buf && !r->buf)
        r->buf = CVPixelBufferRetain(buf);
}

static void close_session(VTDecContext *c)
{
    if (c->session) {
        VTDecompressionSessionInvalidate(c->session);
        CFRelease(c->session);
    }
    c->session = NULL;
}

static void clear_queue(VTDecContext *c)
{
    for (int i = 0; i < c->nb_queue; i++)
        CVPixelBufferRelease(c->queue[i].buf);
    c->nb_queue = 0;
}

static av_cold int vtdec_close(AVCodecContext *avctx)
{
    VTDecContext *c = avctx->priv_data;

    clear_queue(c);
    close_session(c);
    if (c->fmt)
        CFRelease(c->fmt);
    c->fmt = NULL;
    for (int i = 0; i < c->nb_ps; i++)
        av_freep(&c->ps[i].data);
    c->nb_ps = 0;
    ff_h2645_packet_uninit(&c->split);
    ff_hevc_ps_uninit(&c->vps);
    if (c->parser)
        av_parser_close(c->parser);
    c->parser = NULL;
    av_packet_free(&c->pkt);
    return 0;
}

static int vt_error(AVCodecContext *avctx, const char *what, OSStatus st)
{
    av_log(avctx, AV_LOG_ERROR, "%s de %s do macOS falhou (%d)\n", what, avcodec_get_name(avctx->codec_id), (int)st);
    switch (st) {
    case kVTCouldNotFindVideoDecoderErr:
    case kVTVideoDecoderNotAvailableNowErr:
        return AVERROR_DECODER_NOT_FOUND;
    case kVTVideoDecoderUnsupportedDataFormatErr:
    case kVTPixelTransferNotSupportedErr:
        return AVERROR_PATCHWELCOME;
    default:
        return AVERROR_EXTERNAL;
    }
}

static int is_ps(AVCodecContext *avctx, int type)
{
    return avctx->codec_id == AV_CODEC_ID_H264 ? type == H264_NAL_SPS || type == H264_NAL_PPS
                                               : type == HEVC_NAL_VPS || type == HEVC_NAL_SPS || type == HEVC_NAL_PPS;
}

// Guarda um VPS/SPS/PPS; troca o de mesmo tipo e número.
static int store_ps(AVCodecContext *avctx, H2645NAL *nal)
{
    VTDecContext *c = avctx->priv_data;
    int h264 = avctx->codec_id == AV_CODEC_ID_H264, id, i;
    GetBitContext gb = nal->gb;
    uint8_t *copy;

    if (nal->nuh_layer_id > 0)
        return 0;
    if (!h264 && nal->type == HEVC_NAL_VPS) {
        id = show_bits(&gb, 4);
        ff_hevc_decode_nal_vps(&gb, avctx, &c->vps);
    } else if (nal->type == (h264 ? H264_NAL_SPS : HEVC_NAL_SPS)) {
        SistemaPS s;
        int ret = sistema_parse_sps(avctx, nal, &c->vps, &s);
        if (ret < 0)
            return ret;
        id = s.id;
        c->info = s;
    } else
        id = get_ue_golomb_long(&gb);

    for (i = 0; i < c->nb_ps; i++)
        if (c->ps[i].type == nal->type && c->ps[i].id == id)
            break;
    if (i < c->nb_ps && c->ps[i].size == nal->raw_size && !memcmp(c->ps[i].data, nal->raw_data, nal->raw_size))
        return 0;
    if (i == MAX_PS)
        return AVERROR_INVALIDDATA;
    if (!(copy = av_memdup(nal->raw_data, nal->raw_size)))
        return AVERROR(ENOMEM);
    if (i == c->nb_ps)
        c->nb_ps++;
    else
        av_free(c->ps[i].data);
    c->ps[i] = (ParamSet){ nal->type, id, nal->raw_size, copy };
    c->ps_changed = 1;
    return 0;
}

static int split(AVCodecContext *avctx, const uint8_t *data, int size)
{
    VTDecContext *c = avctx->priv_data;
    return ff_h2645_packet_split(&c->split, data, size, avctx, 0, avctx->codec_id, 0);
}

static int create_session(AVCodecContext *avctx)
{
    VTDecContext *c = avctx->priv_data;
    int full = c->info.vui.video_signal_type_present_flag && c->info.vui.video_full_range_flag;
    int32_t pf = c->info.depth > 8 ? (full ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange)
                                   : (full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    VTDecompressionOutputCallbackRecord cb = { vt_output, avctx };
    CFMutableDictionaryRef attrs, spec;
    CFNumberRef num;
    OSStatus st;

    if (c->session && c->session_pixfmt == pf && VTDecompressionSessionCanAcceptFormatDescription(c->session, c->fmt))
        return 0;
    close_session(c);
    attrs = CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    spec  = CFDictionaryCreateMutable(NULL, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    num   = CFNumberCreate(NULL, kCFNumberSInt32Type, &pf);
    if (!attrs || !spec || !num) {
        st = kVTAllocationFailedErr;
    } else {
        CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, num);
        // Pela placa quando dá; se não, o decodificador do sistema no processador.
        CFDictionarySetValue(spec, CFSTR("EnableHardwareAcceleratedVideoDecoder"), kCFBooleanTrue);
        st = VTDecompressionSessionCreate(NULL, c->fmt, spec, attrs, &cb, &c->session);
    }
    if (num)
        CFRelease(num);
    if (attrs)
        CFRelease(attrs);
    if (spec)
        CFRelease(spec);
    if (st) {
        c->session = NULL;
        return vt_error(avctx, "o decodificador", st);
    }
    c->session_pixfmt = pf;
    return 0;
}

// Refaz a descrição do formato e a sessão quando os parâmetros mudam. EAGAIN = ainda faltam parâmetros.
static int configure(AVCodecContext *avctx)
{
    VTDecContext *c = avctx->priv_data;
    int h264 = avctx->codec_id == AV_CODEC_ID_H264, n = 0, have[3] = { h264 };
    const int order[3] = { HEVC_NAL_VPS, h264 ? H264_NAL_SPS : HEVC_NAL_SPS, h264 ? H264_NAL_PPS : HEVC_NAL_PPS };
    const uint8_t *data[MAX_PS];
    size_t size[MAX_PS];
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus st;

    if (!c->ps_changed && c->session)
        return 0;
    for (int k = h264; k < 3; k++)
        for (int i = 0; i < c->nb_ps; i++)
            if (c->ps[i].type == order[k]) {
                data[n] = c->ps[i].data;
                size[n++] = c->ps[i].size;
                have[k] = 1;
            }
    if (!have[0] || !have[1] || !have[2])
        return AVERROR(EAGAIN);
    if (h264)
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, data, size, 4, &fmt);
    else if (__builtin_available(macOS 10.13, *))
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, data, size, 4, NULL, &fmt);
    else {
        av_log(avctx, AV_LOG_ERROR, "este macOS não tem H.265 (precisa do 10.13 ou mais novo)\n");
        return AVERROR_DECODER_NOT_FOUND;
    }
    if (st) {
        av_log(avctx, AV_LOG_ERROR, "o macOS não aceitou os parâmetros do vídeo (%d)\n", (int)st);
        return AVERROR_PATCHWELCOME;
    }
    if (c->fmt)
        CFRelease(c->fmt);
    c->fmt = fmt;
    c->ps_changed = 0;
    avctx->has_b_frames = FFMAX(avctx->has_b_frames, FFMIN(c->info.reorder, MAX_QUEUE - 2));
    sistema_set_colors(avctx, &c->info);
    return create_session(avctx);
}

static av_cold int vtdec_init(AVCodecContext *avctx)
{
    VTDecContext *c = avctx->priv_data;
    // Depois do filtro (*_mp4toannexb), que põe os parâmetros do MP4 e do MKV na forma do fluxo.
    AVCodecParameters *par = avctx->internal->bsf ? avctx->internal->bsf->par_out : NULL;
    int ret;

    if (!(c->pkt = av_packet_alloc()))
        return AVERROR(ENOMEM);
    avctx->pix_fmt = AV_PIX_FMT_NV12;
    if (!par || !par->extradata_size)
        return 0;                       // os parâmetros vêm no primeiro quadro
    if ((ret = split(avctx, par->extradata, par->extradata_size)) < 0)
        return ret;
    for (int i = 0; i < c->split.nb_nals; i++)
        if (is_ps(avctx, c->split.nals[i].type) && (ret = store_ps(avctx, &c->split.nals[i])) < 0)
            return ret;
#if ARCH_X86
    // O Mac Intel cria o decodificador e só depois recusa cada quadro; no Apple Silicon funciona.
    if (avctx->codec_id == AV_CODEC_ID_H264 && c->info.depth > 8) {
        av_log(avctx, AV_LOG_ERROR, "o decodificador H.264 deste Mac só aceita 8 bits\n");
        return AVERROR_PATCHWELCOME;
    }
#endif
    if (c->info.depth > 8)
        avctx->pix_fmt = AV_PIX_FMT_P010;
    ret = configure(avctx);
    return ret == AVERROR(EAGAIN) ? 0 : ret;
}

static void push(VTDecContext *c, Saida s)
{
    int i = c->nb_queue++;
    for (; i > 0 && c->queue[i - 1].order > s.order; i--)
        c->queue[i] = c->queue[i - 1];
    c->queue[i] = s;
}

static void push_pending(VTDecContext *c, int64_t v)
{
    int i;
    if (c->nb_pending == FF_ARRAY_ELEMS(c->pending))
        memmove(c->pending, c->pending + 1, --c->nb_pending * sizeof(*c->pending));
    for (i = c->nb_pending++; i > 0 && c->pending[i - 1] > v; i--)
        c->pending[i] = c->pending[i - 1];
    c->pending[i] = v;
}

// Ordem de exibição de um pacote sem tempo de exibição: o número do quadro dentro do trecho desde o último quadro inicial.
static int64_t poc_order(AVCodecContext *avctx, int idr)
{
    VTDecContext *c = avctx->priv_data;
    uint8_t *out;
    int n;

    if (!c->parser) {
        if (!(c->parser = av_parser_init(avctx->codec_id)))
            return c->epoch++ << 32;
        c->parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
    }
    av_parser_parse2(c->parser, avctx, &out, &n, c->pkt->data, c->pkt->size, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
    if (idr)
        c->epoch++;
    return c->epoch * (INT64_C(1) << 32) + c->parser->output_picture_number;
}

static int decode_packet(AVCodecContext *avctx)
{
    VTDecContext *c = avctx->priv_data;
    int h264 = avctx->codec_id == AV_CODEC_ID_H264, ret, idr = 0;
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    Resultado res = { 0 };
    size_t total = 0, sample_size;
    uint8_t *buf, *p;
    OSStatus st;
    Saida s;

    if ((ret = split(avctx, c->pkt->data, c->pkt->size)) < 0)
        return ret;
    for (int i = 0; i < c->split.nb_nals; i++) {
        H2645NAL *n = &c->split.nals[i];
        if (is_ps(avctx, n->type)) {
            if ((ret = store_ps(avctx, n)) < 0)
                av_log(avctx, AV_LOG_WARNING, "parâmetros do vídeo ilegíveis\n");
        } else if (n->nuh_layer_id <= 0) {
            total += 4 + n->raw_size;
            idr |= h264 ? n->type == H264_NAL_IDR_SLICE : n->type >= HEVC_NAL_BLA_W_LP && n->type <= HEVC_NAL_IDR_N_LP;
        }
    }
    if ((ret = configure(avctx)) < 0)
        return ret == AVERROR(EAGAIN) ? AVERROR_INVALIDDATA : ret;
    if (!total)
        return 0;

    if (!(buf = CFAllocatorAllocate(NULL, total, 0)))
        return AVERROR(ENOMEM);
    p = buf;
    for (int i = 0; i < c->split.nb_nals; i++) {
        H2645NAL *n = &c->split.nals[i];
        if (is_ps(avctx, n->type) || n->nuh_layer_id > 0)
            continue;
        AV_WB32(p, n->raw_size);
        memcpy(p + 4, n->raw_data, n->raw_size);
        p += 4 + n->raw_size;
    }
    // O bloco passa a ser dono de buf.
    st = CMBlockBufferCreateWithMemoryBlock(NULL, buf, total, NULL, NULL, 0, total, 0, &block);
    if (st) {
        CFAllocatorDeallocate(NULL, buf);
        return AVERROR(ENOMEM);
    }
    sample_size = total;
    st = CMSampleBufferCreate(NULL, block, TRUE, NULL, NULL, c->fmt, 1, 0, NULL, 1, &sample_size, &sample);
    if (!st) {
        // Sem a opção assíncrona, a imagem já saiu quando a chamada volta.
        st = VTDecompressionSessionDecodeFrame(c->session, sample, 0, &res, NULL);
        if (!st)
            VTDecompressionSessionWaitForAsynchronousFrames(c->session);
        else if (st == kVTInvalidSessionErr) {
            close_session(c);           // o sistema derrubou a sessão (troca de placa, suspensão): refaz e tenta de novo
            if (!create_session(avctx)) {
                st = VTDecompressionSessionDecodeFrame(c->session, sample, 0, &res, NULL);
                if (!st)
                    VTDecompressionSessionWaitForAsynchronousFrames(c->session);
            }
        }
        CFRelease(sample);
    }
    CFRelease(block);
    if (!st)
        st = res.status;
    if (!res.buf) {
        if (!st)
            return 0;                   // quadro que não se mostra
        c->failures++;
        // Um quadro que depende de outro anterior ao ponto do salto falha e é normal; se nenhum saiu, o formato não serve.
        if (!c->decoded && (st == kVTVideoDecoderUnsupportedDataFormatErr || c->failures > 60))
            return vt_error(avctx, "o decodificador", st);
        av_log(avctx, AV_LOG_WARNING, "quadro recusado pelo macOS (%d)\n", (int)st);
        return 0;
    }
    c->decoded++;
    s.buf = res.buf;
    s.pts = c->pkt->pts;
    s.key = !!(c->pkt->flags & AV_PKT_FLAG_KEY);
    if (c->pkt->pts != AV_NOPTS_VALUE)
        s.order = c->pkt->pts;
    else {
        s.order = poc_order(avctx, idr);
        if (c->pkt->dts != AV_NOPTS_VALUE)
            push_pending(c, c->pkt->dts);
    }
    push(c, s);
    return 0;
}

static int output(AVCodecContext *avctx, AVFrame *frame)
{
    VTDecContext *c = avctx->priv_data;
    Saida s = c->queue[0];
    OSType t = CVPixelBufferGetPixelFormatType(s.buf);
    int ten = t == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange || t == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    enum AVPixelFormat pf = ten ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    int bw = CVPixelBufferGetWidth(s.buf), bh = CVPixelBufferGetHeight(s.buf), ret;
    CGRect r = CVImageBufferGetCleanRect(s.buf);
    int w = r.size.width, h = r.size.height, x = r.origin.x, y = bh - (int)r.origin.y - h;
    uint8_t *src[4] = { 0 };
    int linesize[4] = { 0 };

    memmove(c->queue, c->queue + 1, --c->nb_queue * sizeof(*c->queue));
    if (w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > bw || y + h > bh) {
        w = bw; h = bh; x = y = 0;
    }
    x &= ~1;
    y &= ~1;
    if (avctx->width != w || avctx->height != h || avctx->pix_fmt != pf) {
        if ((ret = ff_set_dimensions(avctx, w, h)) < 0)
            goto end;
        avctx->pix_fmt = pf;
    }
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        goto end;
    if (CVPixelBufferLockBaseAddress(s.buf, kCVPixelBufferLock_ReadOnly)) {
        ret = AVERROR_EXTERNAL;
        goto end;
    }
    for (int i = 0; i < 2; i++) {
        linesize[i] = CVPixelBufferGetBytesPerRowOfPlane(s.buf, i);
        src[i] = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(s.buf, i) + (size_t)linesize[i] * (i ? y / 2 : y) + (size_t)x * (ten + 1);
    }
    av_image_copy2(frame->data, frame->linesize, src, linesize, pf, w, h);
    CVPixelBufferUnlockBaseAddress(s.buf, kCVPixelBufferLock_ReadOnly);
    frame->pkt_dts = AV_NOPTS_VALUE;
    frame->pts = s.pts;
    if (s.pts == AV_NOPTS_VALUE && c->nb_pending) {
        frame->pts = c->pending[0];
        memmove(c->pending, c->pending + 1, --c->nb_pending * sizeof(*c->pending));
    }
    if (s.key) {
        frame->flags |= AV_FRAME_FLAG_KEY;
        frame->pict_type = AV_PICTURE_TYPE_I;
    }
    ret = 0;
end:
    CVPixelBufferRelease(s.buf);
    return ret;
}

static int vtdec_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    VTDecContext *c = avctx->priv_data;

    for (;;) {
        int ret;
        if (c->nb_queue && (c->draining || c->nb_queue > FFMIN(c->info.reorder, MAX_QUEUE - 2)))
            return output(avctx, frame);
        if (c->draining)
            return AVERROR_EOF;
        ret = ff_decode_get_packet(avctx, c->pkt);
        if (ret == AVERROR_EOF) {
            c->draining = 1;
            continue;
        }
        if (ret < 0)
            return ret;
        ret = c->pkt->size ? decode_packet(avctx) : 0;
        av_packet_unref(c->pkt);
        if (ret < 0)
            return ret;
    }
}

static av_cold void vtdec_flush(AVCodecContext *avctx)
{
    VTDecContext *c = avctx->priv_data;
    if (c->session)
        VTDecompressionSessionWaitForAsynchronousFrames(c->session);
    clear_queue(c);
    if (c->parser)
        av_parser_close(c->parser);
    c->parser = NULL;
    c->draining = c->nb_pending = c->failures = 0;
}

#define VT_DECODER(NAME, ID)                                                    \
    const FFCodec ff_ ## NAME ## _vt_decoder = {                                \
        .p.name         = #NAME "_vt",                                          \
        CODEC_LONG_NAME(#ID " via VideoToolbox"),                               \
        .p.type         = AVMEDIA_TYPE_VIDEO,                                   \
        .p.id           = AV_CODEC_ID_ ## ID,                                   \
        .priv_data_size = sizeof(VTDecContext),                                 \
        .init           = vtdec_init,                                           \
        .close          = vtdec_close,                                          \
        .flush          = vtdec_flush,                                          \
        FF_CODEC_RECEIVE_FRAME_CB(vtdec_receive_frame),                         \
        .bsfs           = #NAME "_mp4toannexb",                                 \
        .p.capabilities = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_DR1,                \
        .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP | FF_CODEC_CAP_NOT_INIT_THREADSAFE, \
        .p.wrapper_name = "videotoolbox",                                       \
    }

#if CONFIG_H264_VT_DECODER
VT_DECODER(h264, H264);
#endif
#if CONFIG_HEVC_VT_DECODER
VT_DECODER(hevc, HEVC);
#endif
