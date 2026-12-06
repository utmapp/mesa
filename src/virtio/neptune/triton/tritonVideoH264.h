/* Copyright 2026 the Triton video contributors
 * SPDX-License-Identifier: MIT */
#pragma once
#include <windows.h>
#include <dxva.h>

#define TRV_WARN_POC_TYPE1   0x1
#define TRV_WARN_FMO         0x2
#define TRV_WARN_SLICE_RANGE 0x4

/* max_num_reorder_frames written into the rebuilt SPS (default 0). */
extern UINT g_trvReorderFrames;

typedef struct TRV_H264_STATE {
    UINT   Warnings;
    UINT64 AccessUnits;
} TRV_H264_STATE;

/* Builds SPS + PPS + slices of one picture into out (Annex-B).  Returns the
 * number of bytes written, 0 when cap is too small. */
size_t trvH264BuildAccessUnit(TRV_H264_STATE *st,
                              const DXVA_PicParams_H264 *pp,
                              const DXVA_Qmatrix_H264 *qm,
                              const BYTE *bs, UINT bsLen,
                              const DXVA_Slice_H264_Short *slices, UINT nSlices,
                              BYTE *out, size_t cap);
