/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Resolve shader inputs and stream output against the stages and vertex
 * layout bound for each draw. Reuse compiled variants while the relevant
 * bindings remain unchanged.
 */

#include "triton_wa.h"
#include "triton_dxbc.h"
#include "triton_log.h"

#include <stdlib.h>

#include "util/macros.h"

/* As many variants of a shader as are kept: a vertex shader has one for each
 * set of types its layouts give it, a pixel shader one for each coverage. */
#define TRITON_MAX_VARIANTS 8

typedef struct {
    struct list_head link;
    uint64_t key;
    ID3D11DeviceChild *object;
} TRITON_SHADER_VARIANT;

static HRESULT
create_object(TRITON_DEVICE_CORE *dev, TRITON_SHADER_KIND kind, const void *container, size_t size,
              ID3D11DeviceChild **object)
{
    switch (kind) {
        case TRITON_SHADER_VERTEX:
            return ID3D11Device5_CreateVertexShader(dev->device, container, size, NULL, (ID3D11VertexShader **)object);
        case TRITON_SHADER_PIXEL:
            return ID3D11Device5_CreatePixelShader(dev->device, container, size, NULL, (ID3D11PixelShader **)object);
        case TRITON_SHADER_GEOMETRY:
            return ID3D11Device5_CreateGeometryShader(dev->device, container, size, NULL, (ID3D11GeometryShader **)object);
        case TRITON_SHADER_HULL:
            return ID3D11Device5_CreateHullShader(dev->device, container, size, NULL, (ID3D11HullShader **)object);
        case TRITON_SHADER_DOMAIN:
            return ID3D11Device5_CreateDomainShader(dev->device, container, size, NULL, (ID3D11DomainShader **)object);
        case TRITON_SHADER_COMPUTE:
            return ID3D11Device5_CreateComputeShader(dev->device, container, size, NULL, (ID3D11ComputeShader **)object);
    }
    return E_INVALIDARG;
}

/* Builds the container of desc, has it patched as the back end needs it and
 * creates the shader. */
static HRESULT
build_object(TRITON_DEVICE_CORE *dev, TRITON_SHADER_KIND kind, const TRITON_SHADER_DESC *desc,
             const uint32_t *coverage, ID3D11DeviceChild **object)
{
    void *container = NULL;
    size_t size = 0;

    HRESULT hr = triton_rebuild_dxbc_container(desc, NULL, &container, &size);
    if (SUCCEEDED(hr))
        hr = triton_wa_patch_shader(&dev->wa, coverage, &container, &size);
    if (SUCCEEDED(hr))
        hr = create_object(dev, kind, container, size, object);

    free(container);
    if (FAILED(hr))
        *object = NULL;
    return hr;
}

static TRITON_SHADER_DESC
get_desc(const UINT *code, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *signatures)
{
    TRITON_SHADER_DESC desc = { .code = code };
    if (signatures) {
        desc.input = signatures->pInputSignature;
        desc.input_count = signatures->NumInputSignatureEntries;
        desc.output = signatures->pOutputSignature;
        desc.output_count = signatures->NumOutputSignatureEntries;
    }
    return desc;
}

static TRITON_SHADER_DESC
get_tessellation_desc(const UINT *code, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *signatures)
{
    TRITON_SHADER_DESC desc = { .code = code };
    if (signatures) {
        desc.input = signatures->pInputSignature;
        desc.input_count = signatures->NumInputSignatureEntries;
        desc.output = signatures->pOutputSignature;
        desc.output_count = signatures->NumOutputSignatureEntries;
        desc.patch = signatures->pPatchConstantSignature;
        desc.patch_count = signatures->NumPatchConstantSignatureEntries;
    }
    return desc;
}

static void
create_shader(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader_handle, TRITON_SHADER_KIND kind,
              const TRITON_SHADER_DESC *ddi_desc)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_SHADER *shader = shader_handle.pDrvPrivate;

    memset(shader, 0, sizeof(*shader));
    shader->kind = kind;
    list_inithead(&shader->variants);

    TRITON_SHADER_DESC *desc = NULL;
    HRESULT hr = triton_copy_shader_desc(ddi_desc, &desc);
    if (SUCCEEDED(hr))
        hr = build_object(dev, kind, desc, NULL, &shader->object);
    if (FAILED(hr)) {
        TR_LOG("CreateShader[%d]: failed 0x%08lx", kind, hr);
        free(desc);
        triton_set_create_error(dev, hr);
        return;
    }

    if (kind == TRITON_SHADER_VERTEX)
        shader->input_types = triton_get_input_types(desc);
    if (kind == TRITON_SHADER_PIXEL)
        shader->reads_coverage = triton_wa_patches_coverage(&dev->wa, desc);

    /* What another variant, or a stream-output-only geometry shader, is made
     * of */
    if (kind == TRITON_SHADER_VERTEX || kind == TRITON_SHADER_DOMAIN || shader->reads_coverage)
        shader->desc = desc;
    else
        free(desc);
}

void APIENTRY
triton_create_vertex_shader(D3D10DDI_HDEVICE device, const UINT *code, D3D10DDI_HSHADER shader,
                            D3D10DDI_HRTSHADER rt_shader, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *signatures)
{
    const TRITON_SHADER_DESC desc = get_desc(code, signatures);
    create_shader(device, shader, TRITON_SHADER_VERTEX, &desc);
}

void APIENTRY
triton_create_pixel_shader(D3D10DDI_HDEVICE device, const UINT *code, D3D10DDI_HSHADER shader,
                           D3D10DDI_HRTSHADER rt_shader, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *signatures)
{
    const TRITON_SHADER_DESC desc = get_desc(code, signatures);
    create_shader(device, shader, TRITON_SHADER_PIXEL, &desc);
}

void APIENTRY
triton_create_geometry_shader(D3D10DDI_HDEVICE device, const UINT *code, D3D10DDI_HSHADER shader,
                              D3D10DDI_HRTSHADER rt_shader, const D3D11_1DDIARG_STAGE_IO_SIGNATURES *signatures)
{
    const TRITON_SHADER_DESC desc = get_desc(code, signatures);
    create_shader(device, shader, TRITON_SHADER_GEOMETRY, &desc);
}

void APIENTRY
triton_create_hull_shader(D3D10DDI_HDEVICE device, const UINT *code, D3D10DDI_HSHADER shader,
                          D3D10DDI_HRTSHADER rt_shader, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *signatures)
{
    const TRITON_SHADER_DESC desc = get_tessellation_desc(code, signatures);
    create_shader(device, shader, TRITON_SHADER_HULL, &desc);
}

void APIENTRY
triton_create_domain_shader(D3D10DDI_HDEVICE device, const UINT *code, D3D10DDI_HSHADER shader,
                            D3D10DDI_HRTSHADER rt_shader, const D3D11_1DDIARG_TESSELLATION_IO_SIGNATURES *signatures)
{
    const TRITON_SHADER_DESC desc = get_tessellation_desc(code, signatures);
    create_shader(device, shader, TRITON_SHADER_DOMAIN, &desc);
}

void APIENTRY
triton_create_compute_shader(D3D10DDI_HDEVICE device, const UINT *code, D3D10DDI_HSHADER shader,
                             D3D10DDI_HRTSHADER rt_shader)
{
    const TRITON_SHADER_DESC desc = get_desc(code, NULL);
    create_shader(device, shader, TRITON_SHADER_COMPUTE, &desc);
}

/* ---------- Stream output ---------- */

/* Creates the geometry shader which streams out what the shader of desc
 * writes: a geometry shader itself or, for one without code, the vertex or
 * domain shader before it. */
static HRESULT
create_stream_output(TRITON_DEVICE_CORE *dev, const TRITON_SHADER_DESC *desc, const TRITON_STREAM_OUTPUT *so,
                     ID3D11GeometryShader **object)
{
    D3D11_SO_DECLARATION_ENTRY entries[D3D11_SO_STREAM_COUNT * D3D11_SO_OUTPUT_COMPONENT_COUNT];
    TRITON_SHADER_DESC so_desc = *desc;
    void *container = NULL;
    size_t size = 0;

    so_desc.so_decl = so->decl;
    so_desc.so_decl_count = so->decl_count;

    *object = NULL;
    HRESULT hr = triton_rebuild_dxbc_container(&so_desc, entries, &container, &size);
    if (FAILED(hr))
        return hr;

    if (triton_wa_refuses_so_gap(&dev->wa)) {
        for (UINT i = 0; i < so->decl_count; i++) {
            if (!entries[i].SemanticName) {
                TR_LOG("stream output entry %u (stream %u register %u mask 0x%x) is no output of the shader", i,
                       so->decl[i].Stream, so->decl[i].RegisterIndex, so->decl[i].RegisterMask);
                hr = E_INVALIDARG;
            }
        }
    }

    if (SUCCEEDED(hr))
        hr = triton_wa_patch_shader(&dev->wa, NULL, &container, &size);
    if (SUCCEEDED(hr)) {
        hr = ID3D11Device5_CreateGeometryShaderWithStreamOutput(dev->device, container, size, entries, so->decl_count,
                                                                so->strides, so->stride_count, so->rasterized_stream,
                                                                NULL, object);
    }

    free(container);
    if (FAILED(hr))
        *object = NULL;
    return hr;
}

void APIENTRY
triton_create_geometry_shader_with_stream_output(D3D10DDI_HDEVICE device, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *args,
                        D3D10DDI_HSHADER shader_handle, D3D10DDI_HRTSHADER rt_shader,
                        const D3D11_1DDIARG_STAGE_IO_SIGNATURES *signatures)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_SHADER *shader = shader_handle.pDrvPrivate;

    memset(shader, 0, sizeof(*shader));
    shader->kind = TRITON_SHADER_GEOMETRY;
    list_inithead(&shader->variants);

    if (args->NumEntries > D3D11_SO_STREAM_COUNT * D3D11_SO_OUTPUT_COMPONENT_COUNT ||
        args->NumStrides > D3D11_SO_BUFFER_SLOT_COUNT) {
        TR_LOG("CreateGSWithSO: %u entries, %u strides", args->NumEntries, args->NumStrides);
        triton_set_create_error(dev, E_INVALIDARG);
        return;
    }

    TRITON_STREAM_OUTPUT so = {
        .decl = args->pOutputStreamDecl,
        .decl_count = args->NumEntries,
        .stride_count = args->NumStrides,
        .rasterized_stream = args->RasterizedStream,
    };
    memcpy(so.strides, args->BufferStridesInBytes, args->NumStrides * sizeof(so.strides[0]));

    if (args->pShaderCode) {
        const TRITON_SHADER_DESC ddi_desc = get_desc(args->pShaderCode, signatures);
        TRITON_SHADER_DESC *desc = NULL;
        HRESULT hr = triton_copy_shader_desc(&ddi_desc, &desc);
        if (SUCCEEDED(hr))
            hr = create_stream_output(dev, desc, &so, &shader->gs);
        free(desc);
        if (FAILED(hr)) {
            TR_LOG("CreateGSWithSO: failed 0x%08lx", hr);
            triton_set_create_error(dev, hr);
        }
        return;
    }

    /* Resolve the preceding stage at draw time for stream output without
     * geometry shader bytecode. */
    const size_t size = so.decl_count * sizeof(*so.decl);
    D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *decl = malloc(MAX2(size, 1));
    shader->so = malloc(sizeof(*shader->so));
    if (!decl || !shader->so) {
        free(decl);
        free(shader->so);
        shader->so = NULL;
        triton_set_create_error(dev, E_OUTOFMEMORY);
        return;
    }
    memcpy(decl, so.decl, size);
    so.decl = decl;
    *shader->so = so;
}

/* The geometry shader of a stream-output-only one for the bound vertex or
 * domain shader; NULL when neither is. */
static ID3D11GeometryShader *
get_stream_output_shader(TRITON_DEVICE_CORE *dev, TRITON_SHADER *shader)
{
    const TRITON_SHADER *source = dev->state.ds ? dev->state.ds : dev->state.vs;
    if (!source || !source->desc)
        return NULL;

    if (shader->so_source != source->object) {
        if (shader->so_source)
            ID3D11DeviceChild_Release(shader->so_source);
        if (shader->gs)
            ID3D11GeometryShader_Release(shader->gs);

        /* Retain the shader so its address remains a unique cache key. */
        shader->so_source = source->object;
        ID3D11DeviceChild_AddRef(shader->so_source);

        HRESULT hr = create_stream_output(dev, source->desc, shader->so, &shader->gs);
        if (FAILED(hr))
            TR_LOG("stream output of the %s shader failed 0x%08lx", dev->state.ds ? "domain" : "vertex", hr);
    }

    return shader->gs;
}

/* ---------- Variants ---------- */

/* The variant of a shader for key, made on first use.  The shader itself
 * when it cannot be made. */
static ID3D11DeviceChild *
get_variant(TRITON_DEVICE_CORE *dev, TRITON_SHADER *shader, uint64_t key)
{
    unsigned count = 0;
    list_for_each_entry(TRITON_SHADER_VARIANT, variant, &shader->variants, link) {
        if (variant->key == key) {
            list_move_to(&variant->link, &shader->variants);
            return variant->object ? variant->object : shader->object;
        }
        count++;
    }

    TRITON_SHADER_VARIANT *variant;
    if (count == TRITON_MAX_VARIANTS) {
        variant = list_last_entry(&shader->variants, TRITON_SHADER_VARIANT, link);
        list_del(&variant->link);
        if (variant->object)
            ID3D11DeviceChild_Release(variant->object);
        /* The next object may be made at its address. */
        dev->state.sent_vs = NULL;
    } else {
        variant = malloc(sizeof(*variant));
        if (!variant)
            return shader->object;
    }

    HRESULT hr;
    if (shader->kind == TRITON_SHADER_VERTEX) {
        TRITON_SHADER_DESC *desc = NULL;
        hr = triton_copy_shader_desc(shader->desc, &desc);
        if (SUCCEEDED(hr)) {
            triton_set_input_types(desc, key);
            hr = build_object(dev, shader->kind, desc, NULL, &variant->object);
        }
        free(desc);
    } else {
        const uint32_t coverage = key;
        hr = build_object(dev, shader->kind, shader->desc, &coverage, &variant->object);
    }
    if (FAILED(hr)) {
        TR_LOG("variant 0x%llx of shader kind %d failed 0x%08lx", (unsigned long long)key, shader->kind, hr);
        variant->object = NULL;
    }

    variant->key = key;
    list_add(&variant->link, &shader->variants);
    return variant->object ? variant->object : shader->object;
}

/* Match the shader variant to the bound layout. Backends that fetch by
 * signature type need the vertex format's type to reproduce input assembler
 * conversion. */
static ID3D11VertexShader *
get_vertex_shader(TRITON_DEVICE_CORE *dev)
{
    TRITON_SHADER *shader = dev->state.vs;
    if (!shader || !shader->desc || !dev->state.layout)
        return shader ? shader->vs : NULL;

    const uint64_t types = triton_merge_input_types(shader->input_types, dev->state.layout->input_types);
    if (types == shader->input_types)
        return shader->vs;
    return (ID3D11VertexShader *)get_variant(dev, shader, types);
}

static ID3D11PixelShader *
get_pixel_shader(TRITON_DEVICE_CORE *dev)
{
    TRITON_SHADER *shader = dev->state.ps;
    uint32_t coverage;
    if (!shader || !shader->reads_coverage || !triton_wa_fixed_coverage(dev, &coverage))
        return shader ? shader->ps : NULL;
    return (ID3D11PixelShader *)get_variant(dev, shader, coverage);
}

void
triton_update_draw_state(TRITON_DEVICE_CORE *dev)
{
    const uint32_t dirty = dev->state.dirty;
    dev->state.dirty = 0;

    if (dirty & (TRITON_DIRTY_VS | TRITON_DIRTY_LAYOUT)) {
        ID3D11VertexShader *vs = get_vertex_shader(dev);
        if (vs != dev->state.sent_vs || (dirty & TRITON_DIRTY_VS)) {
            ID3D11DeviceContext4_VSSetShader(dev->context, vs, NULL, 0);
            dev->state.sent_vs = vs;
        }
    }

    if (dirty & TRITON_DIRTY_PS)
        ID3D11DeviceContext4_PSSetShader(dev->context, get_pixel_shader(dev), NULL, 0);

    if ((dirty & (TRITON_DIRTY_GS | TRITON_DIRTY_DS | TRITON_DIRTY_VS)) && dev->state.gs && dev->state.gs->so)
        ID3D11DeviceContext4_GSSetShader(dev->context, get_stream_output_shader(dev, dev->state.gs), NULL, 0);

    if (dirty & TRITON_DIRTY_BLEND) {
        ID3D11DeviceContext4_OMSetBlendState(dev->context, dev->state.blend ? (ID3D11BlendState *)dev->state.blend->state : NULL,
                                             dev->state.blend_factor, triton_wa_sample_mask(dev));
    }
}

/* ---------- Destruction and binding ---------- */

void APIENTRY
triton_destroy_shader(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader_handle)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_SHADER *shader = shader_handle.pDrvPrivate;

    if (dev->state.vs == shader)
        dev->state.vs = NULL;
    if (dev->state.ps == shader)
        dev->state.ps = NULL;
    if (dev->state.gs == shader)
        dev->state.gs = NULL;
    if (dev->state.ds == shader)
        dev->state.ds = NULL;

    list_for_each_entry_safe(TRITON_SHADER_VARIANT, variant, &shader->variants, link) {
        if (variant->object)
            ID3D11DeviceChild_Release(variant->object);
        free(variant);
    }
    list_inithead(&shader->variants);

    if (shader->object)
        ID3D11DeviceChild_Release(shader->object);
    if (shader->so_source)
        ID3D11DeviceChild_Release(shader->so_source);
    if (shader->so)
        free((void *)shader->so->decl);
    free(shader->so);
    free(shader->desc);
    shader->object = NULL;
    shader->so_source = NULL;
    shader->so = NULL;
    shader->desc = NULL;
}

void APIENTRY
triton_vs_set_shader(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    dev->state.vs = shader.pDrvPrivate;
    dev->state.dirty |= TRITON_DIRTY_VS;
}

void APIENTRY
triton_ps_set_shader(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    dev->state.ps = shader.pDrvPrivate;
    dev->state.dirty |= TRITON_DIRTY_PS;
}

void APIENTRY
triton_ds_set_shader(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader_handle)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_SHADER *shader = shader_handle.pDrvPrivate;

    dev->state.ds = shader;
    dev->state.dirty |= TRITON_DIRTY_DS;
    ID3D11DeviceContext4_DSSetShader(dev->context, shader ? shader->ds : NULL, NULL, 0);
}

void APIENTRY
triton_gs_set_shader(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader_handle)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_SHADER *shader = shader_handle.pDrvPrivate;

    dev->state.gs = shader;
    if (shader && shader->so)
        dev->state.dirty |= TRITON_DIRTY_GS;
    else
        ID3D11DeviceContext4_GSSetShader(dev->context, shader ? shader->gs : NULL, NULL, 0);
}

/* Shaders that declare interfaces are bound through *SetShaderWithIfaces.
 * The host shaders are created without class linkage, so the class
 * instances have nowhere to go; bind the shader itself rather than leaving
 * the previous one bound. */
#define SET_SHADER_WITH_IFACES(stage)                                                                      \
    void APIENTRY                                                                                          \
    triton_##stage##_set_shader_with_ifaces(D3D10DDI_HDEVICE device, D3D10DDI_HSHADER shader,              \
                                            UINT num_class_instances, const UINT *ifaces,                  \
                                            const D3D11DDIARG_POINTERDATA *pointer_data)                   \
    {                                                                                                      \
        if (num_class_instances)                                                                           \
            TR_STUB(#stage "_set_shader_with_ifaces: class instances ignored");                            \
        triton_##stage##_set_shader(device, shader);                                                       \
    }
SET_SHADER_WITH_IFACES(vs)
SET_SHADER_WITH_IFACES(ps)
SET_SHADER_WITH_IFACES(gs)
SET_SHADER_WITH_IFACES(hs)
SET_SHADER_WITH_IFACES(ds)
SET_SHADER_WITH_IFACES(cs)
#undef SET_SHADER_WITH_IFACES

/* ---------- Element layouts ---------- */

void APIENTRY
triton_create_element_layout(D3D10DDI_HDEVICE device, const D3D10DDIARG_CREATEELEMENTLAYOUT *args,
                             D3D10DDI_HELEMENTLAYOUT layout_handle, D3D10DDI_HRTELEMENTLAYOUT rt_layout)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_ELEMENT_LAYOUT *layout = layout_handle.pDrvPrivate;
    D3D11_INPUT_ELEMENT_DESC descs[D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];

    memset(layout, 0, sizeof(*layout));

    if (args->NumElements > ARRAY_SIZE(descs)) {
        TR_LOG("CreateElementLayout: %u elements", args->NumElements);
        triton_set_create_error(dev, E_INVALIDARG);
        return;
    }
    if (!args->NumElements)
        return;

    for (UINT i = 0; i < args->NumElements; i++) {
        const D3D10DDIARG_INPUT_ELEMENT_DESC *element = &args->pVertexElements[i];
        descs[i] = (D3D11_INPUT_ELEMENT_DESC) {
            .SemanticName = "ATTRIB",
            .SemanticIndex = triton_attribute_index(element->InputRegister),
            .Format = element->Format,
            .InputSlot = element->InputSlot,
            .AlignedByteOffset = element->AlignedByteOffset,
            .InputSlotClass = (D3D11_INPUT_CLASSIFICATION)element->InputSlotClass,
            .InstanceDataStepRate = element->InstanceDataStepRate,
        };
        layout->input_types |= triton_input_type(element->InputRegister, triton_get_format_type(element->Format));
    }

    /* The runtime supplies layout registers independently of any vertex
     * shader. */
    void *container = NULL;
    size_t size = 0;
    HRESULT hr = triton_build_input_signature(args->pVertexElements, args->NumElements, &container, &size);
    if (SUCCEEDED(hr))
        hr = ID3D11Device5_CreateInputLayout(dev->device, descs, args->NumElements, container, size, &layout->layout);
    free(container);

    if (FAILED(hr)) {
        TR_LOG("CreateElementLayout: failed 0x%08lx", hr);
        layout->layout = NULL;
        triton_set_create_error(dev, hr);
    }
}

void APIENTRY
triton_destroy_element_layout(D3D10DDI_HDEVICE device, D3D10DDI_HELEMENTLAYOUT layout_handle)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_ELEMENT_LAYOUT *layout = layout_handle.pDrvPrivate;

    if (dev->state.layout == layout)
        dev->state.layout = NULL;
    if (layout->layout)
        ID3D11InputLayout_Release(layout->layout);
    layout->layout = NULL;
}

void APIENTRY
triton_ia_set_input_layout(D3D10DDI_HDEVICE device, D3D10DDI_HELEMENTLAYOUT layout_handle)
{
    TRITON_DEVICE_CORE *dev = device.pDrvPrivate;
    TRITON_ELEMENT_LAYOUT *layout = layout_handle.pDrvPrivate;

    dev->state.layout = layout;
    dev->state.dirty |= TRITON_DIRTY_LAYOUT;
    ID3D11DeviceContext4_IASetInputLayout(dev->context, layout ? layout->layout : NULL);
}
