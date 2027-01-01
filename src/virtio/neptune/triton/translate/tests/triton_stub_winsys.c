/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Link translation and workaround code against a minimal winsys. Unresolved
 * references expose dependencies outside the winsys interface.
 */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "triton_core12.h"
#include "triton_log.h"
#include "triton_host_caps.h"
#include "triton_wa.h"

/* Provide the winsys logging hook. */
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

/* Check the per-library flags from virglrenderer npt_library.c for both APIs.
 * D3DMetal uses 0xff, DXMT 0x78 and DXVK with vkd3d-proton 0xf8. All three
 * request the coverage workaround and lack D3D11_TIR, so they advertise
 * feature level 11.1. */
#define NPT_EVERY (TRITON_WA_FILL_PS_INPUT_COVERAGE_UNDER_TIR |               \
                   TRITON_WA_OM_SAMPLE_MASK_WITHOUT_TARGETS |                 \
                   TRITON_WA_STREAM_OUTPUT_GAPS)
#define NPT_D3DMETAL (NPT_EVERY | TRITON_WA_WIDEN_SCALAR_VS_INPUT_MASK |      \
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
    hc.feature_level = fl;
    D3D11DDI_3DPIPELINESUPPORT_CAPS caps = { 0xdead };
    D3D10_2DDIARG_GETCAPS a = { D3D11DDICAPS_3DPIPELINESUPPORT, NULL, &caps, sizeof(caps) };
    triton_get_caps(cfg, &hc, &a);
    return caps.Caps;
}

#define PL11(l) D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(l)
static const UINT levels_to_11_0 = PL11(D3D11DDI_3DPIPELINELEVEL_10_0) |
                                   PL11(D3D11DDI_3DPIPELINELEVEL_10_1) |
                            PL11(D3D11DDI_3DPIPELINELEVEL_11_0);
#define LEVELS_TO_11_1 (levels_to_11_0 | PL11(D3D11_1DDI_3DPIPELINELEVEL_11_1))

static void
test_caps11(void)
{
    struct triton_wa_config cfg;

    /* Without overrides, cap the host feature level at 11.1. */
    CHECK(caps11_pipeline(NULL, D3D_FEATURE_LEVEL_11_1) == LEVELS_TO_11_1, "d3d11 none 11_1");
    CHECK(caps11_pipeline(NULL, D3D_FEATURE_LEVEL_12_1) == LEVELS_TO_11_1, "d3d11 none 12_1");
    CHECK(caps11_pipeline(NULL, D3D_FEATURE_LEVEL_11_0) == levels_to_11_0, "d3d11 none 11_0");
    /* Expect feature level 11.1 for each Neptune backend. */
    for (unsigned i = 0; i < ARRAYSIZE(k_neptune); i++) {
        triton_wa_init(&cfg, k_neptune[i].d3d11);
        CHECK(caps11_pipeline(&cfg, D3D_FEATURE_LEVEL_11_1) == LEVELS_TO_11_1,
              "d3d11 %s level", k_neptune[i].host);
    }

    /* Check the default host-derived capabilities. */
    struct triton_host_caps11 hc;
    memset(&hc, 0, sizeof(hc));
    hc.have = TRITON_HC11_OPTIONS2 | TRITON_HC11_GPUVA;
    hc.options2.UnifiedMemoryArchitecture = TRUE;
    hc.gpuva.MaxGPUVirtualAddressBitsPerResource = 40;
    D3DWDDM2_0DDI_MEMORY_ARCHITECTURE_CAPS mem;
    memset(&mem, 0xff, sizeof(mem));
    D3D10_2DDIARG_GETCAPS a = { D3DWDDM2_0DDICAPS_MEMORY_ARCHITECTURE, NULL, &mem, sizeof(mem) };
    triton_get_caps(NULL, &hc, &a);
    CHECK(mem.UMA == TRUE && mem.CacheCoherent == FALSE, "d3d11 memory architecture");
    D3DWDDM2_0DDI_GPUVA_CAPS_DATA va = { 0 };
    D3D10_2DDIARG_GETCAPS b = { D3DWDDM2_0DDICAPS_GPUVA_CAPS, NULL, &va, sizeof(va) };
    triton_get_caps(NULL, &hc, &b);
    CHECK(va.MaxGPUVirtualAddressBitsPerResource == 40, "d3d11 gpuva");
    /* The driver supplies its own threading guarantees. */
    hc.have |= TRITON_HC11_THREADING;
    hc.threading.DriverConcurrentCreates = TRUE;
    hc.threading.DriverCommandLists = TRUE;
    D3D11DDI_THREADING_CAPS th = { 0xdead };
    D3D10_2DDIARG_GETCAPS c = { D3D11DDICAPS_THREADING, NULL, &th, sizeof(th) };
    triton_get_caps(NULL, &hc, &c);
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
    return triton12_get_caps_from_host(cfg, hc, &a);
}

static void
test_caps12(void)
{
    struct triton_host_caps12 hc;
    memset(&hc, 0, sizeof(hc));
    hc.probed = TRUE;
    hc.have = TRITON_HC12_OPTIONS | TRITON_HC12_SHADER_MODEL;
    hc.feature_level = D3D_FEATURE_LEVEL_12_0;
    hc.options.ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED;
    hc.shader_model.HighestShaderModel = D3D_SHADER_MODEL_6_2;

    /* Preserve the host feature level, tier and shader models when overrides
     * are disabled. */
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

    /* A Neptune host's snapshot (triton_host_caps12_from_list: 12_1, 6.6 when
     * it publishes no model) with its keys: 12_1, tier 1, up to 6.6, as
     * before the keys. */
    hc.feature_level = D3D_FEATURE_LEVEL_12_1;
    hc.shader_model.HighestShaderModel = (D3D_SHADER_MODEL)0x66;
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

    /* The override raises tier zero to tier one and preserves higher tiers.
     */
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

/* Multisample support across a typeless format family */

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
fake_check_format_support(ID3D11Device5 *self, DXGI_FORMAT f, UINT *support)
{
    (void)self;
    *support = 0;
    if (!fake_is_member(f))
        return E_FAIL;
    if (f == DXGI_FORMAT_R32G32B32A32_TYPELESS || f == DXGI_FORMAT_R16G16B16A16_TYPELESS) {
        *support = D3D11_FORMAT_SUPPORT_TEXTURE2D;
        return S_OK;
    }
    *support = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET |
               (fake_is_float(f) ? D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET : 0);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE
fake_check_multisample_quality_levels(ID3D11Device5 *self, DXGI_FORMAT f, UINT count,
                                      UINT *levels)
{
    (void)self;
    *levels = (count == 1 || (fake_is_float(f) && count == 4)) ? 1 : 0;
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE
fake_check_feature_support(ID3D11Device5 *self, D3D11_FEATURE feature, void *data,
                           UINT size)
{
    (void)self; (void)feature;
    memset(data, 0, size);
    return S_OK;
}

static UINT
msaa_quality(TRITON_DEVICE_CORE *dev, DXGI_FORMAT f)
{
    D3D10DDI_HDEVICE h = { dev };
    UINT q = 0xdead;
    triton_check_multisample_quality_levels(h, f, 4, 0, &q);
    return q;
}

static void
test_msaa_family(void)
{
    static ID3D11Device5Vtbl vtbl;
    vtbl.CheckFormatSupport = fake_check_format_support;
    vtbl.CheckMultisampleQualityLevels = fake_check_multisample_quality_levels;
    vtbl.CheckFeatureSupport = fake_check_feature_support;
    static ID3D11Device5 dev = { &vtbl };

    /* Use a separate family per case because the process caches format
     * queries. */
    static TRITON_DEVICE_CORE lifted, plain;
    triton_wa_init(&lifted.wa, TRITON_WA_LIFT_MSAA_FAMILY);
    lifted.device = &dev;
    plain.device = &dev;

    /* lift-msaa-family (every Neptune host's D3D11): the integer member
     * reports the family's quality. */
    CHECK(msaa_quality(&lifted, DXGI_FORMAT_R32G32B32A32_UINT) == 1, "lifted uint");
    CHECK(msaa_quality(&lifted, DXGI_FORMAT_R32G32B32A32_FLOAT) == 1, "lifted float");
    /* Without the workaround, each member reports its own levels and the
     * parent reports the family levels. */
    CHECK(msaa_quality(&plain, DXGI_FORMAT_R16G16B16A16_UINT) == 0, "plain uint");
    CHECK(msaa_quality(&plain, DXGI_FORMAT_R16G16B16A16_FLOAT) == 1, "plain float");
}

/* A back end which refuses CheckFormatSupport of a typeless parent but
 * multisamples its float member. */
static HRESULT STDMETHODCALLTYPE
fake_refuse_parent_support(ID3D11Device5 *self, DXGI_FORMAT f, UINT *support)
{
    (void)self;
    *support = 0;
    if (f == DXGI_FORMAT_R32G32_FLOAT || f == DXGI_FORMAT_R32G32_UINT ||
        f == DXGI_FORMAT_R32G32_SINT) {
        *support = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                   (f == DXGI_FORMAT_R32G32_FLOAT ? D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET : 0);
        return S_OK;
    }
    return E_FAIL;
}

static HRESULT STDMETHODCALLTYPE
fake_refuse_parent_quality(ID3D11Device5 *self, DXGI_FORMAT f, UINT count, UINT *levels)
{
    (void)self;
    *levels = (count == 1 || (f == DXGI_FORMAT_R32G32_FLOAT && count == 4)) ? 1 : 0;
    return S_OK;
}

void APIENTRY triton_check_format_support(D3D10DDI_HDEVICE, DXGI_FORMAT, UINT *);

/* Derive the parent's capabilities from the family even if the host rejects
 * the parent format. */
static void
test_refused_parent(void)
{
    static ID3D11Device5Vtbl vtbl;
    vtbl.CheckFormatSupport = fake_refuse_parent_support;
    vtbl.CheckMultisampleQualityLevels = fake_refuse_parent_quality;
    vtbl.CheckFeatureSupport = fake_check_feature_support;
    static ID3D11Device5 dev = { &vtbl };
    static TRITON_DEVICE_CORE d;
    d.device = &dev;
    D3D10DDI_HDEVICE h = { &d };
    UINT s = 0;
    triton_check_format_support(h, DXGI_FORMAT_R32G32_TYPELESS, &s);
    CHECK((s & D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET) &&
          (s & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET),
          "refused typeless parent reports its family: 0x%x", s);
}

/* Resource creation parameters */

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
    CHECK(SUCCEEDED(triton_translate_resource_desc(&a, &d)), "cube desc");
    CHECK(d.dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && d.texture2d.ArraySize == 6 &&
          d.texture2d.Width == 64 && (d.texture2d.MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) &&
          d.texture2d.BindFlags == D3D11_BIND_SHADER_RESOURCE,
          "cube desc fields");
    D3D11_SUBRESOURCE_DATA *init = (D3D11_SUBRESOURCE_DATA *)1;
    CHECK(SUCCEEDED(triton_build_init_data(&a, &init)) && init == NULL, "no init data");
    a.ResourceDimension = (D3D10DDIRESOURCE_TYPE)99;
    CHECK(triton_translate_resource_desc(&a, &d) == E_INVALIDARG, "bad dimension");
}

/* Opened resource fields */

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
    triton_resource_core_init_opened(&r, &td, h);
    CHECK(r.rt_resource.handle == (void *)0x1234 && r.format == DXGI_FORMAT_B8G8R8A8_UNORM &&
          r.width == 640 && r.height == 480 && r.depth == 1, "open size and format");
    /* Interpret zero counts as one. */
    CHECK(r.mip_levels == 1 && r.array_size == 1 && r.sample_desc.Count == 1 &&
          r.sample_desc.Quality == 0, "open counts");
    CHECK(r.bind_flags == (D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_RENDER_TARGET) &&
          r.misc_flags == D3D11_RESOURCE_MISC_SHARED && r.usage == D3D10_DDI_USAGE_DEFAULT &&
          r.map_flags == 0 && r.byte_stride == 0, "open flags");
    CHECK(r.resource == NULL && list_is_empty(&r.views), "open leaves the object to the winsys");
}

/* Blit to a destination without render target support */

/* Fake device objects used by the blit callbacks. */
struct fake_obj {
    const IUnknownVtbl *lpVtbl;
    const void *of;               /* the resource a view is of */
    D3D11_TEXTURE2D_DESC desc;    /* a texture's */
};

static HRESULT STDMETHODCALLTYPE
fake_query_interface(IUnknown *self, REFIID riid, void **ppv)
{
    (void)self; (void)riid;
    *ppv = NULL;
    return E_NOINTERFACE;
}

static int live_objs;

static ULONG STDMETHODCALLTYPE fake_add_ref(IUnknown *self) { (void)self; return 2; }

/* Count releases but retain the texture so the test can inspect its
 * description after the blit. */
static ULONG STDMETHODCALLTYPE
fake_release(IUnknown *self)
{
    (void)self;
    live_objs--;
    return 0;
}

static const IUnknownVtbl k_fake_unknown = { fake_query_interface, fake_add_ref, fake_release };

static struct fake_obj *
fake_new(const void *of)
{
    struct fake_obj *o = calloc(1, sizeof(*o));
    o->lpVtbl = &k_fake_unknown;
    o->of = of;
    live_objs++;
    return o;
}

/* Record calls to the device and context. */
static struct {
    struct fake_obj *texture;     /* the last CreateTexture2D's */
    const void *rtv_of;
    D3D11_VIEWPORT vp;
    int draws;
    int copies;
    ID3D11Resource *copy_dst, *copy_src;
    UINT copy_sub, copy_x, copy_y;
} blt;

static HRESULT STDMETHODCALLTYPE
fake_create_shader_resource_view(ID3D11Device5 *self, ID3D11Resource *res,
                                 const D3D11_SHADER_RESOURCE_VIEW_DESC *desc,
                                 ID3D11ShaderResourceView **out)
{
    (void)self; (void)desc;
    *out = (ID3D11ShaderResourceView *)fake_new(res);
    return S_OK;
}

/* A render target view only of a resource made to be one: the fake
 * textures are, the test's destination is not. */
static HRESULT STDMETHODCALLTYPE
fake_create_render_target_view(ID3D11Device5 *self, ID3D11Resource *res,
                               const D3D11_RENDER_TARGET_VIEW_DESC *desc,
                               ID3D11RenderTargetView **out)
{
    (void)self; (void)desc;
    *out = NULL;
    if (!blt.texture || res != (ID3D11Resource *)blt.texture ||
        !(blt.texture->desc.BindFlags & D3D11_BIND_RENDER_TARGET))
        return E_INVALIDARG;
    blt.rtv_of = res;
    *out = (ID3D11RenderTargetView *)fake_new(res);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE
fake_create_texture2d(ID3D11Device5 *self, const D3D11_TEXTURE2D_DESC *desc,
                      const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
    (void)self; (void)init;
    blt.texture = fake_new(NULL);
    blt.texture->desc = *desc;
    *out = (ID3D11Texture2D *)blt.texture;
    return S_OK;
}

static void STDMETHODCALLTYPE
fake_rs_set_viewports(ID3D11DeviceContext4 *self, UINT n, const D3D11_VIEWPORT *vp)
{
    (void)self;
    if (n)
        blt.vp = vp[0];
}

static void STDMETHODCALLTYPE
fake_draw(ID3D11DeviceContext4 *self, UINT count, UINT start)
{
    (void)self; (void)count; (void)start;
    blt.draws++;
}

static void STDMETHODCALLTYPE
fake_copy_subresource_region(ID3D11DeviceContext4 *self, ID3D11Resource *dst, UINT sub,
                             UINT x, UINT y, UINT z, ID3D11Resource *src, UINT src_sub,
                             const D3D11_BOX *box)
{
    (void)self; (void)z; (void)src_sub; (void)box;
    blt.copies++;
    blt.copy_dst = dst;
    blt.copy_src = src;
    blt.copy_sub = sub;
    blt.copy_x = x;
    blt.copy_y = y;
}

/* Track the blit's state changes and the runtime's restoration of application
 * state. */
static void STDMETHODCALLTYPE ctx_nop_ul(ID3D11DeviceContext4 *c, ID3D11Resource *r, UINT s,
                                         const D3D11_BOX *b, const void *d, UINT p, UINT dp)
{ (void)c; (void)r; (void)s; (void)b; (void)d; (void)p; (void)dp; }
static void STDMETHODCALLTYPE ctx_nop_om(ID3D11DeviceContext4 *c, UINT n,
                                         ID3D11RenderTargetView *const *v, ID3D11DepthStencilView *d)
{ (void)c; (void)n; (void)v; (void)d; }
static void STDMETHODCALLTYPE ctx_nop_blend(ID3D11DeviceContext4 *c, ID3D11BlendState *b,
                                            const FLOAT f[4], UINT m)
{ (void)c; (void)b; (void)f; (void)m; }
static void STDMETHODCALLTYPE ctx_nop_ds(ID3D11DeviceContext4 *c, ID3D11DepthStencilState *s, UINT r)
{ (void)c; (void)s; (void)r; }
static void STDMETHODCALLTYPE ctx_nop_rs(ID3D11DeviceContext4 *c, ID3D11RasterizerState *s)
{ (void)c; (void)s; }
static void STDMETHODCALLTYPE ctx_nop_il(ID3D11DeviceContext4 *c, ID3D11InputLayout *l)
{ (void)c; (void)l; }
static void STDMETHODCALLTYPE ctx_nop_topo(ID3D11DeviceContext4 *c, D3D11_PRIMITIVE_TOPOLOGY t)
{ (void)c; (void)t; }
#define CTX_NOP_SHADER(T)                                                     \
    static void STDMETHODCALLTYPE ctx_nop_##T(ID3D11DeviceContext4 *c, ID3D11##T *s, \
                                             ID3D11ClassInstance *const *ci, UINT n) \
    { (void)c; (void)s; (void)ci; (void)n; }
CTX_NOP_SHADER(VertexShader)
CTX_NOP_SHADER(PixelShader)
CTX_NOP_SHADER(GeometryShader)
CTX_NOP_SHADER(HullShader)
CTX_NOP_SHADER(DomainShader)
static void STDMETHODCALLTYPE ctx_nop_srv(ID3D11DeviceContext4 *c, UINT a, UINT n,
                                          ID3D11ShaderResourceView *const *v)
{ (void)c; (void)a; (void)n; (void)v; }
static void STDMETHODCALLTYPE ctx_nop_smp(ID3D11DeviceContext4 *c, UINT a, UINT n,
                                          ID3D11SamplerState *const *v)
{ (void)c; (void)a; (void)n; (void)v; }
static void STDMETHODCALLTYPE ctx_nop_cb(ID3D11DeviceContext4 *c, UINT a, UINT n,
                                         ID3D11Buffer *const *v)
{ (void)c; (void)a; (void)n; (void)v; }
static void APIENTRY rt_state(D3D10DDI_HRTCORELAYER h) { (void)h; }
static void APIENTRY rt_state_range(D3D10DDI_HRTCORELAYER h, UINT a, UINT n)
{ (void)h; (void)a; (void)n; }

/* Only block-compressed formats lack render target support on this device. */
static HRESULT STDMETHODCALLTYPE
fake_blt_format_support(ID3D11Device5 *self, DXGI_FORMAT f, UINT *support)
{
    (void)self;
    *support = D3D11_FORMAT_SUPPORT_TEXTURE2D |
               (f >= DXGI_FORMAT_BC1_TYPELESS && f <= DXGI_FORMAT_BC1_UNORM_SRGB
                    ? 0 : D3D11_FORMAT_SUPPORT_RENDER_TARGET);
    return S_OK;
}

static HRESULT
blt_into(DXGI_FORMAT dst_format, DXGI_FORMAT src_format, bool presentable,
         DXGI_FORMAT *tmp_format)
{
    static ID3D11Device5Vtbl dv;
    static ID3D11DeviceContext4Vtbl cv;
    static ID3D11Device5 dev = { &dv };
    static ID3D11DeviceContext4 ctx = { &cv };
    static D3D11DDI_CORELAYER_DEVICECALLBACKS cb;
    dv.CreateShaderResourceView = fake_create_shader_resource_view;
    dv.CreateRenderTargetView = fake_create_render_target_view;
    dv.CreateTexture2D = fake_create_texture2d;
    dv.CheckFormatSupport = fake_blt_format_support;
    cv.UpdateSubresource = ctx_nop_ul;
    cv.OMSetRenderTargets = ctx_nop_om;
    cv.OMSetBlendState = ctx_nop_blend;
    cv.OMSetDepthStencilState = ctx_nop_ds;
    cv.RSSetState = ctx_nop_rs;
    cv.RSSetViewports = fake_rs_set_viewports;
    cv.IASetInputLayout = ctx_nop_il;
    cv.IASetPrimitiveTopology = ctx_nop_topo;
    cv.VSSetShader = ctx_nop_VertexShader;
    cv.PSSetShader = ctx_nop_PixelShader;
    cv.GSSetShader = ctx_nop_GeometryShader;
    cv.HSSetShader = ctx_nop_HullShader;
    cv.DSSetShader = ctx_nop_DomainShader;
    cv.PSSetShaderResources = ctx_nop_srv;
    cv.PSSetSamplers = ctx_nop_smp;
    cv.PSSetConstantBuffers = ctx_nop_cb;
    cv.Draw = fake_draw;
    cv.CopySubresourceRegion = fake_copy_subresource_region;
    cb.pfnStateOmRenderTargetsCb = (PFND3D10DDI_STATE_OM_RENDERTARGETS_CB)rt_state;
    cb.pfnStateOmBlendStateCb = (PFND3D10DDI_STATE_OM_BLENDSTATE_CB)rt_state;
    cb.pfnStateOmDepthStateCb = (PFND3D10DDI_STATE_OM_DEPTHSTATE_CB)rt_state;
    cb.pfnStateRsRastStateCb = (PFND3D10DDI_STATE_RS_RASTSTATE_CB)rt_state;
    cb.pfnStateRsViewportsCb = (PFND3D10DDI_STATE_RS_VIEWPORTS_CB)rt_state;
    cb.pfnStateIaInputLayoutCb = (PFND3D10DDI_STATE_IA_INPUTLAYOUT_CB)rt_state;
    cb.pfnStateIaPrimitiveTopologyCb = (PFND3D10DDI_STATE_IA_PRIMITIVE_TOPOLOGY_CB)rt_state;
    cb.pfnStateVsShaderCb = (PFND3D10DDI_STATE_VS_SHADER_CB)rt_state;
    cb.pfnStatePsShaderCb = (PFND3D10DDI_STATE_PS_SHADER_CB)rt_state;
    cb.pfnStateGsShaderCb = (PFND3D10DDI_STATE_GS_SHADER_CB)rt_state;
    cb.pfnStateHsShaderCb = (PFND3D11DDI_STATE_HS_SHADER_CB)rt_state;
    cb.pfnStateDsShaderCb = (PFND3D11DDI_STATE_DS_SHADER_CB)rt_state;
    cb.pfnStatePsSrvCb = (PFND3D10DDI_STATE_PS_SRV_CB)rt_state_range;
    cb.pfnStatePsSamplerCb = (PFND3D10DDI_STATE_PS_SAMPLER_CB)rt_state_range;
    cb.pfnStatePsConstBufCb = (PFND3D10DDI_STATE_PS_CONSTBUF_CB)rt_state_range;

    /* Reuse the initialized test fixture. */
    static int rig;
    static TRITON_DEVICE_CORE d;
    d.device = &dev;
    d.context = &ctx;
    d.um_callbacks = &cb;
    d.blit_vs = (ID3D11VertexShader *)&rig;
    d.blit_ps = (ID3D11PixelShader *)&rig;
    d.blit_sampler = (ID3D11SamplerState *)&rig;
    d.blit_cb = (ID3D11Buffer *)&rig;

    static int dst_obj, src_obj;
    TRITON_RESOURCE_CORE dst, src;
    memset(&dst, 0, sizeof(dst));
    memset(&src, 0, sizeof(src));
    dst.format = dst.host_format = dst_format;
    dst.width = 64;
    dst.height = 64;
    dst.mip_levels = dst.array_size = dst.sample_desc.Count = 1;
    dst.bind_flags = D3D10_DDI_BIND_SHADER_RESOURCE;
    dst.resource = (ID3D11Resource *)&dst_obj;
    src = dst;
    src.format = src.host_format = src_format;
    dst.host_render_target = presentable;
    src.resource = (ID3D11Resource *)&src_obj;
    src.bind_flags = D3D10_DDI_BIND_SHADER_RESOURCE;

    memset(&blt, 0, sizeof(blt));
    const RECT dst_rect = { 8, 8, 40, 24 }, src_rect = { 0, 0, 64, 64 };
    HRESULT hr = triton_blt_stretch(&d, &dst, 0, &dst_rect, &src, 0, &src_rect, 0);
    *tmp_format = blt.texture ? blt.texture->desc.Format : DXGI_FORMAT_UNKNOWN;
    if (SUCCEEDED(hr)) {
        CHECK(blt.texture && blt.texture->desc.Width == 32 && blt.texture->desc.Height == 16 &&
              blt.texture->desc.BindFlags == D3D11_BIND_RENDER_TARGET &&
              blt.texture->desc.SampleDesc.Count == 1, "blt: a render target the rect's size");
        CHECK(blt.rtv_of == (const void *)blt.texture, "blt: drawn into it");
        CHECK(blt.draws == 1 && blt.vp.TopLeftX == 0.0f && blt.vp.TopLeftY == 0.0f &&
              blt.vp.Width == 32.0f && blt.vp.Height == 16.0f, "blt: its viewport");
        CHECK(blt.copies == 1 && blt.copy_dst == dst.resource &&
              blt.copy_src == (ID3D11Resource *)blt.texture && blt.copy_sub == 0 &&
              blt.copy_x == 8 && blt.copy_y == 8, "blt: copied to the rect");
    }
    CHECK(live_objs == 0, "blt: %d objects left", live_objs);
    return hr;
}

static void
test_blt_to_no_render_target(void)
{
    DXGI_FORMAT f;
    HRESULT hr = blt_into(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, false, &f);
    CHECK(SUCCEEDED(hr), "blit to a non-renderable destination failed (0x%08lx)", hr);
    CHECK(f == DXGI_FORMAT_R8G8B8A8_UNORM, "blt: in its format (%d)", (int)f);
    /* Write through the sRGB view of the UNORM destination to preserve the
     * original bytes across the copy. */
    hr = blt_into(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, false, &f);
    CHECK(SUCCEEDED(hr) && f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
          "blt of sRGB content: 0x%08lx format %d", hr, (int)f);
    /* Try a view of the presentable destination first. Fall back to an
     * intermediate render target if view creation fails. */
    hr = blt_into(DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
                  true, &f);
    CHECK(SUCCEEDED(hr) && f == DXGI_FORMAT_R8G8B8A8_UNORM,
          "blt to a presentable destination whose view fails: 0x%08lx", hr);
    /* A typeless format requires a typed view even when its family supports
     * rendering. */
    hr = blt_into(DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM, false, &f);
    CHECK(hr == E_INVALIDARG && f == DXGI_FORMAT_UNKNOWN,
          "blt to a typeless destination: 0x%08lx, texture %d", hr, (int)f);
    /* Skip formats the device cannot render to. */
    hr = blt_into(DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, false, &f);
    CHECK(hr == E_INVALIDARG && f == DXGI_FORMAT_UNKNOWN,
          "blt to a block-compressed destination: 0x%08lx, texture %d", hr, (int)f);
}

/* ---------- counters ---------- */

static HRESULT last_error;

static void APIENTRY
record_error(D3D10DDI_HRTCORELAYER h, HRESULT hr)
{
    (void)h;
    last_error = hr;
}

void APIENTRY triton_check_counter(D3D10DDI_HDEVICE, D3D10DDI_QUERY,
                                   D3D10DDI_COUNTER_TYPE *, UINT *, LPSTR,
                                   UINT *, LPSTR, UINT *, LPSTR, UINT *);

/* With no exposed counters, every counter query should report unsupported. */
static void
test_check_counter(void)
{
    static D3D11DDI_CORELAYER_DEVICECALLBACKS cb;
    static TRITON_DEVICE_CORE d;
    cb.pfnSetErrorCb = (PFND3D10DDI_SETERROR_CB)record_error;
    d.um_callbacks = &cb;
    D3D10DDI_HDEVICE h = { &d };
    D3D10DDI_COUNTER_TYPE type;
    UINT active = 1, name_len = 1, units_len = 1, desc_len = 1;
    last_error = S_OK;
    triton_check_counter(h, D3D10DDI_COUNTER_GPU_IDLE, &type, &active,
                         NULL, &name_len, NULL, &units_len, NULL, &desc_len);
    CHECK(last_error == DXGI_DDI_ERR_UNSUPPORTED,
          "CheckCounter of an unexposed counter: 0x%08lx", last_error);
    CHECK(active == 0 && name_len == 0 && units_len == 0 && desc_len == 0,
          "CheckCounter: outputs cleared");
}

/* Draw state after applying workarounds */

static void
test_draw_state(void)
{
    static TRITON_DEVICE_CORE plain, host;
    triton_wa_init(&host.wa, NPT_EVERY);
    TRITON_DEVICE_CORE *devs[] = { &plain, &host };
    for (int i = 0; i < 2; i++) {
        TRITON_DEVICE_CORE *dev = devs[i];
        uint32_t c;
        dev->state.sample_mask = 0x6;
        CHECK(triton_wa_sample_mask(dev) == (i ? UINT_MAX : 0x6), "no targets: mask 0x%x", triton_wa_sample_mask(dev));
        dev->state.has_targets = true;
        CHECK(triton_wa_sample_mask(dev) == 0x6, "targets: mask 0x%x", triton_wa_sample_mask(dev));
        CHECK(!triton_wa_fixed_coverage(dev, &c), "no forced samples: coverage");
        dev->state.forced_sample_count = 4;
        CHECK(triton_wa_fixed_coverage(dev, &c) == !!i && (!i || c == 0x6), "4 forced: coverage 0x%x", c);
        CHECK(triton_wa_sample_mask(dev) == (i ? UINT_MAX : 0x6), "4 forced: mask 0x%x", triton_wa_sample_mask(dev));
        dev->state.sample_mask = 0x60;
        CHECK(triton_wa_sample_mask(dev) == (i ? 0 : 0x60), "4 forced, none in the mask: 0x%x", triton_wa_sample_mask(dev));
        CHECK(triton_wa_fixed_coverage(dev, &c) == !!i && (!i || c == 0), "4 forced, none in the mask: coverage 0x%x", c);
        dev->state.has_targets = false;
        CHECK(!triton_wa_fixed_coverage(dev, &c), "UAV only: coverage");
    }
}

/* Writes to presentable resources */

static void
test_written(void)
{
    static TRITON_DEVICE_CORE d;
    static TRITON_RESOURCE_CORE presented, other;
    presented.bind_flags = D3D10_DDI_BIND_PRESENT;
    other.bind_flags = D3D10_DDI_BIND_SHADER_RESOURCE;

    triton_mark_written(&d, &presented);
    triton_mark_written(&d, &presented);
    CHECK(d.written_count == 1, "presented resource written twice: %u", d.written_count);
    triton_mark_written(&d, &other);
    triton_forget_written(&d, &other);
    CHECK(d.written_count == 1, "another resource: %u", d.written_count);
    triton_forget_written(&d, &presented);
    CHECK(d.written_count == 0, "forgotten: %u", d.written_count);
}

/* DXGI entry points with a stub winsys */

static struct {
    int flush, sync, present, rotate, views, released, rebinds, amortized;
    TRITON_RESOURCE_CORE *src, *dst;
    void *context;
} ws;

static void
ws_flush(TRITON_DEVICE_CORE *dev)
{
    ws.flush++;
    dev->written_count = 0;
}

static HRESULT
ws_sync(TRITON_DEVICE_CORE *dev)
{
    (void)dev;
    ws.sync++;
    return S_OK;
}

static HRESULT
ws_present(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *src, TRITON_RESOURCE_CORE *dst,
           void *dxgi_context)
{
    (void)dev;
    ws.present++;
    ws.src = src;
    ws.dst = dst;
    ws.context = dxgi_context;
    return ws.present == 2 ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
}

static void
ws_rotate_resources(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *const *res, UINT count)
{
    (void)dev; (void)res;
    ws.rotate += count;
}

static ULONG STDMETHODCALLTYPE
ws_view_release(ID3D11RenderTargetView1 *self)
{
    (void)self;
    ws.released++;
    return 0;
}

static ID3D11RenderTargetView1Vtbl ws_view_vtbl = { .Release = ws_view_release };
static ID3D11RenderTargetView1 ws_view = { &ws_view_vtbl };
static ID3D11Resource *ws_view_of;

static HRESULT STDMETHODCALLTYPE
ws_create_rtv(ID3D11Device5 *self, ID3D11Resource *res,
              const D3D11_RENDER_TARGET_VIEW_DESC1 *desc, ID3D11RenderTargetView1 **out)
{
    (void)self;
    CHECK(desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM, "the view's description is kept");
    ws.views++;
    ws_view_of = res;
    *out = &ws_view;
    return S_OK;
}

static void APIENTRY
ws_rebind(D3D10DDI_HRTCORELAYER h)
{
    (void)h;
    ws.rebinds++;
}

static void APIENTRY
ws_rebind_range(D3D10DDI_HRTCORELAYER h, UINT first, UINT count)
{
    (void)h; (void)first; (void)count;
    ws.rebinds++;
}

static void APIENTRY
ws_amortize(D3D10DDI_HRTCORELAYER h)
{
    (void)h;
    ws.amortized++;
}

static void
test_winsys(void)
{
    static const TRITON_WINSYS winsys = {
        .flush = ws_flush,
        .sync = ws_sync,
        .present = ws_present,
        .rotate_resources = ws_rotate_resources,
    };
    static ID3D11Device5Vtbl dv;
    static ID3D11Device5 host = { &dv };
    static D3D11DDI_CORELAYER_DEVICECALLBACKS cb;
    static TRITON_DEVICE_CORE dev;
    dv.CreateRenderTargetView1 = ws_create_rtv;
    cb.pfnStateVsSrvCb = (PFND3D10DDI_STATE_VS_SRV_CB)ws_rebind_range;
    cb.pfnStateGsSrvCb = (PFND3D10DDI_STATE_GS_SRV_CB)ws_rebind_range;
    cb.pfnStatePsSrvCb = (PFND3D10DDI_STATE_PS_SRV_CB)ws_rebind_range;
    cb.pfnStateHsSrvCb = (PFND3D11DDI_STATE_HS_SRV_CB)ws_rebind_range;
    cb.pfnStateDsSrvCb = (PFND3D11DDI_STATE_DS_SRV_CB)ws_rebind_range;
    cb.pfnStateCsSrvCb = (PFND3D11DDI_STATE_CS_SRV_CB)ws_rebind_range;
    cb.pfnStateCsUavCb = (PFND3D11DDI_STATE_CS_UAV_CB)ws_rebind_range;
    cb.pfnStateOmRenderTargetsCb = (PFND3D10DDI_STATE_OM_RENDERTARGETS_CB)ws_rebind;
    cb.pfnPerformAmortizedProcessingCb =
        (PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB)ws_amortize;
    dev.device = &host;
    dev.um_callbacks = &cb;
    dev.winsys = &winsys;

    /* Exceed the per-submission allocation limit by one. */
    static TRITON_RESOURCE_CORE many[TRITON_WRITTEN_MAX + 1];
    for (UINT i = 0; i < ARRAY_SIZE(many); i++) {
        many[i].bind_flags = D3D10_DDI_BIND_PRESENT;
        triton_mark_written(&dev, &many[i]);
    }
    CHECK(ws.flush == 1 && dev.written_count == 1 && dev.written[0] == &many[TRITON_WRITTEN_MAX],
          "a full list is submitted: %d flushes, %u left", ws.flush, dev.written_count);
    dev.written_count = 0;

    DXGI1_6_1_DDI_BASE_FUNCTIONS dxgi;
    memset(&dxgi, 0, sizeof(dxgi));
    D3D10DDIARG_CREATEDEVICE args;
    memset(&args, 0, sizeof(args));
    args.Interface = D3DWDDM2_2_DDI_INTERFACE_VERSION;
    args.Version = D3DWDDM2_2_DDI_BUILD_VERSION << 16;
    args.DXGIBaseDDI.pDXGIDDIBaseFunctions6_1 = &dxgi;
    triton_install_dxgi_funcs(&args);
    CHECK(dxgi.pfnPresent && dxgi.pfnPresent1 && dxgi.pfnBlt1 && dxgi.pfnRotateResourceIdentities &&
          !dxgi.pfnPresentMultiplaneOverlay1, "the DXGI table");
    if (!dxgi.pfnRotateResourceIdentities || !dxgi.pfnPresent)
        return;

    /* Three buffers, the first a primary, with a view of the second. */
    static TRITON_RESOURCE_CORE buf[3];
    static int storage[3];
    DXGI_DDI_HRESOURCE handles[3];
    for (UINT i = 0; i < 3; i++) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof(td));
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        const D3D10DDI_HRTRESOURCE h = { (void *)(uintptr_t)(i + 1) };
        triton_resource_core_init_opened(&buf[i], &td, h);
        buf[i].resource = (ID3D11Resource *)&storage[i];
        handles[i] = (DXGI_DDI_HRESOURCE)(uintptr_t)&buf[i];
    }
    buf[0].host_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    buf[0].host_render_target = true;
    static TRITON_VIEW view;
    view.resource = &buf[1];
    view.kind = TRITON_VIEW_RTV;
    view.rtv = &ws_view;
    view.desc.rtv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    list_add(&view.link, &buf[1].views);

    DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES rot;
    memset(&rot, 0, sizeof(rot));
    rot.hDevice = (DXGI_DDI_HDEVICE)(uintptr_t)&dev;
    rot.pResources = handles;
    rot.Resources = 3;
    CHECK(dxgi.pfnRotateResourceIdentities(&rot) == S_OK, "rotate");
    for (UINT i = 0; i < 3; i++)
        CHECK(buf[i].resource == (ID3D11Resource *)&storage[(i + 1) % 3] &&
              buf[i].rt_resource.handle == (void *)(uintptr_t)(i + 1) &&
              buf[i].host_render_target == (i == 2) &&
              buf[i].host_format == (i == 2 ? DXGI_FORMAT_B8G8R8A8_UNORM
                                            : DXGI_FORMAT_B8G8R8A8_UNORM_SRGB),
              "buffer %u has the next one's storage and its own identity", i);
    CHECK(ws.rotate == 3 && ws.views == 1 && ws.released == 1 &&
          ws_view_of == (ID3D11Resource *)&storage[2] && view.rtv == &ws_view,
          "the view is made anew: %d made, %d released", ws.views, ws.released);
    CHECK(ws.rebinds == 8, "%d bindings replayed", ws.rebinds);

    DXGI_DDI_ARG_PRESENT pr;
    memset(&pr, 0, sizeof(pr));
    pr.hDevice = (DXGI_DDI_HDEVICE)(uintptr_t)&dev;
    pr.hSurfaceToPresent = handles[0];
    pr.pDXGIContext = &pr;
    CHECK(dxgi.pfnPresent(&pr) == S_OK && ws.src == &buf[0] && !ws.dst &&
          ws.context == &pr && ws.amortized == 1, "present");
    CHECK(dxgi.pfnPresent(&pr) == DXGI_ERROR_DEVICE_REMOVED && ws.amortized == 1,
          "failed present must report device removal");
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
    test_blt_to_no_render_target();
    test_draw_state();
    test_written();
    test_winsys();
    test_check_counter();
    printf("triton-stub-winsys: %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
    return failures ? 1 : 0;
}
