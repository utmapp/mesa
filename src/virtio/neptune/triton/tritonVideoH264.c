/* Copyright 2026 the Triton video contributors
 * SPDX-License-Identifier: MIT
 *
 * Rebuilds an Annex-B H.264 access unit from the DXVA buffers a decoder
 * front end (e.g. the Microsoft H.264 decoder MFT) submits to the
 * ID3D11VideoDecoder: picture parameters, optional inverse quantization
 * matrix and the bitstream buffer with the picture's slice NAL units.
 *
 * DXVA strips SPS and PPS; DXVA_PicParams_H264 carries every field of them a
 * slice-level decoder needs ("remainder for parsing").  We write an SPS and a
 * PPS from those fields and put them in front of the slices, so a plain
 * software decoder can decode the picture.
 *
 * Limits (logged, picture still emitted): pic_order_cnt_type 1 (its offsets
 * are not in the picture parameters), slice groups (FMO, Baseline only),
 * frame cropping (the decoded picture keeps its macroblock-aligned size, as
 * DXVA surfaces do).
 */
#include <windows.h>
#include <dxva.h>
#include <string.h>
#include "tritonVideoH264.h"

UINT g_trvReorderFrames = 0;

/* ---------- bit writer with emulation prevention at flush ---------- */

typedef struct {
    BYTE  raw[1024];
    UINT  bits;
} BW;

static void bw_put(BW *b, UINT v, UINT n)
{
    while (n--) {
        UINT bit = (v >> n) & 1;
        if ((b->bits >> 3) >= sizeof(b->raw))
            return;
        if (bit)
            b->raw[b->bits >> 3] |= (BYTE)(0x80 >> (b->bits & 7));
        b->bits++;
    }
}

static void bw_ue(BW *b, UINT v)
{
    UINT x = v + 1, len = 0;
    for (UINT t = x; t > 1; t >>= 1)
        len++;
    bw_put(b, 0, len);
    bw_put(b, x, len + 1);
}

static void bw_se(BW *b, INT v)
{
    bw_ue(b, v <= 0 ? (UINT)(-2 * v) : (UINT)(2 * v - 1));
}

static void bw_trailing(BW *b)
{
    bw_put(b, 1, 1);
    while (b->bits & 7)
        bw_put(b, 0, 1);
}

/* Writes start code + NAL header byte + RBSP with emulation prevention. */
static size_t bw_emit_nal(const BW *b, BYTE nal_header, BYTE *out, size_t cap)
{
    size_t n = 0;
    UINT bytes = b->bits >> 3, zeros = 0;
    if (cap < 5)
        return 0;
    out[n++] = 0; out[n++] = 0; out[n++] = 0; out[n++] = 1;
    out[n++] = nal_header;
    for (UINT i = 0; i < bytes; i++) {
        BYTE c = b->raw[i];
        if (zeros >= 2 && c <= 3) {
            if (n >= cap) return 0;
            out[n++] = 3;
            zeros = 0;
        }
        if (n >= cap) return 0;
        out[n++] = c;
        zeros = c ? 0 : zeros + 1;
    }
    return n;
}

/* ---------- small slice-header reader (first three ue(v)) ---------- */

typedef struct { const BYTE *p; UINT len, bit; } BR;

static UINT br_bit(BR *r)
{
    if ((r->bit >> 3) >= r->len) return 0;
    UINT v = (r->p[r->bit >> 3] >> (7 - (r->bit & 7))) & 1;
    r->bit++;
    return v;
}

static UINT br_ue(BR *r)
{
    UINT z = 0;
    while (!br_bit(r) && z < 31) z++;
    UINT v = 0;
    for (UINT i = 0; i < z; i++) v = (v << 1) | br_bit(r);
    return (1u << z) - 1 + v;
}

/* pic_parameter_set_id of a slice NAL (pointer after the start code). */
static UINT slice_pps_id(const BYTE *nal, UINT len)
{
    /* Undo emulation prevention for the first bytes only. */
    BYTE tmp[16]; UINT n = 0, zeros = 0;
    for (UINT i = 1; i < len && n < sizeof(tmp); i++) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        tmp[n++] = nal[i];
        zeros = nal[i] ? 0 : zeros + 1;
    }
    BR r = { tmp, n, 0 };
    br_ue(&r);          /* first_mb_in_slice */
    br_ue(&r);          /* slice_type */
    return br_ue(&r);   /* pic_parameter_set_id */
}

/* ---------- SPS / PPS from DXVA_PicParams_H264 ---------- */

static BOOL qm_flat(const DXVA_Qmatrix_H264 *qm, BOOL with8x8)
{
    if (!qm) return TRUE;
    for (int i = 0; i < 6; i++)
        for (int j = 0; j < 16; j++)
            if (qm->bScalingLists4x4[i][j] != 16) return FALSE;
    if (with8x8)
        for (int i = 0; i < 2; i++)
            for (int j = 0; j < 64; j++)
                if (qm->bScalingLists8x8[i][j] != 16) return FALSE;
    return TRUE;
}

/* DXVA lists are in zig-zag (bitstream) order, so delta coding is direct. */
static void write_scaling_list(BW *b, const UCHAR *list, int size)
{
    int last = 8;
    bw_put(b, 1, 1);  /* scaling_list_present_flag */
    for (int j = 0; j < size; j++) {
        int delta = (int)list[j] - last;
        while (delta > 127) delta -= 256;
        while (delta < -128) delta += 256;
        bw_se(b, delta);
        last = list[j];
    }
}

static size_t write_sps(const DXVA_PicParams_H264 *pp, BYTE *out, size_t cap,
                        UINT *pWarn)
{
    BW b; memset(&b, 0, sizeof(b));
    /* High profile carries every 8-bit 4:2:0 tool; the decoder only needs
     * profile_idc to know which SPS fields follow. */
    UINT profile_idc = 100;
    if (pp->bit_depth_luma_minus8 || pp->bit_depth_chroma_minus8) profile_idc = 110;
    if (pp->chroma_format_idc == 2) profile_idc = 122;
    if (pp->chroma_format_idc == 3) profile_idc = 244;
    bw_put(&b, profile_idc, 8);
    bw_put(&b, 0, 8);                 /* constraint flags + reserved */
    bw_put(&b, 51, 8);                /* level_idc 5.1 */
    bw_ue(&b, 0);                     /* seq_parameter_set_id */
    /* high profiles */
    bw_ue(&b, pp->chroma_format_idc);
    if (pp->chroma_format_idc == 3)
        bw_put(&b, pp->residual_colour_transform_flag, 1);
    bw_ue(&b, pp->bit_depth_luma_minus8);
    bw_ue(&b, pp->bit_depth_chroma_minus8);
    bw_put(&b, 0, 1);                 /* qpprime_y_zero_transform_bypass_flag */
    bw_put(&b, 0, 1);                 /* seq_scaling_matrix_present_flag (PPS has it) */
    bw_ue(&b, pp->log2_max_frame_num_minus4);
    bw_ue(&b, pp->pic_order_cnt_type);
    if (pp->pic_order_cnt_type == 0) {
        bw_ue(&b, pp->log2_max_pic_order_cnt_lsb_minus4);
    } else if (pp->pic_order_cnt_type == 1) {
        /* Offsets are not carried by DXVA; write the neutral form. */
        bw_put(&b, pp->delta_pic_order_always_zero_flag, 1);
        bw_se(&b, 0);                 /* offset_for_non_ref_pic */
        bw_se(&b, 0);                 /* offset_for_top_to_bottom_field */
        bw_ue(&b, 0);                 /* num_ref_frames_in_pic_order_cnt_cycle */
        if (pWarn) *pWarn |= TRV_WARN_POC_TYPE1;
    }
    bw_ue(&b, pp->num_ref_frames);
    bw_put(&b, 0, 1);                 /* gaps_in_frame_num_value_allowed_flag */
    bw_ue(&b, pp->wFrameWidthInMbsMinus1);
    /* pic_height_in_map_units_minus1: frames for frame_mbs_only, else pairs */
    UINT h_mbs = pp->wFrameHeightInMbsMinus1 + 1;
    UINT map_units = pp->frame_mbs_only_flag ? h_mbs : (h_mbs + 1) / 2;
    bw_ue(&b, map_units - 1);
    bw_put(&b, pp->frame_mbs_only_flag, 1);
    if (!pp->frame_mbs_only_flag)
        bw_put(&b, pp->MbaffFrameFlag || pp->field_pic_flag, 1); /* mb_adaptive_frame_field_flag */
    bw_put(&b, pp->direct_8x8_inference_flag, 1);
    bw_put(&b, 0, 1);                 /* frame_cropping_flag */
    /* VUI with only bitstream_restriction: max_num_reorder_frames 0 makes
     * the software decoder hand out every picture right after its own
     * access unit (decode order), which is what DXVA promises at EndFrame.
     * Reference handling is unaffected (max_dec_frame_buffering keeps the
     * DPB). Without it the decoder guesses the reorder depth and may drop
     * a picture when the guess is too small. */
    bw_put(&b, 1, 1);                 /* vui_parameters_present_flag */
    bw_put(&b, 0, 1);                 /* aspect_ratio_info_present_flag */
    bw_put(&b, 0, 1);                 /* overscan_info_present_flag */
    bw_put(&b, 0, 1);                 /* video_signal_type_present_flag */
    bw_put(&b, 0, 1);                 /* chroma_loc_info_present_flag */
    bw_put(&b, 0, 1);                 /* timing_info_present_flag */
    bw_put(&b, 0, 1);                 /* nal_hrd_parameters_present_flag */
    bw_put(&b, 0, 1);                 /* vcl_hrd_parameters_present_flag */
    bw_put(&b, 0, 1);                 /* pic_struct_present_flag */
    bw_put(&b, 1, 1);                 /* bitstream_restriction_flag */
    bw_put(&b, 1, 1);                 /* motion_vectors_over_pic_boundaries_flag */
    bw_ue(&b, 0);                     /* max_bytes_per_pic_denom */
    bw_ue(&b, 0);                     /* max_bits_per_mb_denom */
    bw_ue(&b, 16);                    /* log2_max_mv_length_horizontal */
    bw_ue(&b, 16);                    /* log2_max_mv_length_vertical */
    bw_ue(&b, g_trvReorderFrames);    /* max_num_reorder_frames */
    bw_ue(&b, pp->num_ref_frames > g_trvReorderFrames ? pp->num_ref_frames
                                                       : g_trvReorderFrames);
                                      /* max_dec_frame_buffering */
    bw_trailing(&b);
    return bw_emit_nal(&b, 0x67, out, cap);
}

static size_t write_pps(const DXVA_PicParams_H264 *pp, const DXVA_Qmatrix_H264 *qm,
                        UINT pps_id, BYTE *out, size_t cap, UINT *pWarn)
{
    BW b; memset(&b, 0, sizeof(b));
    bw_ue(&b, pps_id);
    bw_ue(&b, 0);                     /* seq_parameter_set_id */
    bw_put(&b, pp->entropy_coding_mode_flag, 1);
    bw_put(&b, pp->pic_order_present_flag, 1);
    bw_ue(&b, 0);                     /* num_slice_groups_minus1 */
    if (pp->num_slice_groups_minus1 && pWarn) *pWarn |= TRV_WARN_FMO;
    bw_ue(&b, pp->num_ref_idx_l0_active_minus1);
    bw_ue(&b, pp->num_ref_idx_l1_active_minus1);
    bw_put(&b, pp->weighted_pred_flag, 1);
    bw_put(&b, pp->weighted_bipred_idc, 2);
    bw_se(&b, pp->pic_init_qp_minus26);
    bw_se(&b, pp->pic_init_qs_minus26);
    bw_se(&b, pp->chroma_qp_index_offset);
    bw_put(&b, pp->deblocking_filter_control_present_flag, 1);
    bw_put(&b, pp->constrained_intra_pred_flag, 1);
    bw_put(&b, pp->redundant_pic_cnt_present_flag, 1);
    const BOOL flat = qm_flat(qm, pp->transform_8x8_mode_flag);
    const BOOL more = pp->transform_8x8_mode_flag || !flat ||
                      pp->second_chroma_qp_index_offset != pp->chroma_qp_index_offset;
    if (more) {
        bw_put(&b, pp->transform_8x8_mode_flag, 1);
        bw_put(&b, !flat, 1);         /* pic_scaling_matrix_present_flag */
        if (!flat) {
            for (int i = 0; i < 6; i++)
                write_scaling_list(&b, qm->bScalingLists4x4[i], 16);
            if (pp->transform_8x8_mode_flag)
                for (int i = 0; i < 2; i++)
                    write_scaling_list(&b, qm->bScalingLists8x8[i], 64);
        }
        bw_se(&b, pp->second_chroma_qp_index_offset);
    }
    bw_trailing(&b);
    return bw_emit_nal(&b, 0x68, out, cap);
}

/* ---------- access unit ---------- */

size_t
trvH264BuildAccessUnit(TRV_H264_STATE *st,
                       const DXVA_PicParams_H264 *pp,
                       const DXVA_Qmatrix_H264 *qm,
                       const BYTE *bs, UINT bsLen,
                       const DXVA_Slice_H264_Short *slices, UINT nSlices,
                       BYTE *out, size_t cap)
{
    size_t n = 0;
    BYTE ps[2048];
    UINT warn = 0;

    /* PPS id from the first slice: the slices name it, so ours must match. */
    UINT pps_id = 0;
    if (nSlices && slices[0].SliceBytesInBuffer > 4 &&
        slices[0].BSNALunitDataLocation + slices[0].SliceBytesInBuffer <= bsLen) {
        const BYTE *s = bs + slices[0].BSNALunitDataLocation;
        UINT len = slices[0].SliceBytesInBuffer;
        UINT k = 0;
        while (k + 3 <= len && !(s[k] == 0 && s[k + 1] == 0 && s[k + 2] == 1)) k++;
        if (k + 3 < len)
            pps_id = slice_pps_id(s + k + 3, len - k - 3);
    }

    /* SPS + PPS in front of every access unit: tiny, and it keeps the
     * decoder in step after seeks and resolution changes without tracking
     * which parameter set changed. */
    size_t m = write_sps(pp, ps, sizeof(ps), &warn);
    if (!m || n + m > cap) return 0;
    memcpy(out + n, ps, m); n += m;
    m = write_pps(pp, qm, pps_id, ps, sizeof(ps), &warn);
    if (!m || n + m > cap) return 0;
    memcpy(out + n, ps, m); n += m;

    if (nSlices == 0) {
        /* No slice control: the bitstream buffer holds the NAL units with
         * start codes as they are. */
        if (n + bsLen > cap) return 0;
        memcpy(out + n, bs, bsLen); n += bsLen;
    } else {
        for (UINT i = 0; i < nSlices; i++) {
            UINT loc = slices[i].BSNALunitDataLocation;
            UINT len = slices[i].SliceBytesInBuffer;
            if (loc > bsLen || len > bsLen - loc) { warn |= TRV_WARN_SLICE_RANGE; continue; }
            if (n + len > cap) return 0;
            memcpy(out + n, bs + loc, len); n += len;
        }
    }
    if (st) {
        st->Warnings |= warn;
        st->AccessUnits++;
    }
    return n;
}
