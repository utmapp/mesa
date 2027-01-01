/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D10 and D3D11 state visible to the translation layer. Each winsys object
 * begins with its core so the runtime's pDrvPrivate points directly to the
 * core.
 */

#ifndef TRITON_CORE_H
#define TRITON_CORE_H

/* The triton .c files use C-style COM method invocations (e.g.
 * ID3D11Device1_Release(p)); the COBJMACROS define switches d3d*.h
 * into emitting those wrapper macros. */
#define COBJMACROS

#include <stdbool.h>
#include <windows.h>
/* The DDI headers declare signatures which return NTSTATUS; winternl.h
 * is the standard user-mode source for that typedef. */
#include <winternl.h>

/* Suppress d3d10effect.h: Triton doesn't use the D3D10 effects runtime,
 * and the SDK header pulls in slot-count macros lazily in a way that
 * breaks under our include order. */
#define __D3D10EFFECT_H__

#include <d3d10umddi.h>
#include <d3d11_3.h>
#include <d3d11_4.h>
/* DXGI DDI types; must follow d3d10umddi.h. */
#include <dxgiddi.h>

#include "triton_wa_config.h"

#include "util/list.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TRITON_SHADER TRITON_SHADER;
typedef struct TRITON_SHADER_DESC TRITON_SHADER_DESC;
typedef struct TRITON_ELEMENT_LAYOUT TRITON_ELEMENT_LAYOUT;
typedef struct TRITON_BLENDSTATE TRITON_BLENDSTATE;

enum {
    TRITON_DIRTY_VS     = 1u << 0,
    TRITON_DIRTY_PS     = 1u << 1,
    TRITON_DIRTY_GS     = 1u << 2,
    TRITON_DIRTY_DS     = 1u << 3,
    TRITON_DIRTY_LAYOUT = 1u << 4,
    TRITON_DIRTY_BLEND  = 1u << 5,
};

/* The runtime handle points to the device core at the start of the full
 * winsys object. */
/* As many primaries as one submission names. */
#define TRITON_WRITTEN_MAX       16
#define TRITON_BOUND_OUTPUT_MAX  16

typedef struct TRITON_DEVICE_CORE {
    D3D10DDI_HRTDEVICE              rt_device;
    UINT                            interface_version;

    /* The D3D11 device under the driver and its immediate context, at the
     * newest interfaces (D3D11.4), made by the winsys.  Every DDI generation is translated to them;
     * without them there is no device. */
    ID3D11Device5                  *device;
    ID3D11DeviceContext4           *context;

    /* Track bindings that jointly determine shader and blend state at draw
     * time. */
    struct {
        TRITON_ELEMENT_LAYOUT      *layout;
        TRITON_SHADER              *vs;
        TRITON_SHADER              *ps;
        TRITON_SHADER              *gs;
        TRITON_SHADER              *ds;
        TRITON_BLENDSTATE          *blend;
        FLOAT                       blend_factor[4];
        UINT                        sample_mask;
        UINT                        forced_sample_count;
        bool                        has_targets;
        /* The vertex shader the host context has: the bound one or a variant. */
        ID3D11VertexShader         *sent_vs;
        uint32_t                    dirty;   /* TRITON_DIRTY_* */
    } state;

    /* Runtime callback handle + table. The DDI is mostly VOID-returning;
     * to signal asynchronous failures we route through pfnSetErrorCb. */
    D3D10DDI_HRTCORELAYER                            rt_core_layer;
    const D3D11DDI_CORELAYER_DEVICECALLBACKS        *um_callbacks;
    /* Backend workaround flags. See triton_wa.h. */
    struct triton_wa_config         wa;
    /* Primary allocations to report at the next flush. */
    struct TRITON_RESOURCE_CORE    *written[TRITON_WRITTEN_MAX];
    UINT                            written_count;
    struct TRITON_RESOURCE_CORE    *bound_output[TRITON_BOUND_OUTPUT_MAX];
    UINT                            bound_output_count;
    /* Underlying device implementation. */
    const struct TRITON_WINSYS     *winsys;
    /* Cached DXGI blit state for scaling and format conversion. */
    ID3D11VertexShader             *blit_vs;
    ID3D11PixelShader              *blit_ps;
    ID3D11SamplerState             *blit_sampler;
    ID3D11Buffer                   *blit_cb;
    BOOL                            blit_init_failed;
} TRITON_DEVICE_CORE;

/* Report an HRESULT from a void DDI through pfnSetErrorCb. */
void triton_set_error_in(TRITON_DEVICE_CORE *dev, HRESULT hr, const char *fn);
#define triton_set_error(dev, hr) triton_set_error_in((dev), (hr), __func__)

/* Create and Open accept only E_OUTOFMEMORY or D3DDDIERR_DEVICEREMOVED. The
 * runtime treats other errors as driver failures and skips Destroy after
 * either valid error. Clean up before returning. */
void triton_set_create_error_in(TRITON_DEVICE_CORE *dev, HRESULT hr, const char *fn);
#define triton_set_create_error(dev, hr) triton_set_create_error_in((dev), (hr), __func__)

/* Map the DDI's D3DWDDM2_0DDI_CONTEXTTYPE_FLAG bit flag to the sequential
 * D3D11_CONTEXT_TYPE enum (they diverge at COPY/VIDEO). Defined in
 * triton_query.c; shared with the WDDM 2.0 Flush path in triton_view.c. */
/* Resource state needed by DDI translation. */
typedef struct TRITON_RESOURCE_CORE {
    D3D10DDI_HRTRESOURCE   rt_resource;
    DXGI_FORMAT            format;
    UINT                   width;
    UINT                   height;
    UINT                   depth;
    UINT                   mip_levels;
    UINT                   array_size;
    UINT                   bind_flags;
    UINT                   misc_flags;
    UINT                   map_flags;    /* D3D10_DDI_CPU_ACCESS_* */
    UINT                   usage;        /* D3D10_DDI_USAGE_* */
    DXGI_SAMPLE_DESC       sample_desc;
    UINT                   byte_stride;

    ID3D11Resource        *resource;
    /* Actual creation format. A Neptune primary may omit the requested sRGB
     * encoding. */
    DXGI_FORMAT            host_format;
    /* The underlying resource can serve as a render target independently of
     * bind_flags. */
    bool                   host_render_target;
    /* resource takes views of any format of its family. */
    bool                   host_mutable;

    /* The live views of this resource (TRITON_VIEW.link), which
     * RotateResourceIdentities makes anew. */
    struct list_head       views;
} TRITON_RESOURCE_CORE;

/* The winsys supplies the D3D11 implementation and kernel operations. */
typedef struct TRITON_WINSYS {
    /* Submit recorded commands with written and bound primaries, then clear
     * the accumulated writes. */
    void (*flush)(TRITON_DEVICE_CORE *dev);

    /* Order subsequent kernel packets after GPU completion of the submitted
     * commands. */
    HRESULT (*sync)(TRITON_DEVICE_CORE *dev);

    /* sync, and present src, to dst if there is one. */
    HRESULT (*present)(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *src,
                       TRITON_RESOURCE_CORE *dst, void *dxgi_context);

    /* sync, and make res what its video present source shows. */
    HRESULT (*set_display_mode)(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *res);

    HRESULT (*query_residency)(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *res,
                               D3DDDI_RESIDENCYSTATUS *status);

    /* Rotate storage from res[i + 1] to res[i] and wrap res[0] to the last
     * entry. Triton rotates the matching metadata and rebuilds the views. */
    void (*rotate_resources)(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *const *res,
                             UINT count);

    /* Draw src_rect of src into dst_rect of dst, filtered linearly, with
     * views of the textures' own formats and without touching the context's
     * state.  FALSE when the implementation can not; Triton then draws. */
    BOOL (*blt)(TRITON_DEVICE_CORE *dev,
                TRITON_RESOURCE_CORE *dst, UINT dst_subresource, const RECT *dst_rect,
                TRITON_RESOURCE_CORE *src, UINT src_subresource, const RECT *src_rect,
                DXGI_DDI_MODE_ROTATION rotation);
} TRITON_WINSYS;

/* Only writes to presentable resources can affect the primary list. */
static inline void
triton_mark_written(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *r)
{
    if (!dev || !r || !(r->bind_flags & D3D10_DDI_BIND_PRESENT))
        return;
    UINT i = 0;
    while (i < dev->written_count && dev->written[i] != r)
        ++i;
    if (i == dev->written_count) {
        /* One more than a submission names. */
        if (dev->written_count == TRITON_WRITTEN_MAX)
            dev->winsys->flush(dev);
        if (dev->written_count < TRITON_WRITTEN_MAX)
            dev->written[dev->written_count++] = r;
    }
}

/* Remove tracking before destruction or storage rotation. */
static inline void
triton_forget_written(TRITON_DEVICE_CORE *dev, const TRITON_RESOURCE_CORE *r)
{
    if (!(r->bind_flags & D3D10_DDI_BIND_PRESENT))
        return;
    for (UINT i = 0; i < dev->written_count; ++i)
        if (dev->written[i] == r)
            dev->written[i--] = dev->written[--dev->written_count];
    for (UINT i = 0; i < dev->bound_output_count; ++i)
        if (dev->bound_output[i] == r)
            dev->bound_output[i--] = dev->bound_output[--dev->bound_output_count];
}

typedef enum TRITON_VIEW_KIND {
    TRITON_VIEW_RTV,
    TRITON_VIEW_SRV,
    TRITON_VIEW_DSV,
    TRITON_VIEW_UAV,
} TRITON_VIEW_KIND;

/* A view of any kind.  It keeps the description it was created with, so
 * making it anew after a back-buffer rotation (every flip-model present)
 * needs no GetDesc round trip to the host. */
typedef struct TRITON_VIEW {
    TRITON_RESOURCE_CORE *resource;
    struct list_head      link;     /* in resource->views */
    TRITON_VIEW_KIND      kind;
    union {
        ID3D11View                *view;
        ID3D11RenderTargetView1   *rtv;
        ID3D11ShaderResourceView1 *srv;
        ID3D11DepthStencilView    *dsv;
        ID3D11UnorderedAccessView1 *uav;
    };
    union {
        D3D11_RENDER_TARGET_VIEW_DESC1    rtv;
        D3D11_SHADER_RESOURCE_VIEW_DESC1  srv;
        D3D11_DEPTH_STENCIL_VIEW_DESC     dsv;
        D3D11_UNORDERED_ACCESS_VIEW_DESC1 uav;
    } desc;
} TRITON_VIEW;

/* For the generated entry points: the destination a call names. */
static inline void
triton_mark_written_resource(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE resource)
{
    triton_mark_written((TRITON_DEVICE_CORE *)device.pDrvPrivate,
                        (TRITON_RESOURCE_CORE *)resource.pDrvPrivate);
}

static inline void
triton_mark_written_rtv(D3D10DDI_HDEVICE device, D3D10DDI_HRENDERTARGETVIEW view)
{
    const TRITON_VIEW *v = (const TRITON_VIEW *)view.pDrvPrivate;
    triton_mark_written((TRITON_DEVICE_CORE *)device.pDrvPrivate,
                        v ? v->resource : NULL);
}

static inline void
triton_mark_written_srv(D3D10DDI_HDEVICE device, D3D10DDI_HSHADERRESOURCEVIEW view)
{
    const TRITON_VIEW *v = (const TRITON_VIEW *)view.pDrvPrivate;
    triton_mark_written((TRITON_DEVICE_CORE *)device.pDrvPrivate,
                        v ? v->resource : NULL);
}

static inline void
triton_mark_written_uav(D3D10DDI_HDEVICE device, D3D11DDI_HUNORDEREDACCESSVIEW view)
{
    const TRITON_VIEW *v = (const TRITON_VIEW *)view.pDrvPrivate;
    triton_mark_written((TRITON_DEVICE_CORE *)device.pDrvPrivate,
                        v ? v->resource : NULL);
}

/* Compute shader UAVs: the dispatches after the bind write them. */
static inline void
triton_mark_written_uavs(D3D10DDI_HDEVICE device,
                         const D3D11DDI_HUNORDEREDACCESSVIEW *views, UINT num_views)
{
    for (UINT i = 0; views && i < num_views; ++i)
        triton_mark_written_uav(device, views[i]);
}

struct TRITON_BLENDSTATE {
    ID3D11BlendState1       *state;
};

typedef struct TRITON_DEPTHSTENCILSTATE {
    ID3D11DepthStencilState        *state;
} TRITON_DEPTHSTENCILSTATE, *PTRITON_DEPTHSTENCILSTATE;

typedef struct TRITON_RASTERIZERSTATE {
    ID3D11RasterizerState2       *state;
    UINT                          forced_sample_count;
} TRITON_RASTERIZERSTATE, *PTRITON_RASTERIZERSTATE;

typedef struct TRITON_SAMPLER {
    ID3D11SamplerState   *state;
} TRITON_SAMPLER, *PTRITON_SAMPLER;

struct TRITON_ELEMENT_LAYOUT {
    /* NULL for a layout without elements */
    ID3D11InputLayout              *layout;
    /* Vertex input component types derived from the layout. */
    uint64_t                        input_types;
};

typedef enum {
    TRITON_SHADER_VERTEX,
    TRITON_SHADER_PIXEL,
    TRITON_SHADER_GEOMETRY,
    TRITON_SHADER_HULL,
    TRITON_SHADER_DOMAIN,
    TRITON_SHADER_COMPUTE,
} TRITON_SHADER_KIND;

typedef struct TRITON_QUERY {
    ID3D11Query       *query;
    /* A D3D10 pipeline-statistics query: the app's data is the 8 counters
     * of D3D10_QUERY_DATA_PIPELINE_STATISTICS, the host's the 11 of D3D11. */
    BOOL               stats10;
} TRITON_QUERY, *PTRITON_QUERY;

typedef struct {
    const D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *decl;
    UINT                            decl_count;
    UINT                            strides[D3D11_SO_BUFFER_SLOT_COUNT];
    UINT                            stride_count;
    UINT                            rasterized_stream;
} TRITON_STREAM_OUTPUT;

struct TRITON_SHADER {
    TRITON_SHADER_KIND              kind;
    union {
        ID3D11DeviceChild          *object;
        ID3D11VertexShader         *vs;
        ID3D11PixelShader          *ps;
        ID3D11GeometryShader       *gs;
        ID3D11HullShader           *hs;
        ID3D11DomainShader         *ds;
        ID3D11ComputeShader        *cs;
    };

    /* Keep the original DDI shader data for draw-time variants. */
    TRITON_SHADER_DESC             *desc;

    /* The shader as other state needs it, the last used first: a vertex
     * shader with its inputs typed otherwise than input_types, a pixel
     * shader with a fixed input coverage (reads_coverage). */
    struct list_head                variants;
    uint64_t                        input_types;
    bool                            reads_coverage;

    /* A geometry shader without bytecode streams output from the preceding
     * stage. */
    TRITON_STREAM_OUTPUT           *so;
    ID3D11DeviceChild              *so_source;
};

/* Draw the source rectangle into the destination when a simple copy cannot
 * implement the blit. */
HRESULT triton_blt_stretch(TRITON_DEVICE_CORE *dev,
                           TRITON_RESOURCE_CORE *dst, UINT dst_subresource,
                           const RECT *dst_rect,
                           TRITON_RESOURCE_CORE *src, UINT src_subresource,
                           const RECT *src_rect, UINT rotation);

BOOL triton_blt_reencodes(const TRITON_RESOURCE_CORE *dst,
                          const TRITON_RESOURCE_CORE *src);

/* Fill the DXGI table of a device's creation (triton_dxgi.c). */
void triton_install_dxgi_funcs(const D3D10DDIARG_CREATEDEVICE *args);

/* Resolve dependent shader and blend state before drawing. */
void triton_update_draw_state(TRITON_DEVICE_CORE *dev);

/* Before every draw. */
static inline void
triton_prepare_draw(D3D10DDI_HDEVICE device)
{
    TRITON_DEVICE_CORE *dev = (TRITON_DEVICE_CORE *)device.pDrvPrivate;
    if (dev->state.dirty)
        triton_update_draw_state(dev);
}

/* View-list plumbing + rotation support (triton_view.c). */
HRESULT triton_resource_recreate_views(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *r);

/* Derive each entry point's prototype from its DDI slot. */
#include "triton_ddi_gen.h"

/* Translation helpers for resource creation. See triton_resource_ops.c. */
void triton_resource_core_init(TRITON_RESOURCE_CORE *r,
                               const D3D11DDIARG_CREATERESOURCE *args,
                               D3D10DDI_HRTRESOURCE rt_resource);
HRESULT triton_resource_create_host(TRITON_DEVICE_CORE *dev, TRITON_RESOURCE_CORE *r,
                                    const D3D11DDIARG_CREATERESOURCE *args,
                                    UINT extra_bind, UINT extra_misc);
/* Initialize 2D texture metadata from the opened description. The winsys
 * supplies the resource pointer. */
void triton_resource_core_init_opened(TRITON_RESOURCE_CORE *r,
                                      const D3D11_TEXTURE2D_DESC *desc,
                                      D3D10DDI_HRTRESOURCE rt_resource);

/* A DDI create in the API's terms, for a winsys which makes the object
 * itself (from an image of its own, say) rather than through
 * triton_resource_create_host.  The description: its dimension (a cube is a
 * 2D array of six) and the desc of that dimension.  E_INVALIDARG for a
 * dimension the API has no create of. */
typedef struct TRITON_RESOURCE_DESC {
    D3D11_RESOURCE_DIMENSION dimension;
    union {
        D3D11_BUFFER_DESC    buffer;
        D3D11_TEXTURE1D_DESC texture1d;
        D3D11_TEXTURE2D_DESC texture2d;
        D3D11_TEXTURE3D_DESC texture3d;
    };
} TRITON_RESOURCE_DESC;
HRESULT triton_translate_resource_desc(const D3D11DDIARG_CREATERESOURCE *args,
                                       TRITON_RESOURCE_DESC *desc);
/* Its initial data: *data is NULL when it has none, and is freed with
 * triton_free_init_data; E_OUTOFMEMORY when the array cannot be allocated. */
HRESULT triton_build_init_data(const D3D11DDIARG_CREATERESOURCE *args,
                               D3D11_SUBRESOURCE_DATA **data);
void triton_free_init_data(D3D11_SUBRESOURCE_DATA *data);

/* Check host texture support for this format. */
BOOL triton_format_creatable(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format);
BOOL triton_format_renderable(TRITON_DEVICE_CORE *dev, DXGI_FORMAT format);
BOOL triton_format_typeless(DXGI_FORMAT format);

/* A capability of the adapter which is the back end's to answer
 * (triton_caps.c): what its snapshot `hc` says, with the workarounds of
 * `cfg` (NULL: none).  data is zeroed, data_size bytes of it. */
struct triton_host_caps11;
void triton_get_caps_from_host(const struct triton_wa_config *cfg,
                               const struct triton_host_caps11 *hc, D3D10_2DDICAPS_TYPE type,
                               void *data, UINT data_size);

/* The adapter's pfnGetCaps as the translation answers it, for a winsys to
 * call from its own: data zeroed, every type answered from the back end's
 * snapshot `hc` with the workarounds of `cfg` (NULL: none), and the
 * driver's own threading.  A winsys answers before it what its kernel
 * driver decides (MEMORY_ARCHITECTURE, GPUVA_CAPS), where the back end's
 * answers are not the guest's. */
HRESULT triton_get_caps(const struct triton_wa_config *cfg,
                        const struct triton_host_caps11 *hc,
                        const D3D10_2DDIARG_GETCAPS *args);
#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TRITON_CORE_H */
