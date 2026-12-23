/*
 * Leitura dos parâmetros (SPS) de H.264 e H.265 para os decodificadores que só chamam o sistema operacional (mfdec.c,
 * vtdec.c e gstdec.c), na versão livre do Castelo de Cobertas. Só lê cabeçalhos: nada aqui decodifica imagem.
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

#ifndef AVCODEC_SISTEMA_PS_H
#define AVCODEC_SISTEMA_PS_H

#include "libavutil/mem.h"
#include "avcodec.h"
#include "golomb.h"
#include "h2645_parse.h"
#include "h264_ps.h"
#include "hevc/hevc.h"
#include "hevc/ps.h"
#include "h264.h"

typedef struct SistemaPS {
    int valid;
    int id;                 // número do SPS
    int profile;
    int chroma;             // 1 = 4:2:0, 2 = 4:2:2, 3 = 4:4:4
    int depth;
    int reorder;            // quantos quadros podem chegar antes do que vem primeiro na exibição
    H2645VUI vui;
} SistemaPS;

// Lê o SPS de [nal] (já separado por ff_h2645_packet_split, com o cabeçalho consumido). [vps] acumula os VPS do H.265.
static inline int sistema_parse_sps(AVCodecContext *avctx, const H2645NAL *nal, HEVCParamSets *vps, SistemaPS *out)
{
    GetBitContext gb = nal->gb;
    SistemaPS r = { 0 };

    if (avctx->codec_id == AV_CODEC_ID_H264) {
        H264ParamSets *ps = av_mallocz(sizeof(*ps));
        if (!ps)
            return AVERROR(ENOMEM);
        if (ff_h264_decode_seq_parameter_set(&gb, avctx, ps, 1) >= 0) {
            for (int i = 0; i < MAX_SPS_COUNT; i++) {
                const SPS *s = ps->sps_list[i];
                if (!s)
                    continue;
                r.valid   = 1;
                r.id      = i;
                r.profile = s->profile_idc;
                r.chroma  = s->chroma_format_idc;
                r.depth   = s->bit_depth_luma;
                r.reorder = s->num_reorder_frames;
                r.vui     = s->vui;
            }
        }
        ff_h264_ps_uninit(ps);
        av_free(ps);
    } else {
        HEVCSPS *s = av_mallocz(sizeof(*s));
        unsigned id = 0;
        if (!s)
            return AVERROR(ENOMEM);
        if (ff_hevc_parse_sps(s, &gb, &id, nal->nuh_layer_id, 0, vps->vps_list, avctx) >= 0) {
            r.valid   = 1;
            r.id      = id;
            r.profile = s->ptl.general_ptl.profile_idc;
            r.chroma  = s->chroma_format_idc;
            r.depth   = s->bit_depth;
            r.reorder = s->temporal_layer[FFMAX(s->max_sub_layers, 1) - 1].num_reorder_pics;
            r.vui     = s->vui.common;
        }
        av_free(s);
    }
    if (!r.valid)
        return AVERROR_INVALIDDATA;
    *out = r;
    return 0;
}

// O que o contêiner já disse sobre as cores vale; do fluxo, só o que falta.
static inline void sistema_set_colors(AVCodecContext *avctx, const SistemaPS *p)
{
    if (!p->valid || !p->vui.video_signal_type_present_flag)
        return;
    if (avctx->color_range == AVCOL_RANGE_UNSPECIFIED)
        avctx->color_range = p->vui.video_full_range_flag ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    if (!p->vui.colour_description_present_flag)
        return;
    if (avctx->color_primaries == AVCOL_PRI_UNSPECIFIED)
        avctx->color_primaries = p->vui.colour_primaries;
    if (avctx->color_trc == AVCOL_TRC_UNSPECIFIED)
        avctx->color_trc = p->vui.transfer_characteristics;
    if (avctx->colorspace == AVCOL_SPC_UNSPECIFIED)
        avctx->colorspace = p->vui.matrix_coeffs;
}

#endif /* AVCODEC_SISTEMA_PS_H */
