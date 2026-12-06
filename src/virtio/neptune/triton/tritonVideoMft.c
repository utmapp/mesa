/* Copyright 2026 the Triton video contributors
 * SPDX-License-Identifier: MIT
 *
 * Nested software H.264 decoder for the D3D11 video decoder DDI (see
 * tritonVideoMft.h).  Checked outside the driver with a small MFT test program:
 * the Microsoft decoder in software mode with MF_LOW_LATENCY=1 is bit-exact
 * against ffmpeg and, fed SPSs with max_num_reorder_frames 0, returns each
 * picture right after its own access unit.
 */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>

#include "tritonVideoMft.h"
#include "triton_log.h"

/* Own GUID copies: the UMD links neither mfuuid.lib nor mfplat.lib. */
static const GUID trvCLSID_H264Dec      = {0x62ce7e72, 0x4c71, 0x4d20, {0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d}};
static const GUID trvIID_IClassFactory  = {0x00000001, 0x0000, 0x0000, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID trvIID_IMFTransform   = {0xbf94c121, 0x5b05, 0x4e6f, {0x80, 0x00, 0xba, 0x59, 0x89, 0x61, 0x41, 0x4d}};
static const GUID trvMF_MT_MAJOR_TYPE   = {0x48eba18e, 0xf8c9, 0x4687, {0xbf, 0x11, 0x0a, 0x74, 0xc9, 0xf9, 0x6a, 0x8f}};
static const GUID trvMF_MT_SUBTYPE      = {0xf7e34c9a, 0x42e8, 0x4714, {0xb7, 0x4b, 0xcb, 0x29, 0xd7, 0x2c, 0x35, 0xe5}};
static const GUID trvMF_MT_FRAME_SIZE   = {0x1652c33d, 0xd6b2, 0x4012, {0xb8, 0x34, 0x72, 0x03, 0x08, 0x49, 0xa3, 0x7d}};
static const GUID trvMF_MT_FRAME_RATE   = {0xc459a2e8, 0x3d2c, 0x4e44, {0xb1, 0x32, 0xfe, 0xe5, 0x15, 0x6c, 0x7b, 0xb0}};
static const GUID trvMF_MT_DEFAULT_STRIDE = {0x644b4e48, 0x1e02, 0x4516, {0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6}};
static const GUID trvMF_LOW_LATENCY     = {0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};
static const GUID trvMFMediaType_Video  = {0x73646976, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID trvMFVideoFormat_H264 = {0x34363248, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID trvMFVideoFormat_NV12 = {0x3231564e, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

typedef HRESULT (WINAPI *PFN_MFStartup)(ULONG, DWORD);
typedef HRESULT (WINAPI *PFN_MFCreateMediaType)(IMFMediaType **);
typedef HRESULT (WINAPI *PFN_MFCreateSample)(IMFSample **);
typedef HRESULT (WINAPI *PFN_MFCreateMemoryBuffer)(DWORD, IMFMediaBuffer **);
typedef HRESULT (WINAPI *PFN_DllGetClassObject)(REFCLSID, REFIID, LPVOID *);

static struct {
    INIT_ONCE                once;
    BOOL                     ok;
    PFN_MFCreateMediaType    CreateMediaType;
    PFN_MFCreateSample       CreateSample;
    PFN_MFCreateMemoryBuffer CreateMemoryBuffer;
    PFN_DllGetClassObject    GetClassObject;
} g_mf = { INIT_ONCE_STATIC_INIT };

static BOOL CALLBACK trvMfLoad(PINIT_ONCE once, PVOID p, PVOID *c)
{
    (void)once; (void)p; (void)c;
    /* Both stay loaded for the life of the process: a decoder can be
     * created again at any time, and unloading code a worker thread of the
     * nested decoder may still run is not worth the bytes. */
    HMODULE mf  = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    HMODULE dec = LoadLibraryExW(L"msmpeg2vdec.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mf || !dec) {
        TR_LOG("video: LoadLibrary mfplat=%p msmpeg2vdec=%p (err %lu)",
               (void *)mf, (void *)dec, GetLastError());
        return TRUE;
    }
    PFN_MFStartup startup = (PFN_MFStartup)GetProcAddress(mf, "MFStartup");
    g_mf.CreateMediaType    = (PFN_MFCreateMediaType)GetProcAddress(mf, "MFCreateMediaType");
    g_mf.CreateSample       = (PFN_MFCreateSample)GetProcAddress(mf, "MFCreateSample");
    g_mf.CreateMemoryBuffer = (PFN_MFCreateMemoryBuffer)GetProcAddress(mf, "MFCreateMemoryBuffer");
    g_mf.GetClassObject     = (PFN_DllGetClassObject)GetProcAddress(dec, "DllGetClassObject");
    if (!startup || !g_mf.CreateMediaType || !g_mf.CreateSample ||
        !g_mf.CreateMemoryBuffer || !g_mf.GetClassObject) {
        TR_LOG("video: mfplat / msmpeg2vdec exports missing");
        return TRUE;
    }
    /* Reference-counted inside mfplat; never shut down (see above). */
    HRESULT hr = startup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        TR_LOG("video: MFStartup hr=0x%08lx", hr);
        return TRUE;
    }
    g_mf.ok = TRUE;
    return TRUE;
}

struct TRV_MFT {
    IMFTransform *pT;
    UINT          OutW, OutH;   /* output frame size (coded, e.g. 1920x1088) */
    UINT          Stride;       /* 0: OutW */
    BOOL          TypeSet;
    UINT64        Inputs, Outputs;
};

static HRESULT trvSetOutputType(TRV_MFT *m)
{
    for (DWORD i = 0;; i++) {
        IMFMediaType *t = NULL;
        HRESULT hr = IMFTransform_GetOutputAvailableType(m->pT, 0, i, &t);
        if (FAILED(hr))
            return hr;
        GUID sub;
        if (SUCCEEDED(IMFMediaType_GetGUID(t, &trvMF_MT_SUBTYPE, &sub)) &&
            IsEqualGUID(&sub, &trvMFVideoFormat_NV12)) {
            hr = IMFTransform_SetOutputType(m->pT, 0, t, 0);
            UINT64 fs = 0;
            UINT32 st = 0;
            IMFMediaType_GetUINT64(t, &trvMF_MT_FRAME_SIZE, &fs);
            if (FAILED(IMFMediaType_GetUINT32(t, &trvMF_MT_DEFAULT_STRIDE, &st)))
                st = 0;
            m->OutW = (UINT)(fs >> 32);
            m->OutH = (UINT)fs;
            m->Stride = (INT32)st > 0 ? st : 0;
            m->TypeSet = SUCCEEDED(hr);
            TR_LOG("video: nested decoder output NV12 %ux%u stride %u hr=0x%08lx",
                   m->OutW, m->OutH, m->Stride, hr);
            IMFMediaType_Release(t);
            return hr;
        }
        IMFMediaType_Release(t);
    }
}

TRV_MFT *trvMftCreate(UINT Width, UINT Height, HRESULT *pHr)
{
    HRESULT hr = E_FAIL;
    TRV_MFT *m = NULL;
    IClassFactory *cf = NULL;
    IMFMediaType *it = NULL;

    InitOnceExecuteOnce(&g_mf.once, trvMfLoad, NULL, NULL);
    if (!g_mf.ok)
        goto out;
    m = (TRV_MFT *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*m));
    if (!m) { hr = E_OUTOFMEMORY; goto out; }

    hr = g_mf.GetClassObject(&trvCLSID_H264Dec, &trvIID_IClassFactory, (void **)&cf);
    if (FAILED(hr)) { TR_LOG("video: DllGetClassObject hr=0x%08lx", hr); goto out; }
    hr = IClassFactory_CreateInstance(cf, NULL, &trvIID_IMFTransform, (void **)&m->pT);
    if (FAILED(hr)) { TR_LOG("video: CreateInstance hr=0x%08lx", hr); goto out; }

    IMFAttributes *at = NULL;
    if (SUCCEEDED(IMFTransform_GetAttributes(m->pT, &at)) && at) {
        IMFAttributes_SetUINT32(at, &trvMF_LOW_LATENCY, TRUE);
        IMFAttributes_Release(at);
    }
    hr = g_mf.CreateMediaType(&it);
    if (FAILED(hr)) goto out;
    IMFMediaType_SetGUID(it, &trvMF_MT_MAJOR_TYPE, &trvMFMediaType_Video);
    IMFMediaType_SetGUID(it, &trvMF_MT_SUBTYPE, &trvMFVideoFormat_H264);
    IMFMediaType_SetUINT64(it, &trvMF_MT_FRAME_SIZE, ((UINT64)Width << 32) | Height);
    IMFMediaType_SetUINT64(it, &trvMF_MT_FRAME_RATE, (30ull << 32) | 1);
    hr = IMFTransform_SetInputType(m->pT, 0, it, 0);
    if (FAILED(hr)) { TR_LOG("video: SetInputType hr=0x%08lx", hr); goto out; }
    hr = trvSetOutputType(m);
    if (FAILED(hr)) { TR_LOG("video: no NV12 output type hr=0x%08lx", hr); goto out; }
    IMFTransform_ProcessMessage(m->pT, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(m->pT, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    hr = S_OK;

out:
    if (it) IMFMediaType_Release(it);
    if (cf) IClassFactory_Release(cf);
    if (FAILED(hr) && m) {
        trvMftDestroy(m);
        m = NULL;
    }
    if (pHr) *pHr = hr;
    return m;
}

void trvMftDestroy(TRV_MFT *m)
{
    if (!m) return;
    if (m->pT) {
        IMFTransform_ProcessMessage(m->pT, MFT_MESSAGE_COMMAND_FLUSH, 0);
        IMFTransform_Release(m->pT);
    }
    TR_LOG("video: nested decoder closed after %llu inputs, %llu outputs",
           (unsigned long long)m->Inputs, (unsigned long long)m->Outputs);
    HeapFree(GetProcessHeap(), 0, m);
}

void trvMftFlush(TRV_MFT *m)
{
    if (m && m->pT)
        IMFTransform_ProcessMessage(m->pT, MFT_MESSAGE_COMMAND_FLUSH, 0);
}

/* Pulls every picture the decoder has ready. */
static void trvDrain(TRV_MFT *m, TRV_MFT_OUTPUT cb, void *ctx)
{
    for (int guard = 0; guard < 64; guard++) {
        MFT_OUTPUT_STREAM_INFO osi;
        memset(&osi, 0, sizeof(osi));
        IMFTransform_GetOutputStreamInfo(m->pT, 0, &osi);
        MFT_OUTPUT_DATA_BUFFER ob;
        memset(&ob, 0, sizeof(ob));
        IMFSample *own = NULL;
        const BOOL provides = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES |
                                              MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        if (!provides) {
            IMFMediaBuffer *b = NULL;
            if (FAILED(g_mf.CreateSample(&own)) ||
                FAILED(g_mf.CreateMemoryBuffer(osi.cbSize, &b))) {
                if (own) IMFSample_Release(own);
                return;
            }
            IMFSample_AddBuffer(own, b);
            IMFMediaBuffer_Release(b);
            ob.pSample = own;
        }
        DWORD status = 0;
        HRESULT hr = IMFTransform_ProcessOutput(m->pT, 0, 1, &ob, &status);
        if (ob.pEvents) IMFCollection_Release(ob.pEvents);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (own) IMFSample_Release(own);
            if (FAILED(trvSetOutputType(m)))
                return;
            continue;
        }
        if (FAILED(hr)) {
            if (own) IMFSample_Release(own);
            else if (ob.pSample) IMFSample_Release(ob.pSample);
            return;   /* MF_E_TRANSFORM_NEED_MORE_INPUT: nothing ready */
        }
        IMFSample *s = ob.pSample;
        LONGLONG t = 0;
        IMFSample_GetSampleTime(s, &t);
        IMFMediaBuffer *cbuf = NULL;
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &cbuf)) && cbuf) {
            BYTE *p = NULL;
            DWORD max = 0, cur = 0;
            if (SUCCEEDED(IMFMediaBuffer_Lock(cbuf, &p, &max, &cur)) && p) {
                const UINT pitch = m->Stride ? m->Stride : m->OutW;
                /* Rows in the buffer: the type's height, unless the buffer
                 * is shorter (then it holds exactly 1.5 * rows). */
                UINT rows = m->OutH;
                if (pitch && (UINT64)pitch * rows * 3 / 2 > cur)
                    rows = (UINT)((UINT64)cur * 2 / 3 / pitch);
                cb(ctx, t, p, pitch, rows, m->OutW, m->OutH);
                IMFMediaBuffer_Unlock(cbuf);
            }
            IMFMediaBuffer_Release(cbuf);
        }
        m->Outputs++;
        IMFSample_Release(s);
    }
}

HRESULT trvMftDecode(TRV_MFT *m, const BYTE *pAu, size_t n, INT64 SampleTime,
                     TRV_MFT_OUTPUT cb, void *ctx)
{
    if (!m || !m->pT || !pAu || !n || n > 0x7fffffff)
        return E_INVALIDARG;
    IMFSample *s = NULL;
    IMFMediaBuffer *b = NULL;
    HRESULT hr = g_mf.CreateSample(&s);
    if (SUCCEEDED(hr)) hr = g_mf.CreateMemoryBuffer((DWORD)n, &b);
    if (SUCCEEDED(hr)) {
        BYTE *p = NULL;
        DWORD max = 0, cur = 0;
        hr = IMFMediaBuffer_Lock(b, &p, &max, &cur);
        if (SUCCEEDED(hr)) {
            memcpy(p, pAu, n);
            IMFMediaBuffer_Unlock(b);
            IMFMediaBuffer_SetCurrentLength(b, (DWORD)n);
            IMFSample_AddBuffer(s, b);
            IMFSample_SetSampleTime(s, SampleTime);
            hr = IMFTransform_ProcessInput(m->pT, 0, s, 0);
            if (hr == MF_E_NOTACCEPTING) {
                trvDrain(m, cb, ctx);
                hr = IMFTransform_ProcessInput(m->pT, 0, s, 0);
            }
            if (SUCCEEDED(hr))
                m->Inputs++;
        }
    }
    if (b) IMFMediaBuffer_Release(b);
    if (s) IMFSample_Release(s);
    trvDrain(m, cb, ctx);
    return hr;
}
