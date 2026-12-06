/* Copyright 2026 the Triton video contributors
 * SPDX-License-Identifier: MIT
 *
 * D3D11 video decode for Triton, entirely inside the guest.
 *
 * The host (D3DMetal behind the d3dmetal-native shim) has no planar video
 * formats, so NV12 textures and the DXVA decoder buffers never reach it:
 * they are "guest-only" resources in process memory (TRITON_RESOURCE.pSysmem,
 * pResource == NULL).  Map, copies and UpdateSubresource between them are
 * memcpy; views other than decoder output views fail as for any resource
 * without a host object.
 *
 * Decoding: the video function table (RetrieveSubObject) offers one profile,
 * H.264 VLD without film grain, short slice format.  At EndFrame the DXVA
 * buffers are turned back into an Annex-B access unit (tritonVideoH264.c)
 * and decoded by a nested Microsoft H.264 decoder MFT in software mode
 * (tritonVideoMft.c); its picture is written into the target array slice.
 * The decode runs on one worker thread per decoder: EndFrame only queues the
 * access unit and marks the target slice pending; Map, copies, updates and
 * destroy of a guest-only resource wait until its slices are written, like
 * a GPU decoder whose work the context synchronises.
 * Limits: H.264 progressive frames only (field pictures are skipped), NV12
 * output up to 4096x2304; decode speed is that of the CPU decoder.
 */

#include "triton.h"
#include "triton_log.h"
#include <dxva.h>
#include "tritonVideoH264.h"
#include "tritonVideoMft.h"

/* ---------- pending decodes ---------- */

static SRWLOCK            g_trvLock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_trvDone = CONDITION_VARIABLE_INIT;
static volatile LONG64    g_trvWaits, g_trvWaitTicks;

static LONGLONG trvNow(void) { LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart; }
#ifdef TRITON_HOT_LOG
static double trvMs(LONGLONG t)
{
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    return (double)t * 1000.0 / (double)f.QuadPart;
}
#endif


/* Waits until slices [first, first+count) of r have no queued decode. */
static void trvWaitSlices(PTRITON_RESOURCE r, UINT first, UINT count)
{
    if (!r || !r->pSlicePending) return;
    if (first >= r->SysSlices) return;
    if (count > r->SysSlices - first) count = r->SysSlices - first;
    BOOL busy = FALSE;
    for (UINT i = 0; i < count && !busy; i++)
        busy = ReadAcquire(&r->pSlicePending[first + i]) != 0;
    if (!busy) return;
    const LONGLONG t0 = trvNow();
    AcquireSRWLockExclusive(&g_trvLock);
    for (UINT i = 0; i < count; i++) {
        while (ReadAcquire(&r->pSlicePending[first + i]) != 0) {
            if (!SleepConditionVariableSRW(&g_trvDone, &g_trvLock, 5000, 0) &&
                GetLastError() == ERROR_TIMEOUT)
                TR_LOG("video: still waiting for a decode into slice %u after 5 s", first + i);
        }
    }
    ReleaseSRWLockExclusive(&g_trvLock);
    InterlockedIncrement64(&g_trvWaits);
    InterlockedAdd64(&g_trvWaitTicks, trvNow() - t0);
}

static void trvWaitAll(PTRITON_RESOURCE r) { if (r) trvWaitSlices(r, 0, r->SysSlices); }

static void trvSliceDone(PTRITON_RESOURCE r, UINT slice)
{
    AcquireSRWLockExclusive(&g_trvLock);
    InterlockedDecrement(&r->pSlicePending[slice]);
    ReleaseSRWLockExclusive(&g_trvLock);
    WakeAllConditionVariable(&g_trvDone);
}

/* ---------- guest-only resources ---------- */

static UINT trvBytesPerSample(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_NV12: return 1;
    case DXGI_FORMAT_P010:
    case DXGI_FORMAT_P016: return 2;
    default:               return 0;
    }
}

BOOL tritonVideoIsGuestFormat(DXGI_FORMAT f)
{
    return trvBytesPerSample(f) != 0;
}

BOOL tritonVideoIsGuestOnlyCreate(const D3D11DDIARG_CREATERESOURCE *a)
{
    if (a->BindFlags & D3D11_DDI_BIND_DECODER)
        return TRUE;
    return a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D &&
           tritonVideoIsGuestFormat(a->Format);
}

/* Format answers for the video formats (CheckFormatSupport).  The runtime
 * adds the API-level bits (TEXTURE2D, CPU_LOCKABLE, ...) for a format the
 * driver supports at all; decoder output is the one the driver must name. */
BOOL tritonVideoFormatSupport(DXGI_FORMAT f, UINT *pOut)
{
    if (f != DXGI_FORMAT_NV12)
        return FALSE;
    *pOut = D3D11_1DDI_FORMAT_SUPPORT_DECODER_OUTPUT;
    return TRUE;
}

static UINT trvAlign(UINT v, UINT a) { return (v + a - 1) & ~(a - 1); }

void tritonVideoCreateGuestResource(PTRITON_DEVICE pD, PTRITON_RESOURCE r,
                                    const D3D11DDIARG_CREATERESOURCE *a)
{
    SIZE_T slice, total;
    UINT pitch, rows, slices;
    if (a->ResourceDimension == D3D10DDIRESOURCE_BUFFER) {
        pitch = r->Width;            /* ByteWidth */
        rows = 1;
        slices = 1;
        r->SysLumaRows = 1;
    } else if (a->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D &&
               trvBytesPerSample(a->Format) && a->MipLevels <= 1 &&
               a->SampleDesc.Count <= 1 && r->Width && r->Height) {
        pitch = trvAlign(r->Width * trvBytesPerSample(a->Format), 128);
        r->SysLumaRows = r->Height;
        rows = r->Height + (r->Height + 1) / 2;
        slices = a->ArraySize ? a->ArraySize : 1;
    } else {
        TR_LOG("video: guest-only resource refused (dim %d fmt %u mips %u samples %u bind 0x%x)",
               a->ResourceDimension, (UINT)a->Format, a->MipLevels,
               a->SampleDesc.Count, a->BindFlags);
        tritonSetCreateError(pD, E_INVALIDARG);
        return;
    }
    if (!pitch) {
        tritonSetCreateError(pD, E_INVALIDARG);
        return;
    }
    slice = (SIZE_T)pitch * rows;
    total = slice * slices;
    r->pSysmem = (BYTE *)VirtualAlloc(NULL, total, MEM_COMMIT | MEM_RESERVE,
                                      PAGE_READWRITE);
    if (!r->pSysmem) {
        TR_LOG("video: guest-only resource of %zu bytes: out of memory", total);
        tritonSetCreateError(pD, E_OUTOFMEMORY);
        return;
    }
    r->pSlicePending = (volatile LONG *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                                  slices * sizeof(LONG));
    if (!r->pSlicePending) {
        VirtualFree(r->pSysmem, 0, MEM_RELEASE);
        r->pSysmem = NULL;
        tritonSetCreateError(pD, E_OUTOFMEMORY);
        return;
    }
    r->SysmemSize = total;
    r->SysRowPitch = pitch;
    r->SysSlicePitch = (UINT)slice;
    r->SysRows = rows;
    r->SysSlices = slices;

    if (a->pInitialDataUP) {
        for (UINT s = 0; s < slices; s++) {
            const D3D10_DDIARG_SUBRESOURCE_UP *u = &a->pInitialDataUP[s];
            if (!u->pSysMem) continue;
            const UINT srcPitch = u->SysMemPitch ? u->SysMemPitch : pitch;
            const UINT n = srcPitch < pitch ? srcPitch : pitch;
            for (UINT y = 0; y < rows; y++)
                memcpy(r->pSysmem + s * slice + (SIZE_T)y * pitch,
                       (const BYTE *)u->pSysMem + (SIZE_T)y * srcPitch, n);
        }
    }
    TR_LOG("video: guest-only %s %ux%u fmt %u x%u bind 0x%x (%zu bytes)",
           a->ResourceDimension == D3D10DDIRESOURCE_BUFFER ? "buffer" : "texture",
           r->Width, r->Height, (UINT)a->Format, slices, a->BindFlags, total);
}

void tritonVideoDestroyGuestResource(PTRITON_RESOURCE r)
{
    trvWaitAll(r);
    if (r->pSlicePending) {
        HeapFree(GetProcessHeap(), 0, (void *)r->pSlicePending);
        r->pSlicePending = NULL;
    }
    if (r->pSysmem) {
        VirtualFree(r->pSysmem, 0, MEM_RELEASE);
        r->pSysmem = NULL;
    }
}

void tritonVideoMap(PTRITON_RESOURCE r, UINT Subresource,
                    D3D10DDI_MAPPED_SUBRESOURCE *pMapped)
{
    if (Subresource >= r->SysSlices) {
        pMapped->pData = NULL;
        pMapped->RowPitch = pMapped->DepthPitch = 0;
        return;
    }
    trvWaitSlices(r, Subresource, 1);
    pMapped->pData = r->pSysmem + (SIZE_T)Subresource * r->SysSlicePitch;
    pMapped->RowPitch = r->SysRowPitch;
    pMapped->DepthPitch = r->SysSlicePitch;
}

/* Copies a box of one subresource.  For the planar formats the chroma plane
 * follows with half the rows; byte columns are the same (CbCr pairs). */
static void trvCopyBox(PTRITON_RESOURCE d, UINT dsub, UINT dx, UINT dy,
                       PTRITON_RESOURCE s, UINT ssub, const D3D10_DDI_BOX *box)
{
    if (!d->pSysmem || !s->pSysmem || dsub >= d->SysSlices || ssub >= s->SysSlices)
        return;
    const BOOL isBuf = s->SysLumaRows == 1 && s->SysRows == 1;
    const UINT bps = isBuf ? 1 : trvBytesPerSample(s->Format);
    UINT l = 0, t = 0, rr, bb;
    if (isBuf) { rr = s->SysRowPitch; bb = 1; }
    else       { rr = s->Width; bb = s->Height; }
    if (box) { l = box->left; t = box->top; rr = box->right; bb = box->bottom; }
    if (rr <= l || bb <= t) return;
    BYTE *db = d->pSysmem + (SIZE_T)dsub * d->SysSlicePitch;
    const BYTE *sb = s->pSysmem + (SIZE_T)ssub * s->SysSlicePitch;
    UINT w = (rr - l) * bps;
    const UINT dxb = dx * bps;
    if (dxb >= d->SysRowPitch) return;
    if (dxb + w > d->SysRowPitch) w = d->SysRowPitch - dxb;
    if (l * bps + w > s->SysRowPitch) return;
    for (UINT y = t; y < bb && y < s->SysLumaRows && dy + (y - t) < d->SysLumaRows; y++)
        memcpy(db + (SIZE_T)(dy + y - t) * d->SysRowPitch + dxb,
               sb + (SIZE_T)y * s->SysRowPitch + l * bps, w);
    if (isBuf) return;
    /* chroma plane */
    const UINT dc = d->SysLumaRows, sc = s->SysLumaRows;
    for (UINT y = t / 2; y < (bb + 1) / 2 && sc + y < s->SysRows; y++) {
        const UINT drow = dc + dy / 2 + (y - t / 2);
        if (drow >= d->SysRows) break;
        memcpy(db + (SIZE_T)drow * d->SysRowPitch + (dxb & ~(2 * bps - 1)),
               sb + (SIZE_T)(sc + y) * s->SysRowPitch + ((l * bps) & ~(2 * bps - 1)), w);
    }
}

BOOL tritonVideoCopy(PTRITON_DEVICE pD, PTRITON_RESOURCE d, PTRITON_RESOURCE s)
{
    if (!d->pSysmem && !s->pSysmem)
        return FALSE;
    if (!d->pSysmem || !s->pSysmem) {
        TR_STUB("video: copy between a guest-only and a host resource");
        (void)pD;
        return TRUE;
    }
    trvWaitAll(s);
    trvWaitAll(d);
    const UINT n = d->SysSlices < s->SysSlices ? d->SysSlices : s->SysSlices;
    if (d->SysSlicePitch == s->SysSlicePitch && d->SysRowPitch == s->SysRowPitch) {
        memcpy(d->pSysmem, s->pSysmem, (SIZE_T)n * d->SysSlicePitch);
        return TRUE;
    }
    for (UINT i = 0; i < n; i++)
        trvCopyBox(d, i, 0, 0, s, i, NULL);
    return TRUE;
}

BOOL tritonVideoCopyRegion(PTRITON_DEVICE pD, PTRITON_RESOURCE d, UINT dsub,
                           UINT dx, UINT dy, PTRITON_RESOURCE s, UINT ssub,
                           const D3D10_DDI_BOX *box)
{
    if (!d->pSysmem && !s->pSysmem)
        return FALSE;
    if (!d->pSysmem || !s->pSysmem) {
        TR_STUB("video: region copy between a guest-only and a host resource");
        (void)pD;
        return TRUE;
    }
    trvWaitSlices(s, ssub, 1);
    trvWaitSlices(d, dsub, 1);
    trvCopyBox(d, dsub, dx, dy, s, ssub, box);
    return TRUE;
}

void tritonVideoUpdateSubresource(PTRITON_RESOURCE r, UINT sub,
                                  const D3D10_DDI_BOX *box, const VOID *pSrc,
                                  UINT SrcRowPitch)
{
    if (!r->pSysmem || sub >= r->SysSlices || !pSrc)
        return;
    trvWaitSlices(r, sub, 1);
    const BOOL isBuf = r->SysLumaRows == 1 && r->SysRows == 1;
    BYTE *db = r->pSysmem + (SIZE_T)sub * r->SysSlicePitch;
    if (isBuf) {
        UINT l = box ? box->left : 0, rr = box ? box->right : r->SysRowPitch;
        if (rr > r->SysRowPitch) rr = r->SysRowPitch;
        if (rr > l) memcpy(db + l, pSrc, rr - l);
        return;
    }
    const UINT bps = trvBytesPerSample(r->Format);
    UINT l = 0, t = 0, rr = r->Width, bb = r->Height;
    if (box) { l = box->left; t = box->top; rr = box->right; bb = box->bottom; }
    if (rr <= l || bb <= t || rr > r->Width || bb > r->Height) return;
    const UINT w = (rr - l) * bps;
    const BYTE *sp = (const BYTE *)pSrc;
    for (UINT y = t; y < bb; y++)
        memcpy(db + (SIZE_T)y * r->SysRowPitch + l * bps,
               sp + (SIZE_T)(y - t) * SrcRowPitch, w);
    const BYTE *uv = sp + (SIZE_T)(bb - t) * SrcRowPitch;
    for (UINT y = t / 2; y < (bb + 1) / 2; y++)
        memcpy(db + (SIZE_T)(r->SysLumaRows + y) * r->SysRowPitch + l * bps,
               uv + (SIZE_T)(y - t / 2) * SrcRowPitch, w);
}

/* ---------- decoder objects ---------- */

/* DXVA2_ModeH264_E = D3D11_DECODER_PROFILE_H264_VLD_NOFGT */
static const GUID trvH264VldNoFgt = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static const GUID trvNoEncrypt    = {0x1b81bed0, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};

#define TRV_MAX_W 4096
#define TRV_MAX_H 2304
#define TRV_MAX_SLICES 1024

typedef struct TRITON_VDOV {
    PTRITON_RESOURCE pRes;
    UINT             Slice;
} TRITON_VDOV;

#define TRV_QUEUE 16

/* One queued access unit for the worker thread. */
typedef struct TRV_JOB {
    BYTE            *pAu;
    SIZE_T           Cap, Len;
    PTRITON_RESOURCE pRes;
    UINT             Slice, nSlices;
    INT64            Frame;
} TRV_JOB;

typedef struct TRITON_VDECODER {
    PTRITON_DEVICE                  pD;
    D3D11_1DDI_VIDEO_DECODER_DESC   Desc;
    D3D11_1DDI_VIDEO_DECODER_CONFIG Config;
    TRV_MFT                        *pMft;
    TRV_H264_STATE                  H264;
    /* the frame between BeginFrame and EndFrame */
    PTRITON_RESOURCE                pTarget;
    UINT                            TargetSlice;
    BOOL                            HavePP, HaveQM;
    DXVA_PicParams_H264             PP;
    DXVA_Qmatrix_H264               QM;
    DXVA_Slice_H264_Short          *pSlices;
    UINT                            nSlices;
    BYTE                           *pBs;
    UINT                            BsLen, BsCap;
    UINT64                          Frames, Outputs, Missing;
    /* worker thread and its queue (Head = oldest job) */
    TRV_JOB                         Jobs[TRV_QUEUE];
    UINT                            Head, Count;
    BOOL                            Stop;
    SRWLOCK                         QLock;
    CONDITION_VARIABLE              QHasJob, QHasRoom;
    HANDLE                          hThread;
    /* timing (QPC ticks), logged every 120 frames by the worker; the
     * caller-side sums are read there without a lock (statistics only) */
    LONGLONG                        tLastEnd, tGap, tBuild, tQueueFull;
    LONGLONG                        tDecode, tCopy, tIdle;
    UINT64                          Decoded;
} TRITON_VDECODER;

static void APIENTRY trvGetProfileCount(D3D10DDI_HDEVICE h, UINT *pCount)
{
    (void)h;
    *pCount = 1;
}

static void APIENTRY trvGetProfile(D3D10DDI_HDEVICE h, UINT i, GUID *pGuid)
{
    (void)h;
    if (i == 0) *pGuid = trvH264VldNoFgt;
    else memset(pGuid, 0, sizeof(*pGuid));
}

static void APIENTRY trvCheckDecoderFormat(D3D10DDI_HDEVICE h, const GUID *pProfile,
                                           DXGI_FORMAT f, BOOL *pSupported)
{
    (void)h;
    *pSupported = IsEqualGUID(pProfile, &trvH264VldNoFgt) && f == DXGI_FORMAT_NV12;
}

static BOOL trvDescOk(const D3D11_1DDI_VIDEO_DECODER_DESC *d)
{
    return d && IsEqualGUID(&d->Guid, &trvH264VldNoFgt) &&
           d->OutputFormat == DXGI_FORMAT_NV12 &&
           d->SampleWidth && d->SampleHeight &&
           d->SampleWidth <= TRV_MAX_W && d->SampleHeight <= TRV_MAX_H;
}

static void APIENTRY trvGetConfigCount(D3D10DDI_HDEVICE h,
                                       const D3D11_1DDI_VIDEO_DECODER_DESC *d,
                                       UINT *pCount)
{
    (void)h;
    *pCount = trvDescOk(d) ? 1 : 0;
}

static void APIENTRY trvGetConfig(D3D10DDI_HDEVICE h,
                                  const D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT i,
                                  D3D11_1DDI_VIDEO_DECODER_CONFIG *c)
{
    (void)h; (void)d; (void)i;
    memset(c, 0, sizeof(*c));
    c->guidConfigBitstreamEncryption = trvNoEncrypt;
    c->guidConfigMBcontrolEncryption = trvNoEncrypt;
    c->guidConfigResidDiffEncryption = trvNoEncrypt;
    c->ConfigBitstreamRaw = 2;   /* short slice control (DXVA_Slice_H264_Short) */
}

static const struct {
    D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE Type;
} k_trvBufs[] = {
    { D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS },
    { D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX },
    { D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL },
    { D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM },
};

static void APIENTRY trvGetBufferTypeCount(D3D10DDI_HDEVICE h,
                                           const D3D11_1DDI_VIDEO_DECODER_DESC *d,
                                           UINT *pCount)
{
    (void)h; (void)d;
    *pCount = (UINT)(sizeof(k_trvBufs) / sizeof(k_trvBufs[0]));
}

static void APIENTRY trvGetBufferInfo(D3D10DDI_HDEVICE h,
                                      const D3D11_1DDI_VIDEO_DECODER_DESC *d, UINT i,
                                      D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO *pInfo)
{
    (void)h;
    memset(pInfo, 0, sizeof(*pInfo));
    if (i >= sizeof(k_trvBufs) / sizeof(k_trvBufs[0]))
        return;
    pInfo->Type = k_trvBufs[i].Type;
    switch (pInfo->Type) {
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS:
        pInfo->Size = 4096; break;
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX:
        pInfo->Size = 4096; break;
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL:
        pInfo->Size = TRV_MAX_SLICES * (UINT)sizeof(DXVA_Slice_H264_Long); break;
    default: {
        UINT w = d ? d->SampleWidth : 1920, hh = d ? d->SampleHeight : 1088;
        UINT sz = w * hh * 3 / 2;
        pInfo->Size = sz < (2u << 20) ? (2u << 20) : sz;
        break;
    }
    }
    pInfo->Usage = D3D10_DDI_USAGE_STAGING;
}

static DWORD WINAPI trvWorker(void *arg);

static SIZE_T APIENTRY trvCalcDecoderSize(D3D10DDI_HDEVICE h,
                                          const D3D11_1DDIARG_CREATEVIDEODECODER *a)
{
    (void)h; (void)a;
    return sizeof(TRITON_VDECODER);
}

static HRESULT APIENTRY trvCreateDecoder(D3D10DDI_HDEVICE h,
                                         const D3D11_1DDIARG_CREATEVIDEODECODER *a,
                                         D3D11_1DDI_HDECODE hDec,
                                         D3D11_1DDI_HRTDECODE hRT)
{
    (void)hRT;
    TRITON_VDECODER *v = (TRITON_VDECODER *)hDec.pDrvPrivate;
    if (!v || !a) return E_INVALIDARG;
    memset(v, 0, sizeof(*v));
    if (!trvDescOk(&a->Desc) || a->Config.ConfigBitstreamRaw != 2) {
        TR_LOG("video: CreateVideoDecoder refused %ux%u fmt %u raw %u",
               a->Desc.SampleWidth, a->Desc.SampleHeight,
               (UINT)a->Desc.OutputFormat, a->Config.ConfigBitstreamRaw);
        return E_INVALIDARG;
    }
    v->pD = (PTRITON_DEVICE)h.pDrvPrivate;
    v->Desc = a->Desc;
    v->Config = a->Config;
    v->pSlices = (DXVA_Slice_H264_Short *)HeapAlloc(
        GetProcessHeap(), 0, TRV_MAX_SLICES * sizeof(DXVA_Slice_H264_Short));
    v->BsCap = 4u << 20;
    v->pBs = (BYTE *)HeapAlloc(GetProcessHeap(), 0, v->BsCap);
    if (!v->pSlices || !v->pBs)
        goto oom;
    HRESULT hr;
    v->pMft = trvMftCreate(a->Desc.SampleWidth, a->Desc.SampleHeight, &hr);
    if (!v->pMft) {
        TR_LOG("video: nested H.264 decoder unavailable hr=0x%08lx", hr);
        goto fail;
    }
    InitializeSRWLock(&v->QLock);
    InitializeConditionVariable(&v->QHasJob);
    InitializeConditionVariable(&v->QHasRoom);
    v->hThread = CreateThread(NULL, 0, trvWorker, v, 0, NULL);
    if (!v->hThread) {
        hr = HRESULT_FROM_WIN32(GetLastError());
        trvMftDestroy(v->pMft);
        goto fail;
    }
    TR_LOG("video: CreateVideoDecoder H.264 %ux%u NV12 (worker thread, queue %u)",
           a->Desc.SampleWidth, a->Desc.SampleHeight, TRV_QUEUE);
    return S_OK;
oom:
    hr = E_OUTOFMEMORY;
fail:
    if (v->pSlices) HeapFree(GetProcessHeap(), 0, v->pSlices);
    if (v->pBs) HeapFree(GetProcessHeap(), 0, v->pBs);
    memset(v, 0, sizeof(*v));
    return FAILED(hr) ? hr : E_FAIL;
}

static void APIENTRY trvDestroyDecoder(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hDec)
{
    (void)h;
    TRITON_VDECODER *v = (TRITON_VDECODER *)hDec.pDrvPrivate;
    if (!v) return;
    if (v->hThread) {
        AcquireSRWLockExclusive(&v->QLock);
        v->Stop = TRUE;
        ReleaseSRWLockExclusive(&v->QLock);
        WakeAllConditionVariable(&v->QHasJob);
        WaitForSingleObject(v->hThread, INFINITE);   /* finishes queued jobs */
        CloseHandle(v->hThread);
    }
    TR_LOG("video: DestroyVideoDecoder after %llu frames, %llu pictures, %llu missing, warnings 0x%x",
           (unsigned long long)v->Frames, (unsigned long long)v->Outputs,
           (unsigned long long)v->Missing, v->H264.Warnings);
    trvMftDestroy(v->pMft);
    for (UINT i = 0; i < TRV_QUEUE; i++)
        if (v->Jobs[i].pAu) HeapFree(GetProcessHeap(), 0, v->Jobs[i].pAu);
    if (v->pSlices) HeapFree(GetProcessHeap(), 0, v->pSlices);
    if (v->pBs) HeapFree(GetProcessHeap(), 0, v->pBs);
    memset(v, 0, sizeof(*v));
}

static HRESULT APIENTRY trvBeginFrame(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hDec,
                                      const D3D11_1DDIARG_VIDEODECODERBEGINFRAME *a)
{
    (void)h;
    TRITON_VDECODER *v = (TRITON_VDECODER *)hDec.pDrvPrivate;
    TRITON_VDOV *o = a ? (TRITON_VDOV *)a->hOutputView.pDrvPrivate : NULL;
    if (!v || !v->pMft || !o || !o->pRes || !o->pRes->pSysmem)
        return E_INVALIDARG;
    v->pTarget = o->pRes;
    v->TargetSlice = o->Slice;
    v->HavePP = v->HaveQM = FALSE;
    v->nSlices = 0;
    v->BsLen = 0;
    return S_OK;
}

static HRESULT trvTakeBuffer(TRITON_VDECODER *v, D3D10DDI_HRESOURCE hRes,
                             D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE type,
                             UINT off, UINT size)
{
    PTRITON_RESOURCE r = (PTRITON_RESOURCE)hRes.pDrvPrivate;
    if (!r || !r->pSysmem || (UINT64)off + size > r->SysmemSize)
        return E_INVALIDARG;
    const BYTE *p = r->pSysmem + off;
    switch (type) {
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS:
        if (size < sizeof(v->PP)) return E_INVALIDARG;
        memcpy(&v->PP, p, sizeof(v->PP));
        v->HavePP = TRUE;
        break;
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX:
        if (size < sizeof(v->QM)) return E_INVALIDARG;
        memcpy(&v->QM, p, sizeof(v->QM));
        v->HaveQM = TRUE;
        break;
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL: {
        UINT n = size / (UINT)sizeof(DXVA_Slice_H264_Short);
        if (v->nSlices + n > TRV_MAX_SLICES) n = TRV_MAX_SLICES - v->nSlices;
        memcpy(v->pSlices + v->nSlices, p, (SIZE_T)n * sizeof(DXVA_Slice_H264_Short));
        v->nSlices += n;
        break;
    }
    case D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM:
        if (v->BsLen + size > v->BsCap) {
            UINT cap = (v->BsLen + size) * 2;
            BYTE *nb = (BYTE *)HeapReAlloc(GetProcessHeap(), 0, v->pBs, cap);
            if (!nb) return E_OUTOFMEMORY;
            v->pBs = nb; v->BsCap = cap;
        }
        memcpy(v->pBs + v->BsLen, p, size);
        v->BsLen += size;
        break;
    default:
        TR_STUB("video: decoder buffer of an unexpected type");
        break;
    }
    return S_OK;
}

static HRESULT APIENTRY trvSubmitBuffers(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hDec,
                                         UINT n, const D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC *d)
{
    (void)h;
    TRITON_VDECODER *v = (TRITON_VDECODER *)hDec.pDrvPrivate;
    if (!v || !v->pMft) return E_INVALIDARG;
    for (UINT i = 0; i < n; i++) {
        HRESULT hr = trvTakeBuffer(v, d[i].hResource, d[i].BufferType,
                                   d[i].DataOffset, d[i].DataSize);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

static HRESULT APIENTRY trvSubmitBuffers1(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hDec,
                                          UINT n, const D3DWDDM2_0DDI_VIDEO_DECODER_BUFFER_DESC1 *d)
{
    (void)h;
    TRITON_VDECODER *v = (TRITON_VDECODER *)hDec.pDrvPrivate;
    if (!v || !v->pMft) return E_INVALIDARG;
    for (UINT i = 0; i < n; i++) {
        HRESULT hr = trvTakeBuffer(v, d[i].hResource, d[i].BufferType,
                                   d[i].DataOffset, d[i].DataSize);
        if (FAILED(hr)) return hr;
    }
    return S_OK;
}

typedef struct { TRITON_VDECODER *v; const TRV_JOB *job; BOOL got; } TRV_OUTCTX;

/* Runs on the worker thread. */
static void trvOnPicture(void *ctx, INT64 t, const BYTE *pY, UINT pitch,
                         UINT rows, UINT w, UINT hgt)
{
    TRV_OUTCTX *c = (TRV_OUTCTX *)ctx;
    TRITON_VDECODER *v = c->v;
    PTRITON_RESOURCE r = c->job->pRes;
    const UINT slice = c->job->Slice;
    (void)hgt;
    v->Outputs++;
    if (t != c->job->Frame || !r || !r->pSysmem || slice >= r->SysSlices) {
        /* Not this frame's picture: with reorder 0 that only happens after
         * a decode error left a picture queued. */
        TR_STUB("video: nested decoder returned a picture of another frame");
        return;
    }
    const LONGLONG t0 = trvNow();
    BYTE *dst = r->pSysmem + (SIZE_T)slice * r->SysSlicePitch;
    UINT n = w < r->SysRowPitch ? w : r->SysRowPitch;
    if (n > pitch) n = pitch;
    const UINT ly = rows < r->SysLumaRows ? rows : r->SysLumaRows;
    for (UINT y = 0; y < ly; y++)
        memcpy(dst + (SIZE_T)y * r->SysRowPitch, pY + (SIZE_T)y * pitch, n);
    const BYTE *uv = pY + (SIZE_T)pitch * rows;
    const UINT cy = r->SysRows - r->SysLumaRows;
    for (UINT y = 0; y < cy && y < rows / 2; y++)
        memcpy(dst + (SIZE_T)(r->SysLumaRows + y) * r->SysRowPitch,
               uv + (SIZE_T)y * pitch, n);
    v->tCopy += trvNow() - t0;
    c->got = TRUE;
}

static DWORD WINAPI trvWorker(void *arg)
{
    TRITON_VDECODER *v = (TRITON_VDECODER *)arg;
    for (;;) {
        const LONGLONG ti = trvNow();
        AcquireSRWLockExclusive(&v->QLock);
        while (!v->Count && !v->Stop)
            SleepConditionVariableSRW(&v->QHasJob, &v->QLock, INFINITE, 0);
        if (!v->Count) {               /* Stop and nothing left */
            ReleaseSRWLockExclusive(&v->QLock);
            return 0;
        }
        TRV_JOB *job = &v->Jobs[v->Head];
        ReleaseSRWLockExclusive(&v->QLock);
        const LONGLONG t0 = trvNow();
        v->tIdle += t0 - ti;

        TRV_OUTCTX c = { v, job, FALSE };
        HRESULT hr = trvMftDecode(v->pMft, job->pAu, job->Len, job->Frame, trvOnPicture, &c);
        v->tDecode += trvNow() - t0;
        if (!c.got) {
            v->Missing++;
            if (v->Missing <= 8)
                TR_LOG("video: frame %lld (%zu bytes, %u slices) gave no picture hr=0x%08lx",
                       (long long)job->Frame, job->Len, job->nSlices, hr);
        }
        ++v->Decoded;
#ifdef TRITON_HOT_LOG
        if (v->Decoded % 120 == 0) {
            const double k = 1.0 / 120.0;
            const LONG64 waits = InterlockedExchange64(&g_trvWaits, 0);
            const LONG64 wt = InterlockedExchange64(&g_trvWaitTicks, 0);
            TR_LOG_HOT("video: per frame over the last 120: worker decode %.2f ms (copy %.2f) idle %.2f ms; "
                   "caller: AU build %.3f ms, queue full %.2f ms, outside EndFrame %.2f ms; "
                   "reader waits %lld (%.2f ms each)",
                   trvMs(v->tDecode) * k, trvMs(v->tCopy) * k, trvMs(v->tIdle) * k,
                   trvMs(v->tBuild) * k, trvMs(v->tQueueFull) * k, trvMs(v->tGap) * k,
                   (long long)waits, waits ? trvMs(wt) / (double)waits : 0.0);
            v->tDecode = v->tCopy = v->tIdle = 0;
            v->tBuild = v->tQueueFull = v->tGap = 0;
        }
#endif

        PTRITON_RESOURCE r = job->pRes;
        const UINT slice = job->Slice;
        AcquireSRWLockExclusive(&v->QLock);
        v->Head = (v->Head + 1) % TRV_QUEUE;
        v->Count--;
        ReleaseSRWLockExclusive(&v->QLock);
        WakeAllConditionVariable(&v->QHasRoom);
        trvSliceDone(r, slice);
    }
}

static void APIENTRY trvEndFrame(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hDec)
{
    (void)h;
    TRITON_VDECODER *v = (TRITON_VDECODER *)hDec.pDrvPrivate;
    if (!v || !v->pMft || !v->pTarget) return;
    PTRITON_RESOURCE r = v->pTarget;
    const UINT slice = v->TargetSlice;
    v->pTarget = NULL;
    if (!v->HavePP || !v->BsLen) {
        TR_STUB("video: EndFrame without picture parameters or bitstream");
        return;
    }
    if (!r->pSlicePending || slice >= r->SysSlices) {
        TR_STUB("video: EndFrame target slice out of range");
        return;
    }
    if (v->PP.field_pic_flag) {
        /* Field pictures (interlaced streams) are not supported: the nested
         * decoder returns one picture per frame, not per field.  The
         * target keeps its old content. */
        TR_STUB("video: field pictures (interlaced H.264) are not supported");
        v->Frames++;
        return;
    }
    const LONGLONG t0 = trvNow();
    if (v->tLastEnd) v->tGap += t0 - v->tLastEnd;

    /* A free slot; the worker never touches slots beyond Head+Count. */
    AcquireSRWLockExclusive(&v->QLock);
    while (v->Count == TRV_QUEUE)
        SleepConditionVariableSRW(&v->QHasRoom, &v->QLock, INFINITE, 0);
    TRV_JOB *job = &v->Jobs[(v->Head + v->Count) % TRV_QUEUE];
    ReleaseSRWLockExclusive(&v->QLock);
    const LONGLONG t1 = trvNow();
    v->tQueueFull += t1 - t0;

    const SIZE_T need = (SIZE_T)v->BsLen + 4096;
    if (job->Cap < need) {
        BYTE *p = job->pAu ? (BYTE *)HeapReAlloc(GetProcessHeap(), 0, job->pAu, need * 2)
                           : (BYTE *)HeapAlloc(GetProcessHeap(), 0, need * 2);
        if (!p) {
            TR_STUB("video: out of memory for an access unit");
            return;
        }
        job->pAu = p;
        job->Cap = need * 2;
    }
    job->Len = trvH264BuildAccessUnit(&v->H264, &v->PP,
                                      v->HaveQM ? &v->QM : NULL,
                                      v->pBs, v->BsLen,
                                      v->pSlices, v->nSlices,
                                      job->pAu, job->Cap);
    v->Frames++;
    if (!job->Len) {
        TR_STUB("video: access unit did not fit");
        return;
    }
    job->pRes = r;
    job->Slice = slice;
    job->nSlices = v->nSlices;
    job->Frame = (INT64)v->Frames;
    InterlockedIncrement(&r->pSlicePending[slice]);

    AcquireSRWLockExclusive(&v->QLock);
    v->Count++;
    ReleaseSRWLockExclusive(&v->QLock);
    WakeConditionVariable(&v->QHasJob);
    v->tLastEnd = trvNow();
    v->tBuild += v->tLastEnd - t1;
}

static HRESULT APIENTRY trvDecoderExtension(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hDec,
                                            const D3D11_1DDIARG_VIDEODECODEREXTENSION *a)
{
    (void)h; (void)hDec; (void)a;
    TR_STUB("video: DecoderExtension");
    return E_NOTIMPL;
}

static HRESULT APIENTRY trvDecoderGetHandle(D3D10DDI_HDEVICE h, D3D11_1DDI_HDECODE hDec,
                                            HANDLE *p)
{
    (void)h; (void)hDec;
    if (p) *p = NULL;
    return S_OK;
}

static SIZE_T APIENTRY trvCalcVdovSize(D3D10DDI_HDEVICE h,
                                       const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *a)
{
    (void)h; (void)a;
    return sizeof(TRITON_VDOV);
}

static HRESULT APIENTRY trvCreateVdov(D3D10DDI_HDEVICE h,
                                      const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW *a,
                                      D3D11_1DDI_HVIDEODECODEROUTPUTVIEW hView,
                                      D3D11_1DDI_HRTVIDEODECODEROUTPUTVIEW hRT)
{
    (void)h; (void)hRT;
    TRITON_VDOV *o = (TRITON_VDOV *)hView.pDrvPrivate;
    PTRITON_RESOURCE r = a ? (PTRITON_RESOURCE)a->hDrvResource.pDrvPrivate : NULL;
    if (!o) return E_INVALIDARG;
    memset(o, 0, sizeof(*o));
    if (!r || !r->pSysmem || r->Format != DXGI_FORMAT_NV12 ||
        a->FirstArraySlice >= r->SysSlices || a->MipSlice != 0) {
        TR_LOG("video: decoder output view refused (guest-only %d fmt %u slice %u)",
               r && r->pSysmem, r ? (UINT)r->Format : 0, a ? a->FirstArraySlice : 0);
        return E_INVALIDARG;
    }
    o->pRes = r;
    o->Slice = a->FirstArraySlice;
    return S_OK;
}

static void APIENTRY trvDestroyVdov(D3D10DDI_HDEVICE h, D3D11_1DDI_HVIDEODECODEROUTPUTVIEW hView)
{
    (void)h;
    TRITON_VDOV *o = (TRITON_VDOV *)hView.pDrvPrivate;
    if (o) memset(o, 0, sizeof(*o));
}

static HRESULT APIENTRY trvGetContentProtectionCaps(D3D10DDI_HDEVICE h, const GUID *pCrypto,
                                                    const GUID *pProfile,
                                                    D3D11_1DDI_VIDEO_CONTENT_PROTECTION_CAPS *c)
{
    (void)h; (void)pCrypto; (void)pProfile;
    if (c) memset(c, 0, sizeof(*c));
    return S_OK;
}

static void APIENTRY trvQueryVideoCapabilities(D3D10DDI_HDEVICE h,
                                               D3DWDDM2_0DDI_VIDEO_CAPABILITY_QUERY q,
                                               UINT size, VOID *p)
{
    (void)h; (void)q;
    if (p && size) memset(p, 0, size);
}

/* Every slot without an implementation: video processing, crypto,
 * authenticated channels.  The creates fail, so the per-object calls
 * behind them are never reached; the queries answer "nothing". */
static void   APIENTRY trvStubV(void)  { TR_STUB("video: unimplemented void video DDI"); }
static HRESULT APIENTRY trvStubHr(void) { TR_STUB("video: unimplemented video DDI"); return E_NOTIMPL; }
static SIZE_T APIENTRY trvStubSize(void) { return 64; }

static void trvFillVideoFuncs(D3DWDDM2_1DDI_VIDEODEVICEFUNCS *f)
{
    void **slot = (void **)f;
    const SIZE_T n = sizeof(*f) / sizeof(void *);
    for (SIZE_T i = 0; i < n; i++) slot[i] = (void *)trvStubV;

    /* Creates and HRESULT queries must not look successful. */
#define HR(x)   *(void **)&f->x = (void *)trvStubHr
#define SZ(x)   *(void **)&f->x = (void *)trvStubSize
    SZ(pfnCalcPrivateVideoProcessorEnumSize);  HR(pfnCreateVideoProcessorEnum);
    SZ(pfnCalcPrivateVideoProcessorSize);      HR(pfnCreateVideoProcessor);
    HR(pfnGetVideoProcessorCustomRate);
    HR(pfnVideoProcessorSetOutputExtension);   HR(pfnVideoProcessorGetOutputExtension);
    HR(pfnVideoProcessorSetStreamExtension);   HR(pfnVideoProcessorGetStreamExtension);
    HR(pfnVideoProcessorBlt);
    SZ(pfnCalcPrivateVideoProcessorInputViewSize);  HR(pfnCreateVideoProcessorInputView);
    SZ(pfnCalcPrivateVideoProcessorOutputViewSize); HR(pfnCreateVideoProcessorOutputView);
    HR(pfnGetCryptoKeyExchangeType);
    SZ(pfnCalcPrivateCryptoSessionSize);       HR(pfnCreateCryptoSession);
    HR(pfnGetCertificateSize);                 HR(pfnGetCertificate);
    HR(pfnNegotiateCryptoSessionKeyExchange);
    SZ(pfnCalcPrivateAuthenticatedChannelSize); HR(pfnCreateAuthenticatedChannel);
    HR(pfnNegotiateAuthenticatedChannelKeyExchange);
    HR(pfnQueryAuthenticatedChannel);          HR(pfnConfigureAuthenticatedChannel);
    HR(pfnCryptoSessionGetHandle);             HR(pfnGetCaptureHandle);
    HR(pfnGetDataForNewHardwareKey);
    HR(pfnVideoDecoderEnableDownsampling);     HR(pfnVideoDecoderUpdateDownsampling);
    HR(pfnVideoProcessorGetBehaviorHints);
#undef HR
#undef SZ

    f->pfnGetVideoDecoderProfileCount   = trvGetProfileCount;
    f->pfnGetVideoDecoderProfile        = trvGetProfile;
    f->pfnCheckVideoDecoderFormat       = trvCheckDecoderFormat;
    f->pfnGetVideoDecoderConfigCount    = trvGetConfigCount;
    f->pfnGetVideoDecoderConfig         = trvGetConfig;
    f->pfnGetVideoDecoderBufferTypeCount = trvGetBufferTypeCount;
    f->pfnGetVideoDecoderBufferInfo     = trvGetBufferInfo;
    f->pfnCalcPrivateVideoDecoderSize   = trvCalcDecoderSize;
    f->pfnCreateVideoDecoder            = trvCreateDecoder;
    f->pfnDestroyVideoDecoder           = trvDestroyDecoder;
    f->pfnVideoDecoderExtension         = trvDecoderExtension;
    f->pfnVideoDecoderBeginFrame        = trvBeginFrame;
    f->pfnVideoDecoderEndFrame          = trvEndFrame;
    f->pfnVideoDecoderSubmitBuffers     = trvSubmitBuffers;
    f->pfnCalcPrivateVideoDecoderOutputViewSize = trvCalcVdovSize;
    f->pfnCreateVideoDecoderOutputView  = trvCreateVdov;
    f->pfnDestroyVideoDecoderOutputView = trvDestroyVdov;
    f->pfnVideoDecoderGetHandle         = trvDecoderGetHandle;
    f->pfnGetContentProtectionCaps      = trvGetContentProtectionCaps;
    f->pfnVideoDecoderSubmitBuffers1    = trvSubmitBuffers1;
    f->pfnQueryVideoCapabilities        = trvQueryVideoCapabilities;
}

/* D3D10DDIARG_CREATEDEVICE.ppfnRetrieveSubObject: the runtime asks for the
 * video function table when an app queries ID3D11VideoDevice.  The 11.1,
 * 2.0 and 2.1 tables are prefixes of each other (checked against the
 * 26100 WDK header); the 2.4 ones are not and are not offered. */
HRESULT APIENTRY tritonRetrieveSubObject(D3D10DDI_HDEVICE hDevice, UINT32 id,
                                         SIZE_T ps, void *pParams,
                                         SIZE_T os, void *pOut)
{
    (void)hDevice; (void)os; (void)pOut;
    D3DWDDM2_1DDI_VIDEODEVICEFUNCS all;
    SIZE_T n;
    void *dst;
    switch (id) {
    case D3D11_1DDI_VIDEO_FUNCTIONS:
        if (!pParams || ps < sizeof(D3D11_1DDI_VIDEO_INPUT)) return E_INVALIDARG;
        dst = ((D3D11_1DDI_VIDEO_INPUT *)pParams)->p11VideoDeviceFuncs;
        n = sizeof(D3D11_1DDI_VIDEODEVICEFUNCS);
        break;
    case D3DWDDM2_0DDI_VIDEO_FUNCTIONS:
        if (!pParams || ps < sizeof(D3DWDDM2_0DDI_VIDEO_INPUT)) return E_INVALIDARG;
        dst = ((D3DWDDM2_0DDI_VIDEO_INPUT *)pParams)->pWDDM2_0VideoDeviceFuncs;
        n = sizeof(D3DWDDM2_0DDI_VIDEODEVICEFUNCS);
        break;
    case D3DWDDM2_1DDI_VIDEO_FUNCTIONS:
        if (!pParams || ps < sizeof(D3DWDDM2_1DDI_VIDEO_INPUT)) return E_INVALIDARG;
        dst = ((D3DWDDM2_1DDI_VIDEO_INPUT *)pParams)->pWDDM2_1VideoDeviceFuncs;
        n = sizeof(D3DWDDM2_1DDI_VIDEODEVICEFUNCS);
        break;
    default:
        TR_LOG("video: RetrieveSubObject id %u not offered", id);
        return E_NOTIMPL;
    }
    if (!dst) return E_INVALIDARG;
    trvFillVideoFuncs(&all);
    memcpy(dst, &all, n);
    TR_LOG("video: RetrieveSubObject id %u: video table (%zu bytes)", id, n);
    return S_OK;
}
