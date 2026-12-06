/* Copyright 2026 the Triton video contributors
 * SPDX-License-Identifier: MIT
 *
 * A nested Microsoft H.264 decoder MFT (msmpeg2vdec.dll) in software mode,
 * used by the D3D11 video decoder DDI to decode the access units it rebuilds
 * from the DXVA buffers.  No COM apartment and no import of mfplat: the DLLs
 * are loaded on first use.
 */
#pragma once
#include <windows.h>

typedef struct TRV_MFT TRV_MFT;

/* One decoded NV12 picture: luma rows at pY with Pitch, chroma rows at
 * pY + Pitch * Rows (Rows = luma rows in the buffer, >= Height). */
typedef void (*TRV_MFT_OUTPUT)(void *ctx, INT64 SampleTime, const BYTE *pY,
                               UINT Pitch, UINT Rows, UINT Width, UINT Height);

/* Width/Height: coded size hint for the input type (the SPS decides). */
TRV_MFT *trvMftCreate(UINT Width, UINT Height, HRESULT *pHr);
void     trvMftDestroy(TRV_MFT *m);
/* Feeds one Annex-B access unit and hands every picture the decoder emits to
 * cb.  With MF_LOW_LATENCY and max_num_reorder_frames 0 in the SPS that is
 * the picture of this access unit, before the call returns. */
HRESULT  trvMftDecode(TRV_MFT *m, const BYTE *pAu, size_t n, INT64 SampleTime,
                      TRV_MFT_OUTPUT cb, void *ctx);
/* Drops everything queued inside the decoder (seek / new stream). */
void     trvMftFlush(TRV_MFT *m);
