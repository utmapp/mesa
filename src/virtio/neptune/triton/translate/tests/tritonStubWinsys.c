/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * The translation and workaround libraries linked whole against a winsys
 * which supplies their seams (gen/check_symbols.py SEAMS) and nothing else:
 * that it links proves the two need nothing of the Neptune client or of
 * the Neptune winsys.  It is the winsys of a back end it makes up, and
 * asks the libraries what such a winsys would:
 *
 * - the adapter's caps (tritonGetCaps, triton12GetCapsFromHost) from a
 *   snapshot, with no workaround flags (the back end's answers) and with
 *   the flags each Neptune host asks for, whose answers must be those the
 *   driver gave before the keys existed;
 * - the multisample answers of a typeless family's members over a device
 *   which splits the family (an integer target which cannot be
 *   multisampled), with and without lift-msaa-family, and of a typeless
 *   parent the device refuses;
 * - the description of a create (tritonTranslateResourceDesc) and the
 *   fields of an open (tritonResourceCoreInitOpened);
 * - the context lock around the presented resources the device remembers
 *   (tritonMarkWritten, tritonForgetWritten), with a winsys's lock and
 *   with none (pfnContextLock NULL);
 * - CheckCounter of a counter the driver does not expose.
 */

#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "tritonCore12.h"
#include "triton_log.h"
#include "tritonHostCaps.h"
#include "tritonWa.h"

/* The one seam: where a log line goes. */
void
triton_log_raw(const char *line)
{
    (void)line;
}

static int failures;

#define CHECK(cond, ...)                                                     \
    do {                                                                     \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                      \
            printf(__VA_ARGS__);                                             \
            printf("\n");                                                    \
        }                                                                    \
    } while (0)

/* ---------- the caps ---------- */

/* The workaround flags each Neptune host's word maps to
 * (triton_npt_wa_flags), one word per back-end library for both APIs.  The
 * hosts' words (virglrenderer npt_library.c): D3DMetal 0xff, DXMT 0x78,
 * dxvk with vkd3d-proton 0xf8; no host reports
 * VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D11_TIR, every one asks for the
 * coverage patch, so the winsys keeps every one at 11.1
 * (tritonAdapterInfoD3D11Tir). */
#define NPT_EVERY (TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR |               \
                   TRITON_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS |                 \
                   TRITON_WA_STREAM_OUTPUT_GAPS)
#define NPT_D3DMETAL (NPT_EVERY | TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK |      \
                      TRITON_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT |            \
                      TRITON_WA_LINEARIZE_NOPERSPECTIVE_PS_INPUT)
#define NPT_LABELS (TRITON_WA_LIFT_MSAA_FAMILY |                             \
                    TRITON_WA_CONSERVATIVE_RASTER_TIER1_LABEL)
static const struct { const char *host; uint32_t d3d11, d3d12; } k_neptune[] = {
    { "d3dmetal", NPT_D3DMETAL | NPT_LABELS, NPT_D3DMETAL | NPT_LABELS },
    { "dxmt",     NPT_EVERY | TRITON_WA_LIFT_MSAA_FAMILY, 0 /* no D3D12 */ },
    { "dxvk",     NPT_EVERY | NPT_LABELS, NPT_EVERY | NPT_LABELS },
};

static UINT
caps11_pipeline(const struct triton_wa_config *cfg, D3D_FEATURE_LEVEL fl)
{
    struct triton_host_caps11 hc;
    memset(&hc, 0, sizeof(hc));
    hc.probed = TRUE;
    hc.featureLevel = fl;
    D3D11DDI_3DPIPELINESUPPORT_CAPS caps = { 0xdead };
    D3D10_2DDIARG_GETCAPS a = { D3D11DDICAPS_3DPIPELINESUPPORT, NULL, &caps, sizeof(caps) };
    tritonGetCaps(cfg, &hc, &a);
    return caps.Caps;
}

#define PL11(l) D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(l)
static const UINT kTo11_0 = PL11(D3D11DDI_3DPIPELINELEVEL_10_0) |
                            PL11(D3D11DDI_3DPIPELINELEVEL_10_1) |
                            PL11(D3D11DDI_3DPIPELINELEVEL_11_0);
#define kTo11_1 (kTo11_0 | PL11(D3D11_1DDI_3DPIPELINELEVEL_11_1))

static void
test_caps11(void)
{
    struct triton_wa_config cfg;

    /* No flags: the back end's level, capped at 11.1. */
    CHECK(caps11_pipeline(NULL, D3D_FEATURE_LEVEL_11_1) == kTo11_1, "d3d11 none 11_1");
    CHECK(caps11_pipeline(NULL, D3D_FEATURE_LEVEL_12_1) == kTo11_1, "d3d11 none 12_1");
    CHECK(caps11_pipeline(NULL, D3D_FEATURE_LEVEL_11_0) == kTo11_0, "d3d11 none 11_0");
    /* Every Neptune host: 11.1, as before the keys. */
    for (unsigned i = 0; i < ARRAYSIZE(k_neptune); i++) {
        triton_wa_init(&cfg, k_neptune[i].d3d11);
        CHECK(caps11_pipeline(&cfg, D3D_FEATURE_LEVEL_11_1) == kTo11_1,
              "d3d11 %s level", k_neptune[i].host);
    }

    /* The generic answers of the kernel driver's caps: the back end's. */
    struct triton_host_caps11 hc;
    memset(&hc, 0, sizeof(hc));
    hc.have = TRITON_HC11_OPTIONS2 | TRITON_HC11_GPUVA;
    hc.options2.UnifiedMemoryArchitecture = TRUE;
    hc.gpuva.MaxGPUVirtualAddressBitsPerResource = 40;
    D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS mem;
    memset(&mem, 0xff, sizeof(mem));
    D3D10_2DDIARG_GETCAPS a = { D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE, NULL, &mem, sizeof(mem) };
    tritonGetCaps(NULL, &hc, &a);
    CHECK(mem.UMA == TRUE && mem.CacheCoherent == FALSE, "d3d11 memory architecture");
    D3DWDDM2_0DDI_GPUVA_CAPS_DATA va = { 0 };
    D3D10_2DDIARG_GETCAPS b = { D3DWDDM2_0DDICAPS_GPUVA_CAPS, NULL, &va, sizeof(va) };
    tritonGetCaps(NULL, &hc, &b);
    CHECK(va.MaxGPUVirtualAddressBitsPerResource == 40, "d3d11 gpuva");
    /* The driver's threading, whatever the back end's. */
    hc.have |= TRITON_HC11_THREADING;
    hc.threading.DriverConcurrentCreates = TRUE;
    hc.threading.DriverCommandLists = TRUE;
    D3D11DDI_THREADING_CAPS th = { 0xdead };
    D3D10_2DDIARG_GETCAPS c = { D3D11DDICAPS_THREADING, NULL, &th, sizeof(th) };
    tritonGetCaps(NULL, &hc, &c);
    CHECK(th.Caps == 0, "d3d11 threading");
}

static HRESULT
caps12(const struct triton_wa_config *cfg, const struct triton_host_caps12 *hc,
       int type, void *data, UINT size)
{
    D3D12DDIARG_GETCAPS a;
    memset(&a, 0, sizeof(a));
    a.Type = (D3D12DDICAPS_TYPE)type;
    a.pData = data;
    a.DataSize = size;
    return triton12GetCapsFromHost(cfg, hc, &a);
}

static void
test_caps12(void)
{
    struct triton_host_caps12 hc;
    memset(&hc, 0, sizeof(hc));
    hc.probed = TRUE;
    hc.have = TRITON_HC12_OPTIONS | TRITON_HC12_SHADER_MODEL;
    hc.featureLevel = D3D_FEATURE_LEVEL_12_0;
    hc.options.ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED;
    hc.shaderModel.HighestShaderModel = D3D_SHADER_MODEL_6_2;

    /* No flags: the back end's level, tier and models. */
    D3D12DDI_3DPIPELINELEVEL pl = 0;
    caps12(NULL, &hc, D3D12DDICAPS_TYPE_3DPIPELINESUPPORT, &pl, sizeof(pl));
    CHECK(pl == D3D12DDI_3DPIPELINELEVEL_12_0, "d3d12 none level %u", (UINT)pl);
    D3D12DDI_D3D12_OPTIONS_DATA_0003 opt;
    memset(&opt, 0, sizeof(opt));
    caps12(NULL, &hc, D3D12DDICAPS_TYPE_D3D12_OPTIONS, &opt, sizeof(opt));
    CHECK(opt.ConservativeRasterizationTier == D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED,
          "d3d12 none tier");
    UINT n = 0;
    D3D12DDI_D3D12_SHADER_MODELS_DATA_0011 sm = { &n, NULL };
    caps12(NULL, &hc, D3D12DDICAPS_TYPE_0011_SHADER_MODELS, &sm, sizeof(sm));
    CHECK(n == 4, "d3d12 none models %u (5.1, 6.0-6.2)", n);

    /* A Neptune host's snapshot (tritonHostCaps12FromList: 12_1, 6.6 when
     * it publishes no model) with its keys: 12_1, tier 1, up to 6.6, as
     * before the keys. */
    hc.featureLevel = D3D_FEATURE_LEVEL_12_1;
    hc.shaderModel.HighestShaderModel = (D3D_SHADER_MODEL)0x66;
    for (unsigned i = 0; i < ARRAYSIZE(k_neptune); i++) {
        if (!k_neptune[i].d3d12)
            continue;
        struct triton_wa_config cfg;
        triton_wa_init(&cfg, k_neptune[i].d3d12);
        pl = 0;
        caps12(&cfg, &hc, D3D12DDICAPS_TYPE_3DPIPELINESUPPORT, &pl, sizeof(pl));
        CHECK(pl == D3D12DDI_3DPIPELINELEVEL_12_1, "d3d12 %s level", k_neptune[i].host);
        memset(&opt, 0, sizeof(opt));
        caps12(&cfg, &hc, D3D12DDICAPS_TYPE_D3D12_OPTIONS, &opt, sizeof(opt));
        CHECK(opt.ConservativeRasterizationTier == D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_1,
              "d3d12 %s tier", k_neptune[i].host);
        n = 0;
        caps12(&cfg, &hc, D3D12DDICAPS_TYPE_0011_SHADER_MODELS, &sm, sizeof(sm));
        CHECK(n == 8, "d3d12 %s models %u (5.1, 6.0-6.6)", k_neptune[i].host, n);
    }

    /* The label raises the tier to 1 and never lowers a back end's own. */
    struct triton_wa_config label;
    triton_wa_init(&label, TRITON_WA_CONSERVATIVE_RASTER_TIER1_LABEL);
    hc.options.ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_2;
    memset(&opt, 0, sizeof(opt));
    caps12(&label, &hc, D3D12DDICAPS_TYPE_D3D12_OPTIONS, &opt, sizeof(opt));
    CHECK(opt.ConservativeRasterizationTier == D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_2,
          "d3d12 label over tier 2: %u", (UINT)opt.ConservativeRasterizationTier);
    memset(&opt, 0, sizeof(opt));
    caps12(NULL, &hc, D3D12DDICAPS_TYPE_D3D12_OPTIONS, &opt, sizeof(opt));
    CHECK(opt.ConservativeRasterizationTier == D3D12DDI_CONSERVATIVE_RASTERIZATION_TIER_2,
          "d3d12 tier 2 without the label: %u", (UINT)opt.ConservativeRasterizationTier);
}

/* ---------- a device which splits a typeless family ---------- */

/* The family's float member multisamples; its integer members are render
 * targets which cannot be multisampled (as on Metal). */
static BOOL
fake_is_float(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R32G32B32A32_FLOAT || f == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

static BOOL
fake_is_member(DXGI_FORMAT f)
{
    return (f >= DXGI_FORMAT_R32G32B32A32_TYPELESS && f <= DXGI_FORMAT_R32G32B32A32_SINT) ||
           (f >= DXGI_FORMAT_R16G16B16A16_TYPELESS && f <= DXGI_FORMAT_R16G16B16A16_SINT);
}

static HRESULT STDMETHODCALLTYPE
fake_CheckFormatSupport(ID3D11Device5 *This, DXGI_FORMAT f, UINT *pSupport)
{
    (void)This;
    *pSupport = 0;
    if (!fake_is_member(f))
        return E_FAIL;
    if (f == DXGI_FORMAT_R32G32B32A32_TYPELESS || f == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
        *pSupport = D3D11_FORMAT_SUPPORT_TEXTURE2D;
        return S_OK;
    }
    *pSupport = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                (fake_is_float(f) ? D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET : 0);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE
fake_CheckMultisampleQualityLevels(ID3D11Device5 *This, DXGI_FORMAT f, UINT count,
                                   UINT *pLevels)
{
    (void)This;
    *pLevels = (count == 1 || (fake_is_float(f) && count == 4)) ? 1 : 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE
fake_CheckFeatureSupport(ID3D11Device5 *This, D3D11_FEATURE feature, void *pData,
                         UINT size)
{
    (void)This; (void)feature;
    memset(pData, 0, size);
    return S_OK;
}

static UINT
msaa_quality(TRITON_DEVICE_CORE *pD, DXGI_FORMAT f)
{
    D3D10DDI_HDEVICE h = { pD };
    UINT q = 0xdead;
    tritonCheckMultisampleQualityLevels_1_3(h, f, 4, 0, &q);
    return q;
}

static void
test_msaa_family(void)
{
    static ID3D11Device5Vtbl vtbl;
    vtbl.CheckFormatSupport = fake_CheckFormatSupport;
    vtbl.CheckMultisampleQualityLevels = fake_CheckMultisampleQualityLevels;
    vtbl.CheckFeatureSupport = fake_CheckFeatureSupport;
    static ID3D11Device5 dev = { &vtbl };

    /* The answers are kept per format for the process, so each case asks
     * a family of its own. */
    static TRITON_DEVICE_CORE lifted, plain;
    static TRITON_WA_DEVICE wa;
    triton_wa_init(&wa.cfg, TRITON_WA_LIFT_MSAA_FAMILY);
    lifted.pDev = &dev;
    lifted.pWa = &wa;
    plain.pDev = &dev;

    /* lift-msaa-family (every Neptune host's D3D11): the integer member
     * reports the family's quality. */
    CHECK(msaa_quality(&lifted, DXGI_FORMAT_R32G32B32A32_UINT) == 1, "lifted uint");
    CHECK(msaa_quality(&lifted, DXGI_FORMAT_R32G32B32A32_FLOAT) == 1, "lifted float");
    /* Without it each member reports its own; the parent the family's. */
    CHECK(msaa_quality(&plain, DXGI_FORMAT_R16G16B16A16_UINT) == 0, "plain uint");
    CHECK(msaa_quality(&plain, DXGI_FORMAT_R16G16B16A16_FLOAT) == 1, "plain float");
}

/* A back end which refuses CheckFormatSupport of a typeless parent but
 * multisamples its float member. */
static HRESULT STDMETHODCALLTYPE
fake_refuse_parent_support(ID3D11Device5 *This, DXGI_FORMAT f, UINT *pSupport)
{
    (void)This;
    *pSupport = 0;
    if (f == DXGI_FORMAT_R32G32_FLOAT || f == DXGI_FORMAT_R32G32_UINT ||
        f == DXGI_FORMAT_R32G32_SINT) {
        *pSupport = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                    (f == DXGI_FORMAT_R32G32_FLOAT ? D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET : 0);
        return S_OK;
    }
    return E_FAIL;
}

static HRESULT STDMETHODCALLTYPE
fake_refuse_parent_quality(ID3D11Device5 *This, DXGI_FORMAT f, UINT count, UINT *pLevels)
{
    (void)This;
    *pLevels = (count == 1 || (f == DXGI_FORMAT_R32G32_FLOAT && count == 4)) ? 1 : 0;
    return S_OK;
}

void APIENTRY tritonCheckFormatSupport(D3D10DDI_HDEVICE, DXGI_FORMAT, UINT *);

/* The parent reports its family's answers even where the back end refuses
 * the parent itself: the runtime holds it to its members'. */
static void
test_refused_parent(void)
{
    static ID3D11Device5Vtbl vtbl;
    vtbl.CheckFormatSupport = fake_refuse_parent_support;
    vtbl.CheckMultisampleQualityLevels = fake_refuse_parent_quality;
    vtbl.CheckFeatureSupport = fake_CheckFeatureSupport;
    static ID3D11Device5 dev = { &vtbl };
    static TRITON_DEVICE_CORE d;
    d.pDev = &dev;
    D3D10DDI_HDEVICE h = { &d };
    UINT s = 0;
    tritonCheckFormatSupport(h, DXGI_FORMAT_R32G32_TYPELESS, &s);
    CHECK((s & D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET) &&
          (s & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET),
          "refused typeless parent reports its family: 0x%x", s);
}

/* ---------- a create's description ---------- */

static void
test_resource_desc(void)
{
    D3D10DDI_MIPINFO mip = { 64, 32, 1, 64, 32, 1 };
    D3D11DDIARG_CREATERESOURCE a;
    memset(&a, 0, sizeof(a));
    a.pMipInfoList = &mip;
    a.ResourceDimension = D3D10DDIRESOURCE_TEXTURECUBE;
    a.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    a.MipLevels = 1;
    a.ArraySize = 0;
    a.Usage = D3D10_DDI_USAGE_DEFAULT;
    a.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
    TRITON_RESOURCE_DESC d;
    CHECK(SUCCEEDED(tritonTranslateResourceDesc(&a, &d)), "cube desc");
    CHECK(d.Dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && d.Texture2D.ArraySize == 6 &&
          d.Texture2D.Width == 64 && (d.Texture2D.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) &&
          d.Texture2D.BindFlags == D3D11_BIND_SHADER_RESOURCE,
          "cube desc fields");
    D3D11_SUBRESOURCE_DATA *init = (D3D11_SUBRESOURCE_DATA *)1;
    CHECK(SUCCEEDED(tritonBuildInitData(&a, &init)) && init == NULL, "no init data");
    a.ResourceDimension = (D3D10DDIRESOURCE_TYPE)99;
    CHECK(tritonTranslateResourceDesc(&a, &d) == E_INVALIDARG, "bad dimension");
}

/* ---------- an open's fields ---------- */

static void
test_resource_open(void)
{
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = 640;
    td.Height = 480;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    TRITON_RESOURCE_CORE r;
    memset(&r, 0xcc, sizeof(r));
    D3D10DDI_HRTRESOURCE h = { (void *)0x1234 };
    tritonResourceCoreInitOpened(&r, &td, h);
    CHECK(r.hRTResource.handle == (void *)0x1234 && r.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
          r.Width == 640 && r.Height == 480 && r.Depth == 1, "open size and format");
    /* A description's zero counts are ones. */
    CHECK(r.MipLevels == 1 && r.ArraySize == 1 && r.SampleDesc.Count == 1 &&
          r.SampleDesc.Quality == 0, "open counts");
    CHECK(r.BindFlags == (D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_RENDER_TARGET) &&
          r.MiscFlags == D3D11_RESOURCE_MISC_SHARED && r.Usage == D3D10_DDI_USAGE_DEFAULT &&
          r.MapFlags == 0 && r.ByteStride == 0, "open flags");
    CHECK(r.pResource == NULL && r.pViewList == NULL, "open leaves the object to the winsys");
}

/* ---------- counters ---------- */

static HRESULT last_error;

static void APIENTRY
record_error(D3D10DDI_HRTCORELAYER h, HRESULT hr)
{
    (void)h;
    last_error = hr;
}

void APIENTRY tritonCheckCounter(D3D10DDI_HDEVICE, D3D10DDI_QUERY,
                                 D3D10DDI_COUNTER_TYPE *, UINT *, LPSTR,
                                 UINT *, LPSTR, UINT *, LPSTR, UINT *);

/* No counter is exposed, so one asked about is unsupported. */
static void
test_check_counter(void)
{
    static D3D11DDI_CORELAYER_DEVICECALLBACKS cb;
    static TRITON_DEVICE_CORE d;
    cb.pfnSetErrorCb = (PFND3D10DDI_SETERROR_CB)record_error;
    d.pUMCallbacks = &cb;
    D3D10DDI_HDEVICE h = { &d };
    D3D10DDI_COUNTER_TYPE type;
    UINT active = 1, nameLen = 1, unitsLen = 1, descLen = 1;
    last_error = S_OK;
    tritonCheckCounter(h, D3D10DDI_COUNTER_GPU_IDLE, &type, &active,
                       NULL, &nameLen, NULL, &unitsLen, NULL, &descLen);
    CHECK(last_error == DXGI_DDI_ERR_UNSUPPORTED,
          "CheckCounter of an unexposed counter: 0x%08lx", last_error);
    CHECK(active == 0 && nameLen == 0 && unitsLen == 0 && descLen == 0,
          "CheckCounter: outputs cleared");
}

/* ---------- the context lock ---------- */

static int locks, unlocks;

static void
count_lock(TRITON_DEVICE_CORE *pD)
{
    (void)pD;
    locks++;
}

static void
count_unlock(TRITON_DEVICE_CORE *pD)
{
    (void)pD;
    unlocks++;
}

/* A presented resource written and forgotten takes the winsys's lock once
 * each, and none without one; another resource takes none. */
static void
test_context_lock(void)
{
    static TRITON_DEVICE_CORE d;
    static TRITON_RESOURCE_CORE presented, other;
    presented.BindFlags = D3D10_DDI_BIND_PRESENT;
    other.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;

    d.pfnContextLock = count_lock;
    d.pfnContextUnlock = count_unlock;
    tritonMarkWritten(&d, &presented);
    CHECK(locks == 1 && unlocks == 1 && d.cWritten == 1, "mark locks %d/%d written %u",
          locks, unlocks, d.cWritten);
    tritonMarkWritten(&d, &other);
    tritonForgetWritten(&d, &other);
    CHECK(locks == 1 && unlocks == 1 && d.cWritten == 1, "other locks %d/%d", locks, unlocks);
    tritonForgetWritten(&d, &presented);
    CHECK(locks == 2 && unlocks == 2 && d.cWritten == 0, "forget locks %d/%d written %u",
          locks, unlocks, d.cWritten);

    d.pfnContextLock = NULL;
    d.pfnContextUnlock = NULL;
    tritonMarkWritten(&d, &presented);
    CHECK(d.cWritten == 1, "unlocked mark written %u", d.cWritten);
    tritonForgetWritten(&d, &presented);
    CHECK(locks == 2 && unlocks == 2 && d.cWritten == 0, "unlocked forget locks %d/%d",
          locks, unlocks);
}

int
main(void)
{
    test_caps11();
    test_caps12();
    test_msaa_family();
    test_refused_parent();
    test_resource_desc();
    test_resource_open();
    test_context_lock();
    test_check_counter();
    printf("triton-stub-winsys: %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
    return failures ? 1 : 0;
}
