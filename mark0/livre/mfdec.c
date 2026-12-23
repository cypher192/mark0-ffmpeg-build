/*
 * Decodificadores que só chamam o Media Foundation do Windows (H.264, H.265 e AAC), para a versão livre do Castelo de
 * Cobertas: nenhum código de decodificação desses formatos vai neste FFmpeg; quem decodifica é o sistema operacional.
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

#define COBJMACROS
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0602
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif

#include "config_components.h"
#include "mf_utils.h"
#include "compat/w32dlfcn.h"
#include "libavutil/imgutils.h"
#include "libavutil/mem.h"
#include "libavutil/pixdesc.h"
#include "avcodec.h"
#include "bsf.h"
#include "codec_internal.h"
#include "decode.h"
#include "internal.h"
#include "sistema_ps.h"

#define TICKS_PER_S 10000000            // unidade de tempo do Media Foundation: 100 ns
#define MAX_PENDING 64
static const AVRational mf_tb = { 1, TICKS_PER_S };

typedef struct MFDecContext {
    HMODULE library, ole32;
    MFFunctions f;
    int started;
    void *mta_cookie;
    IMFTransform *mft;
    DWORD in_id, out_id;
    MFT_OUTPUT_STREAM_INFO out_info;
    int out_ready;
    AVPacket *pkt;                      // pacote que o MFT ainda não aceitou
    int have_pkt, draining;
    int configured;                     // 0 = AAC com cabeçalho próprio (ADTS): o formato vem no primeiro pacote

    // vídeo, do formato de saída atual
    enum AVPixelFormat pix_fmt;
    int coded_w, coded_h, stride, crop_x, crop_y, w, h;
    // som, do formato de saída atual
    enum AVSampleFormat sample_fmt;
    int channels;

    // Arquivos sem tempo de exibição (AVI): os tempos de decodificação, que saem em ordem crescente.
    int64_t pending[MAX_PENDING];
    int nb_pending;
    int64_t last_in, last_out;          // som: tempo do último pacote entregue e do último bloco que saiu
} MFDecContext;

static av_cold int mfdec_close(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;

    av_packet_free(&c->pkt);
    if (c->mft)
        IMFTransform_Release(c->mft);
    c->mft = NULL;
    if (c->started)
        c->f.MFShutdown();
    c->started = 0;
    if (c->ole32) {
        HRESULT (WINAPI *dec)(void *) = (void *)GetProcAddress(c->ole32, "CoDecrementMTAUsage");
        if (c->mta_cookie && dec)
            dec(c->mta_cookie);
        c->mta_cookie = NULL;
        FreeLibrary(c->ole32);
        c->ole32 = NULL;
    }
    if (c->library)
        dlclose(c->library);
    c->library = NULL;
    return 0;
}

// Perfis que o Windows não decodifica: melhor recusar já do que entregar imagem errada.
static int check_profile(AVCodecContext *avctx)
{
    int profile = avctx->profile;
    const uint8_t *e = avctx->extradata;

    if (avctx->codec_id == AV_CODEC_ID_H264) {
        if (e && avctx->extradata_size >= 7 && e[0] == 1)
            profile = e[1];
        if (profile > 0 && ((profile & 0xFF) == 110 || (profile & 0xFF) == 122 || (profile & 0xFF) == 244 || (profile & 0xFF) == 44)) {
            av_log(avctx, AV_LOG_ERROR, "o decodificador H.264 do Windows só aceita 8 bits em 4:2:0 (perfil %d)\n", profile & 0xFF);
            return AVERROR_PATCHWELCOME;
        }
    } else if (avctx->codec_id == AV_CODEC_ID_HEVC) {
        if (e && avctx->extradata_size >= 23 && e[0] == 1)
            profile = e[1] & 0x1F;
        if (profile > 3) {
            av_log(avctx, AV_LOG_ERROR, "o decodificador H.265 do Windows só aceita 8 ou 10 bits em 4:2:0 (perfil %d)\n", profile);
            return AVERROR_PATCHWELCOME;
        }
    }
    return 0;
}

static int load_mf(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;
    HRESULT (WINAPI *inc)(void **);
    HRESULT hr;

    // Carregada na hora: as edições N do Windows não têm o Media Foundation.
    c->library = dlopen("mfplat.dll", 0);
    if (!c->library) {
        av_log(avctx, AV_LOG_ERROR, "este Windows não tem o Media Foundation (mfplat.dll)\n");
        return AVERROR_DECODER_NOT_FOUND;
    }
#define LOAD(name)                                                      \
    if (!(c->f.name = (void *)dlsym(c->library, #name))) {              \
        av_log(avctx, AV_LOG_ERROR, "mfplat.dll sem " #name "\n");      \
        return AVERROR_DECODER_NOT_FOUND;                               \
    }
    LOAD(MFStartup)
    LOAD(MFShutdown)
    LOAD(MFCreateAlignedMemoryBuffer)
    LOAD(MFCreateSample)
    LOAD(MFCreateMediaType)
    LOAD(MFTEnumEx)
#undef LOAD
    // O decodificador pode ser aberto numa thread e usado ou fechado em outra: em vez de iniciar o COM por thread, mantém
    // vivo o apartamento de várias threads do processo enquanto existir (Windows 8 ou mais novo).
    c->ole32 = LoadLibraryW(L"ole32.dll");
    inc = c->ole32 ? (void *)GetProcAddress(c->ole32, "CoIncrementMTAUsage") : NULL;
    if (!inc || FAILED(inc(&c->mta_cookie))) {
        av_log(avctx, AV_LOG_ERROR, "o COM do Windows não iniciou\n");
        return AVERROR_EXTERNAL;
    }
    hr = c->f.MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) {
        av_log(avctx, AV_LOG_ERROR, "o Media Foundation não iniciou (%s)\n", ff_hr_str(hr));
        return AVERROR_EXTERNAL;
    }
    c->started = 1;
    return 0;
}

static int create_mft(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;
    int video = avctx->codec_type == AVMEDIA_TYPE_VIDEO;
    MFT_REGISTER_TYPE_INFO in;
    IMFActivate **act = NULL;
    UINT32 n = 0;
    HRESULT hr;

    in.guidMajorType = video ? MFMediaType_Video : MFMediaType_Audio;
    in.guidSubtype   = *ff_codec_to_mf_subtype(avctx->codec_id);
    hr = c->f.MFTEnumEx(video ? MFT_CATEGORY_VIDEO_DECODER : MFT_CATEGORY_AUDIO_DECODER,
                        MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, &in, NULL, &act, &n);
    if (SUCCEEDED(hr)) {
        for (UINT32 i = 0; i < n; i++) {
            if (!c->mft)
                IMFActivate_ActivateObject(act[i], &IID_IMFTransform, (void **)&c->mft);
            IMFActivate_Release(act[i]);
        }
        CoTaskMemFree(act);
    }
    if (!c->mft) {
        av_log(avctx, AV_LOG_ERROR, "este Windows não tem decodificador de %s instalado\n", avcodec_get_name(avctx->codec_id));
        return AVERROR_DECODER_NOT_FOUND;
    }
    return 0;
}

static int set_input_type(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;
    IMFMediaType *t = NULL;
    IMFAttributes *a;
    HRESULT hr = c->f.MFCreateMediaType(&t);

    if (FAILED(hr))
        return AVERROR(ENOMEM);
    a = (IMFAttributes *)t;
    IMFAttributes_SetGUID(a, &MF_MT_SUBTYPE, ff_codec_to_mf_subtype(avctx->codec_id));
    if (avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        IMFAttributes_SetGUID(a, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        if (avctx->width > 0 && avctx->height > 0)
            ff_MFSetAttributeSize(a, &MF_MT_FRAME_SIZE, avctx->width, avctx->height);
        IMFAttributes_SetUINT32(a, &MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive);
    } else {
        // O HEAACWAVEINFO sem o WAVEFORMATEX: tipo do pacote, nível (0xFE = não informado) e, no AAC sem cabeçalho
        // próprio (MP4, MKV), a configuração do fluxo.
        uint8_t info[12 + 64] = { 0 };
        int raw = avctx->extradata_size >= 2, size = 12;
        info[0] = raw ? 0 : 1;          // 0 = AAC puro, 1 = ADTS (TS, .aac)
        info[2] = 0xFE;
        if (raw) {
            int n = FFMIN(avctx->extradata_size, 64);
            memcpy(info + 12, avctx->extradata, n);
            size += n;
        }
        IMFAttributes_SetGUID(a, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        IMFAttributes_SetUINT32(a, &MF_MT_AUDIO_NUM_CHANNELS, avctx->ch_layout.nb_channels > 0 ? avctx->ch_layout.nb_channels : 2);
        IMFAttributes_SetUINT32(a, &MF_MT_AUDIO_SAMPLES_PER_SECOND, avctx->sample_rate > 0 ? avctx->sample_rate : 48000);
        IMFAttributes_SetUINT32(a, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        IMFAttributes_SetUINT32(a, &MF_MT_AAC_PAYLOAD_TYPE, info[0]);
        IMFAttributes_SetUINT32(a, &MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0xFE);
        IMFAttributes_SetBlob(a, &MF_MT_USER_DATA, info, size);
    }
    hr = IMFTransform_SetInputType(c->mft, c->in_id, t, 0);
    IMFMediaType_Release(t);
    if (FAILED(hr)) {
        av_log(avctx, AV_LOG_ERROR, "o decodificador de %s do Windows recusou este fluxo (%s)\n",
               avcodec_get_name(avctx->codec_id), ff_hr_str(hr));
        return AVERROR_PATCHWELCOME;
    }
    return 0;
}

static void read_colors(AVCodecContext *avctx, IMFAttributes *a)
{
    // Índices: MFVideoPrimaries, MFVideoTransferMatrix e MFVideoTransferFunction do Windows. 2 = não informado no FFmpeg.
    static const uint8_t prim[] = { 2, 2, AVCOL_PRI_BT709, AVCOL_PRI_BT470M, AVCOL_PRI_BT470BG, AVCOL_PRI_SMPTE170M,
        AVCOL_PRI_SMPTE240M, AVCOL_PRI_BT470BG, AVCOL_PRI_SMPTE170M, AVCOL_PRI_BT2020, AVCOL_PRI_SMPTE428, AVCOL_PRI_SMPTE431 };
    static const uint8_t matrix[] = { 2, AVCOL_SPC_BT709, AVCOL_SPC_SMPTE170M, AVCOL_SPC_SMPTE240M,
        AVCOL_SPC_BT2020_NCL, AVCOL_SPC_BT2020_NCL };
    static const uint8_t trc[] = { 2, AVCOL_TRC_LINEAR, 2, 2, AVCOL_TRC_GAMMA22, AVCOL_TRC_BT709, AVCOL_TRC_SMPTE240M,
        AVCOL_TRC_IEC61966_2_1, AVCOL_TRC_GAMMA28, AVCOL_TRC_LOG, AVCOL_TRC_LOG_SQRT, 2, AVCOL_TRC_BT2020_10, AVCOL_TRC_BT2020_10,
        2, AVCOL_TRC_SMPTE2084, AVCOL_TRC_ARIB_STD_B67, 2 };
    UINT32 v;

    // O que o contêiner já disse vale; do Windows, só o que falta.
    if (avctx->color_primaries == AVCOL_PRI_UNSPECIFIED &&
        SUCCEEDED(IMFAttributes_GetUINT32(a, &MF_MT_VIDEO_PRIMARIES, &v)) && v < FF_ARRAY_ELEMS(prim))
        avctx->color_primaries = prim[v];
    if (avctx->colorspace == AVCOL_SPC_UNSPECIFIED &&
        SUCCEEDED(IMFAttributes_GetUINT32(a, &MF_MT_YUV_MATRIX, &v)) && v < FF_ARRAY_ELEMS(matrix))
        avctx->colorspace = matrix[v];
    if (avctx->color_trc == AVCOL_TRC_UNSPECIFIED &&
        SUCCEEDED(IMFAttributes_GetUINT32(a, &MF_MT_TRANSFER_FUNCTION, &v)) && v < FF_ARRAY_ELEMS(trc))
        avctx->color_trc = trc[v];
    if (avctx->color_range == AVCOL_RANGE_UNSPECIFIED &&
        SUCCEEDED(IMFAttributes_GetUINT32(a, &MF_MT_VIDEO_NOMINAL_RANGE, &v)))
        avctx->color_range = v == 1 ? AVCOL_RANGE_JPEG : v == 2 ? AVCOL_RANGE_MPEG : AVCOL_RANGE_UNSPECIFIED;
}

// Escolhe o formato de saída (NV12 em 8 bits, P010 em 10; float no som) e guarda a geometria dele.
static int set_output_type(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;
    int video = avctx->codec_type == AVMEDIA_TYPE_VIDEO;
    IMFMediaType *best = NULL;
    int best_score = -1, ret = 0;
    IMFAttributes *a;
    HRESULT hr;

    c->out_ready = 0;
    for (int i = 0; ; i++) {
        IMFMediaType *t = NULL;
        int score = -1;
        hr = IMFTransform_GetOutputAvailableType(c->mft, c->out_id, i, &t);
        if (FAILED(hr))
            break;
        if (video) {
            enum AVPixelFormat f = ff_media_type_to_pix_fmt((IMFAttributes *)t);
            // O MFT põe primeiro o formato que casa com o fluxo (P010 em 10 bits).
            if (f == AV_PIX_FMT_NV12 || f == AV_PIX_FMT_P010)
                score = 1000 - FFMIN(i, 999);
        } else {
            enum AVSampleFormat f = ff_media_type_to_sample_fmt((IMFAttributes *)t);
            UINT32 ch = 0;
            IMFAttributes_GetUINT32((IMFAttributes *)t, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
            if (f == AV_SAMPLE_FMT_FLT || f == AV_SAMPLE_FMT_S16)
                score = (ch == avctx->ch_layout.nb_channels ? 1000 : 0) + (f == AV_SAMPLE_FMT_FLT ? 500 : 0) + 100 - FFMIN(i, 99);
        }
        if (score > best_score) {
            if (best)
                IMFMediaType_Release(best);
            best = t;
            best_score = score;
        } else
            IMFMediaType_Release(t);
    }
    if (!best)
        return AVERROR(EAGAIN);         // só depois dos primeiros pacotes o MFT sabe a saída

    hr = IMFTransform_SetOutputType(c->mft, c->out_id, best, 0);
    if (FAILED(hr)) {
        av_log(avctx, AV_LOG_ERROR, "formato de saída recusado pelo Windows (%s)\n", ff_hr_str(hr));
        ret = AVERROR_EXTERNAL;
        goto end;
    }
    a = (IMFAttributes *)best;
    if (video) {
        UINT32 w = 0, h = 0, stride = 0;
        MFVideoArea area;
        c->pix_fmt = ff_media_type_to_pix_fmt(a);
        ff_MFGetAttributeSize(a, &MF_MT_FRAME_SIZE, &w, &h);
        if (!w || !h || w > 16384 || h > 16384) {
            ret = AVERROR_EXTERNAL;
            goto end;
        }
        c->coded_w = c->w = w;
        c->coded_h = c->h = h;
        c->crop_x = c->crop_y = 0;
        if (SUCCEEDED(IMFAttributes_GetBlob(a, &MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8 *)&area, sizeof(area), NULL)) &&
            area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
            area.OffsetX.value + area.Area.cx <= w && area.OffsetY.value + area.Area.cy <= h) {
            c->crop_x = area.OffsetX.value & ~1;
            c->crop_y = area.OffsetY.value & ~1;
            c->w = area.Area.cx;
            c->h = area.Area.cy;
        }
        c->stride = w * (c->pix_fmt == AV_PIX_FMT_P010 ? 2 : 1);
        if (SUCCEEDED(IMFAttributes_GetUINT32(a, &MF_MT_DEFAULT_STRIDE, &stride)) && (INT32)stride >= c->stride)
            c->stride = stride;
        read_colors(avctx, a);
    } else {
        UINT32 rate = 0, ch = 0, mask = 0;
        c->sample_fmt = ff_media_type_to_sample_fmt(a);
        IMFAttributes_GetUINT32(a, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        IMFAttributes_GetUINT32(a, &MF_MT_AUDIO_NUM_CHANNELS, &ch);
        if (!rate || rate > 768000 || !ch || ch > 64) {
            ret = AVERROR_EXTERNAL;
            goto end;
        }
        c->channels = ch;
        avctx->sample_rate = rate;
        avctx->sample_fmt = c->sample_fmt;
        av_channel_layout_uninit(&avctx->ch_layout);
        if (FAILED(IMFAttributes_GetUINT32(a, &MF_MT_AUDIO_CHANNEL_MASK, &mask)) || av_popcount(mask) != ch ||
            av_channel_layout_from_mask(&avctx->ch_layout, mask) < 0)
            av_channel_layout_default(&avctx->ch_layout, ch);
    }
    hr = IMFTransform_GetOutputStreamInfo(c->mft, c->out_id, &c->out_info);
    if (FAILED(hr))
        ret = AVERROR_EXTERNAL;
    else
        c->out_ready = 1;
end:
    IMFMediaType_Release(best);
    return ret;
}

static void start_stream(MFDecContext *c)
{
    IMFTransform_ProcessMessage(c->mft, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(c->mft, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
}

// Quantos quadros o fluxo reordena (quadros B), lido do SPS. O decodificador do Windows não informa, e sem isso o leitor de
// arquivos do FFmpeg calcula tempos de decodificação errados para quem copia os pacotes (transmissão do arquivo original).
static av_cold void read_reorder(AVCodecContext *avctx)
{
    // Depois do filtro (*_mp4toannexb), que põe os parâmetros do MP4 e do MKV na forma do fluxo.
    AVCodecParameters *par = avctx->internal->bsf ? avctx->internal->bsf->par_out : NULL;
    int h264 = avctx->codec_id == AV_CODEC_ID_H264;
    H2645Packet pkt = { 0 };
    HEVCParamSets vps = { 0 };
    SistemaPS info = { 0 };

    if (!par || !par->extradata_size)
        return;
    if (ff_h2645_packet_split(&pkt, par->extradata, par->extradata_size, avctx, 0, avctx->codec_id, 0) >= 0)
        for (int i = 0; i < pkt.nb_nals && !info.valid; i++) {
            H2645NAL *n = &pkt.nals[i];
            if (n->nuh_layer_id > 0)
                continue;
            if (!h264 && n->type == HEVC_NAL_VPS)
                ff_hevc_decode_nal_vps(&n->gb, avctx, &vps);
            else if (n->type == (h264 ? H264_NAL_SPS : HEVC_NAL_SPS))
                sistema_parse_sps(avctx, n, &vps, &info);
        }
    ff_h2645_packet_uninit(&pkt);
    ff_hevc_ps_uninit(&vps);
    if (info.valid)
        avctx->has_b_frames = FFMAX(avctx->has_b_frames, info.reorder);
}

static av_cold int mfdec_init(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;
    HRESULT hr;
    int ret;

    c->last_in = c->last_out = AV_NOPTS_VALUE;
    c->pkt = av_packet_alloc();
    if (!c->pkt)
        return AVERROR(ENOMEM);
    if ((ret = check_profile(avctx)) < 0 || (ret = load_mf(avctx)) < 0 || (ret = create_mft(avctx)) < 0)
        return ret;
    hr = IMFTransform_GetStreamIDs(c->mft, 1, &c->in_id, 1, &c->out_id);
    if (FAILED(hr))
        c->in_id = c->out_id = 0;
    if (avctx->codec_id == AV_CODEC_ID_AAC && avctx->extradata_size < 2) {
        avctx->sample_fmt = AV_SAMPLE_FMT_FLT;
        return 0;
    }
    if ((ret = set_input_type(avctx)) < 0)
        return ret;
    if (avctx->codec_type == AVMEDIA_TYPE_VIDEO) {
        // Antes do primeiro quadro; o formato de verdade vem na troca de formato que o MFT anuncia.
        const uint8_t *e = avctx->extradata;
        int main10 = avctx->codec_id == AV_CODEC_ID_HEVC &&
                     (avctx->profile == 2 || (e && avctx->extradata_size >= 23 && e[0] == 1 && (e[1] & 0x1F) == 2));
        avctx->pix_fmt = main10 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
        read_reorder(avctx);
    }
    ret = set_output_type(avctx);
    if (ret < 0 && ret != AVERROR(EAGAIN))
        return ret;
    start_stream(c);
    c->configured = 1;
    return 0;
}

// AAC com cabeçalho ADTS (TS, .aac): taxa e canais estão nos primeiros bytes de cada pacote.
static int configure_adts(AVCodecContext *avctx)
{
    static const int rates[] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
    MFDecContext *c = avctx->priv_data;
    const uint8_t *d = c->pkt->data;
    int rate, ch, ret;

    if (c->pkt->size < 7 || d[0] != 0xFF || (d[1] & 0xF6) != 0xF0)
        return AVERROR_INVALIDDATA;
    rate = (d[2] >> 2) & 15;
    ch = (d[2] & 1) << 2 | d[3] >> 6;
    if (rate >= FF_ARRAY_ELEMS(rates))
        return AVERROR_INVALIDDATA;
    avctx->sample_rate = rates[rate];
    av_channel_layout_uninit(&avctx->ch_layout);
    av_channel_layout_default(&avctx->ch_layout, ch == 7 ? 8 : ch ? ch : 2);
    if ((ret = set_input_type(avctx)) < 0)
        return ret;
    ret = set_output_type(avctx);
    if (ret < 0 && ret != AVERROR(EAGAIN))
        return ret;
    start_stream(c);
    c->configured = 1;
    return 0;
}

static AVRational stream_tb(AVCodecContext *avctx)
{
    return avctx->pkt_timebase.num ? avctx->pkt_timebase : (AVRational){ 1, AV_TIME_BASE };
}

static void push_dts(MFDecContext *c, int64_t v)
{
    int i;
    if (c->nb_pending == MAX_PENDING)
        memmove(c->pending, c->pending + 1, --c->nb_pending * sizeof(*c->pending));
    for (i = c->nb_pending; i > 0 && c->pending[i - 1] > v; i--)
        c->pending[i] = c->pending[i - 1];
    c->pending[i] = v;
    c->nb_pending++;
}

// Entrega c->pkt ao MFT. EAGAIN = ele quer que se tire um quadro antes.
static int send_packet(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;
    IMFSample *s;
    HRESULT hr;
    int ret;

    if (!c->configured && (ret = configure_adts(avctx)) < 0) {
        av_packet_unref(c->pkt);
        c->have_pkt = 0;
        return ret;
    }
    s = ff_create_memory_sample(&c->f, c->pkt->data, c->pkt->size, 1);
    if (!s)
        return AVERROR(ENOMEM);
    if (c->pkt->pts != AV_NOPTS_VALUE)
        IMFSample_SetSampleTime(s, av_rescale_q(c->pkt->pts, stream_tb(avctx), mf_tb));
    if (c->pkt->duration > 0)
        IMFSample_SetSampleDuration(s, av_rescale_q(c->pkt->duration, stream_tb(avctx), mf_tb));
    if (c->pkt->flags & AV_PKT_FLAG_KEY)
        IMFSample_SetUINT32(s, &MFSampleExtension_CleanPoint, TRUE);
    hr = IMFTransform_ProcessInput(c->mft, c->in_id, s, 0);
    IMFSample_Release(s);
    if (hr == MF_E_NOTACCEPTING)
        return AVERROR(EAGAIN);
    if (SUCCEEDED(hr) && c->pkt->pts != AV_NOPTS_VALUE)
        c->last_in = c->pkt->pts;
    if (SUCCEEDED(hr) && c->pkt->pts == AV_NOPTS_VALUE && c->pkt->dts != AV_NOPTS_VALUE)
        push_dts(c, c->pkt->dts);
    av_packet_unref(c->pkt);
    c->have_pkt = 0;
    if (FAILED(hr)) {
        av_log(avctx, AV_LOG_WARNING, "pacote recusado pelo Windows (%s)\n", ff_hr_str(hr));
        return AVERROR_INVALIDDATA;
    }
    return 0;
}

static int copy_video(AVCodecContext *avctx, AVFrame *frame, uint8_t *data, DWORD len)
{
    MFDecContext *c = avctx->priv_data;
    int bps = c->pix_fmt == AV_PIX_FMT_P010 ? 2 : 1, ret;
    int64_t need = (int64_t)c->stride * c->coded_h * 3 / 2;
    uint8_t *src[4] = { 0 };
    int linesize[4] = { c->stride, c->stride };

    if (len < need) {
        av_log(avctx, AV_LOG_ERROR, "quadro do Windows menor que o anunciado (%lu de %"PRId64" bytes)\n", (unsigned long)len, need);
        return AVERROR_EXTERNAL;
    }
    if (avctx->width != c->w || avctx->height != c->h || avctx->pix_fmt != c->pix_fmt) {
        if ((ret = ff_set_dimensions(avctx, c->w, c->h)) < 0)
            return ret;
        avctx->pix_fmt = c->pix_fmt;
    }
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    src[0] = data + (int64_t)c->crop_y * c->stride + c->crop_x * bps;
    src[1] = data + (int64_t)c->stride * c->coded_h + (int64_t)(c->crop_y / 2) * c->stride + c->crop_x * bps;
    av_image_copy2(frame->data, frame->linesize, src, linesize, c->pix_fmt, c->w, c->h);
    return 0;
}

static int copy_audio(AVCodecContext *avctx, AVFrame *frame, const uint8_t *data, DWORD len)
{
    MFDecContext *c = avctx->priv_data;
    int block = av_get_bytes_per_sample(c->sample_fmt) * c->channels, ret;

    frame->nb_samples = len / block;
    if (!frame->nb_samples)
        return AVERROR(EAGAIN);
    if ((ret = ff_get_buffer(avctx, frame, 0)) < 0)
        return ret;
    memcpy(frame->data[0], data, (size_t)frame->nb_samples * block);
    return 0;
}

// Um quadro (ou bloco de som) do MFT. EAGAIN = falta entrada.
static int receive_output(AVCodecContext *avctx, AVFrame *frame)
{
    MFDecContext *c = avctx->priv_data;

    if (!c->configured)
        return AVERROR(EAGAIN);
    for (int tries = 0; tries < 16; tries++) {
        MFT_OUTPUT_DATA_BUFFER out = { 0 };
        IMFMediaBuffer *buf = NULL;
        IMFSample *s;
        BYTE *data = NULL;
        DWORD status = 0, len = 0;
        LONGLONG t;
        HRESULT hr;
        int ret;

        if (!c->out_ready && (ret = set_output_type(avctx)) < 0)
            return ret;
        out.dwStreamID = c->out_id;
        if (!(c->out_info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            out.pSample = ff_create_memory_sample(&c->f, NULL, c->out_info.cbSize, FFMAX(c->out_info.cbAlignment, 16));
            if (!out.pSample)
                return AVERROR(ENOMEM);
        }
        hr = IMFTransform_ProcessOutput(c->mft, 0, 1, &out, &status);
        if (out.pEvents)
            IMFCollection_Release(out.pEvents);
        s = out.pSample;
        if (FAILED(hr) || !s) {
            if (s)
                IMFSample_Release(s);
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE || hr == MF_E_TRANSFORM_TYPE_NOT_SET) {
                c->out_ready = 0;
                continue;
            }
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
                return AVERROR(EAGAIN);
            if (SUCCEEDED(hr))
                continue;
            av_log(avctx, AV_LOG_ERROR, "o decodificador do Windows falhou (%s)\n", ff_hr_str(hr));
            return AVERROR_EXTERNAL;
        }
        hr = IMFSample_ConvertToContiguousBuffer(s, &buf);
        if (SUCCEEDED(hr))
            hr = IMFMediaBuffer_Lock(buf, &data, NULL, &len);
        if (FAILED(hr)) {
            if (buf)
                IMFMediaBuffer_Release(buf);
            IMFSample_Release(s);
            return AVERROR_EXTERNAL;
        }
        ret = avctx->codec_type == AVMEDIA_TYPE_VIDEO ? copy_video(avctx, frame, data, len) : copy_audio(avctx, frame, data, len);
        IMFMediaBuffer_Unlock(buf);
        IMFMediaBuffer_Release(buf);
        if (ret >= 0) {
            UINT32 v = 0;
            frame->pts = frame->pkt_dts = AV_NOPTS_VALUE;
            if (c->nb_pending) {
                frame->pts = c->pending[0];
                memmove(c->pending, c->pending + 1, --c->nb_pending * sizeof(*c->pending));
            } else if (SUCCEEDED(IMFSample_GetSampleTime(s, &t)))
                frame->pts = av_rescale_q(t, mf_tb, stream_tb(avctx));
            // O tempo do último bloco de som é estimado pelo Windows (anterior + duração). Quem abre o decodificador sem dizer
            // a base de tempo (pkt_timebase) recebia a duração em outra unidade: 21 s à frente. Vale o tempo do pacote.
            if (avctx->codec_type == AVMEDIA_TYPE_AUDIO && frame->pts != AV_NOPTS_VALUE) {
                if (c->last_in != AV_NOPTS_VALUE && c->last_out != AV_NOPTS_VALUE && frame->pts > c->last_in && c->last_in > c->last_out)
                    frame->pts = c->last_in;
                c->last_out = frame->pts;
            }
            if (avctx->codec_type == AVMEDIA_TYPE_VIDEO && SUCCEEDED(IMFSample_GetUINT32(s, &MFSampleExtension_Interlaced, &v)) && v) {
                frame->flags |= AV_FRAME_FLAG_INTERLACED;
                if (FAILED(IMFSample_GetUINT32(s, &MFSampleExtension_BottomFieldFirst, &v)) || !v)
                    frame->flags |= AV_FRAME_FLAG_TOP_FIELD_FIRST;
            }
        }
        IMFSample_Release(s);
        if (ret == AVERROR(EAGAIN))
            continue;                   // bloco vazio
        return ret;
    }
    return AVERROR(EAGAIN);
}

// skip_frame: quadro que nenhum outro usa como referência. O decodificador do Windows não tem esse modo, então o pacote nem
// é entregue a ele. O pacote já vem na forma do fluxo (código de início antes de cada parte).
static int skippable(const AVCodecContext *avctx, const AVPacket *pkt)
{
    if (avctx->skip_frame < AVDISCARD_NONREF || avctx->codec_type != AVMEDIA_TYPE_VIDEO)
        return 0;
    for (int i = 0; i + 3 < pkt->size; i++) {
        int b, type;
        if (pkt->data[i] || pkt->data[i + 1] || pkt->data[i + 2] != 1)
            continue;
        b = pkt->data[i + 3];
        if (avctx->codec_id == AV_CODEC_ID_H264) {
            type = b & 31;
            if (type >= 1 && type <= 5)
                return !(b >> 5 & 3);
        } else {
            type = b >> 1 & 63;
            if (type < 32)
                return type <= 14 && !(type & 1);
        }
        i += 3;
    }
    return 0;
}

static int mfdec_receive_frame(AVCodecContext *avctx, AVFrame *frame)
{
    MFDecContext *c = avctx->priv_data;
    int ret;

    for (;;) {
        ret = receive_output(avctx, frame);
        if (ret != AVERROR(EAGAIN))
            return ret;
        if (c->draining)
            return AVERROR_EOF;
        if (!c->have_pkt) {
            ret = ff_decode_get_packet(avctx, c->pkt);
            if (ret == AVERROR_EOF) {
                if (!c->configured)
                    return AVERROR_EOF;
                IMFTransform_ProcessMessage(c->mft, MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
                IMFTransform_ProcessMessage(c->mft, MFT_MESSAGE_COMMAND_DRAIN, 0);
                c->draining = 1;
                continue;
            }
            if (ret < 0)
                return ret;
            if (!c->pkt->size || skippable(avctx, c->pkt)) {
                av_packet_unref(c->pkt);
                continue;
            }
            c->have_pkt = 1;
        }
        ret = send_packet(avctx);
        if (ret == AVERROR(EAGAIN)) {
            // Cheio e sem quadro pronto ao mesmo tempo: não deveria acontecer; tenta tirar de novo e, se não sair, descarta.
            ret = receive_output(avctx, frame);
            if (ret != AVERROR(EAGAIN))
                return ret;
            av_log(avctx, AV_LOG_WARNING, "o decodificador do Windows recusou um pacote sem ter quadro pronto\n");
            av_packet_unref(c->pkt);
            c->have_pkt = 0;
        } else if (ret < 0)
            return ret;
    }
}

static av_cold void mfdec_flush(AVCodecContext *avctx)
{
    MFDecContext *c = avctx->priv_data;
    av_packet_unref(c->pkt);
    c->have_pkt = c->draining = c->nb_pending = 0;
    c->last_in = c->last_out = AV_NOPTS_VALUE;
    if (!c->configured)
        return;
    IMFTransform_ProcessMessage(c->mft, MFT_MESSAGE_COMMAND_FLUSH, 0);
    start_stream(c);
}

#define MF_DECODER(TYPE, NAME, ID, BSFS, CAPS)                                        \
    const FFCodec ff_ ## NAME ## _mf_decoder = {                                \
        .p.name         = #NAME "_mf",                                          \
        CODEC_LONG_NAME(#ID " via MediaFoundation"),                            \
        .p.type         = AVMEDIA_TYPE_ ## TYPE,                                \
        .p.id           = AV_CODEC_ID_ ## ID,                                   \
        .priv_data_size = sizeof(MFDecContext),                                 \
        .init           = mfdec_init,                                           \
        .close          = mfdec_close,                                          \
        .flush          = mfdec_flush,                                          \
        FF_CODEC_RECEIVE_FRAME_CB(mfdec_receive_frame),                         \
        .bsfs           = BSFS,                                                 \
        .p.capabilities = AV_CODEC_CAP_DELAY | AV_CODEC_CAP_DR1 | CAPS,         \
        .caps_internal  = FF_CODEC_CAP_INIT_CLEANUP | FF_CODEC_CAP_NOT_INIT_THREADSAFE, \
        .p.wrapper_name = "mediafoundation",                                    \
    }

#if CONFIG_H264_MF_DECODER
MF_DECODER(VIDEO, h264, H264, "h264_mp4toannexb", 0);
#endif
#if CONFIG_HEVC_MF_DECODER
MF_DECODER(VIDEO, hevc, HEVC, "hevc_mp4toannexb", 0);
#endif
#if CONFIG_AAC_MF_DECODER
// CHANNEL_CONF: abre sem a taxa e faz o leitor do arquivo decodificar um bloco, de onde vêm a taxa e os canais de verdade.
MF_DECODER(AUDIO, aac, AAC, NULL, AV_CODEC_CAP_CHANNEL_CONF);
#endif
