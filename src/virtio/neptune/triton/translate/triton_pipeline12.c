/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Retain DDI shader and state objects until pipeline creation, when D3D12
 * needs a complete pipeline description.
 */

#include "triton_core12.h"
#include "triton_wa12.h"
#include "triton_ddi_macros.h"
#include "triton_convert12.h"
#include "triton_log.h"

#include "triton_dxil.h"

#include <stdlib.h>

/* ---------- shaders ---------- */

VOID APIENTRY
t12_create_pixel_shader(D3D12DDI_HDEVICE device,
                        const D3D12DDIARG_CREATE_SHADER_0026 *args,
                        D3D12DDI_HSHADER shader)
{ t12_create_shader_common(T12_SHADER_0010(args), shader, "ps"); }

VOID APIENTRY
t12_create_geometry_shader(D3D12DDI_HDEVICE device,
                           const D3D12DDIARG_CREATE_SHADER_0026 *args,
                           D3D12DDI_HSHADER shader)
{ t12_create_shader_common(T12_SHADER_0010(args), shader, "gs"); }

VOID APIENTRY
t12_create_compute_shader(D3D12DDI_HDEVICE device,
                          const D3D12DDIARG_CREATE_SHADER_0026 *args,
                          D3D12DDI_HSHADER shader)
{ t12_create_shader_common(T12_SHADER_0010(args), shader, "cs"); }

VOID APIENTRY
t12_create_hull_shader(D3D12DDI_HDEVICE device,
                       const D3D12DDIARG_CREATE_SHADER_0026 *args,
                       D3D12DDI_HSHADER shader)
{ t12_create_shader_common(T12_SHADER_0010(args), shader, "hs"); }

VOID APIENTRY
t12_create_domain_shader(D3D12DDI_HDEVICE device,
                         const D3D12DDIARG_CREATE_SHADER_0026 *args,
                         D3D12DDI_HSHADER shader)
{ t12_create_shader_common(T12_SHADER_0010(args), shader, "ds"); }


/* ---------- fixed-function state objects (desc stores) ---------- */


VOID APIENTRY
t12_create_element_layout(D3D12DDI_HDEVICE device,
                          const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *args,
                          D3D12DDI_HELEMENTLAYOUT layout)
{
    TRITON12_ELAYOUT *e = (TRITON12_ELAYOUT *)layout.pDrvPrivate;
    (void)device;
    if (!e)
        return;
    memset(e, 0, sizeof(*e));
    if (!args || !args->pVertexElements)
        return;
    e->num_elements = args->NumElements > 32 ? 32 : args->NumElements;
    memcpy(e->elements, args->pVertexElements,
           e->num_elements * sizeof(e->elements[0]));
    if (args->NumElements > 32)
        TR_LOG("12.CreateElementLayout: %u elements TRUNCATED to 32",
               args->NumElements);
}

VOID APIENTRY
t12_destroy_element_layout(D3D12DDI_HDEVICE device, D3D12DDI_HELEMENTLAYOUT h)
{ (void)device; (void)h; }


VOID APIENTRY
t12_create_blend_state(D3D12DDI_HDEVICE device,
                       const D3D12DDI_BLEND_DESC_0010 *desc,
                       D3D12DDI_HBLENDSTATE state)
{
    TRITON12_BLEND *b = (TRITON12_BLEND *)state.pDrvPrivate;
    (void)device;
    if (b && desc)
        b->d = *desc;
}

VOID APIENTRY
t12_destroy_blend_state(D3D12DDI_HDEVICE device, D3D12DDI_HBLENDSTATE h)
{ (void)device; (void)h; }


VOID APIENTRY
t12_create_depth_stencil_state(D3D12DDI_HDEVICE device,
                               const D3D12DDI_DEPTH_STENCIL_DESC_0025 *desc,
                               D3D12DDI_HDEPTHSTENCILSTATE state)
{
    TRITON12_DS *s = (TRITON12_DS *)state.pDrvPrivate;
    (void)device;
    if (s && desc)
        s->d = *desc;
}

VOID APIENTRY
t12_destroy_depth_stencil_state(D3D12DDI_HDEVICE device, D3D12DDI_HDEPTHSTENCILSTATE h)
{ (void)device; (void)h; }


VOID APIENTRY
t12_create_rasterizer_state(D3D12DDI_HDEVICE device,
                            const D3D12DDI_RASTERIZER_DESC_0010 *desc,
                            D3D12DDI_HRASTERIZERSTATE state)
{
    TRITON12_RASTER *r = (TRITON12_RASTER *)state.pDrvPrivate;
    (void)device;
    if (r && desc)
        r->d = *desc;
}

VOID APIENTRY
t12_destroy_rasterizer_state(D3D12DDI_HDEVICE device, D3D12DDI_HRASTERIZERSTATE h)
{ (void)device; (void)h; }

/* ---------- root signature ---------- */


/* Use the same backend to serialize and create the root signature. */
static HRESULT
t12_serialize_and_create_root_signature(TRITON12_DEVICE_CORE *p, UINT node_mask,
                                        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *vdesc,
                                        TRITON12_ROOTSIG *rs)
{
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = p->serialize_versioned_root_signature(vdesc, &blob, &err);
    if (FAILED(hr))
        TR_LOG("12.CreateRootSignature: version %d serialize failed 0x%08lx (%s)",
               (int)vdesc->Version, (unsigned long)hr,
               err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
    if (SUCCEEDED(hr) && blob)
        hr = ID3D12Device14_CreateRootSignature(
            p->device, node_mask, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature,
            (void **)&rs->root_sig);
    if (blob) ID3D10Blob_Release(blob);
    if (err)  ID3D10Blob_Release(err);
    return hr;
}

/* The DDI hands the deserialized root signature in its 1.1 form, whose
 * structs mirror the API *1 structs field for field (range and descriptor
 * flags included), so it goes to the host as 1.1. */
HRESULT APIENTRY
t12_create_root_signature(D3D12DDI_HDEVICE device,
                          const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *args,
                          D3D12DDI_HROOTSIGNATURE root_signature)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_ROOTSIG *rs = (TRITON12_ROOTSIG *)root_signature.pDrvPrivate;
    if (!args->pRootSignature_1_1)
        return E_INVALIDARG;
    memset(rs, 0, sizeof(*rs));

    const D3D12DDI_ROOT_SIGNATURE_0013 *src = args->pRootSignature_1_1;
    D3D12_ROOT_PARAMETER1 *params = NULL;
    D3D12_DESCRIPTOR_RANGE1 *ranges = NULL;
    D3D12_STATIC_SAMPLER_DESC *samplers = NULL;
    HRESULT hr = E_OUTOFMEMORY;

    UINT total_ranges = 0;
    for (UINT i = 0; i < src->NumParameters; i++)
        if (src->pRootParameters[i].ParameterType ==
            D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            total_ranges += src->pRootParameters[i].DescriptorTable.NumDescriptorRanges;

    if (src->NumParameters &&
        !(params = calloc(src->NumParameters,
                                                   sizeof(*params))))
        goto out;
    if (total_ranges &&
        !(ranges = calloc(total_ranges,
                                                     sizeof(*ranges))))
        goto out;
    if (src->NumStaticSamplers &&
        !(samplers = calloc(src->NumStaticSamplers,
                                                         sizeof(*samplers))))
        goto out;

    UINT ri = 0;
    for (UINT i = 0; i < src->NumParameters; i++) {
        const D3D12DDI_ROOT_PARAMETER_0013 *sp = &src->pRootParameters[i];
        D3D12_ROOT_PARAMETER1 *dp = &params[i];
        CONVERT_DISPATCH(ROOT_PARAMETER_TYPE, D3D12DDI, D3D12, &sp->ParameterType,
                         &dp->ParameterType);
        CONVERT_DISPATCH(SHADER_VISIBILITY, D3D12DDI, D3D12, &sp->ShaderVisibility,
                         &dp->ShaderVisibility);
        switch (dp->ParameterType) {
        case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: {
            UINT n = sp->DescriptorTable.NumDescriptorRanges;
            dp->DescriptorTable.NumDescriptorRanges = n;
            dp->DescriptorTable.pDescriptorRanges = &ranges[ri];
            for (UINT j = 0; j < n; j++)
                CONVERT_DISPATCH(DESCRIPTOR_RANGE1, D3D12DDI, D3D12,
                                 &sp->DescriptorTable.pDescriptorRanges[j],
                                 &ranges[ri + j]);
            ri += n;
            break;
        }
        case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS:
            CONVERT_DISPATCH(ROOT_CONSTANTS, D3D12DDI, D3D12, &sp->Constants,
                             &dp->Constants);
            break;
        default: /* CBV / SRV / UAV root descriptors */
            CONVERT_DISPATCH(ROOT_DESCRIPTOR1, D3D12DDI, D3D12, &sp->Descriptor,
                             &dp->Descriptor);
            break;
        }
    }
    for (UINT i = 0; i < src->NumStaticSamplers; i++)
        CONVERT_DISPATCH(STATIC_SAMPLER_DESC, D3D12DDI, D3D12, &src->pStaticSamplers[i],
                         &samplers[i]);

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vdesc;
    memset(&vdesc, 0, sizeof(vdesc));
    vdesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vdesc.Desc_1_1.NumParameters = src->NumParameters;
    vdesc.Desc_1_1.pParameters = params;
    vdesc.Desc_1_1.NumStaticSamplers = src->NumStaticSamplers;
    vdesc.Desc_1_1.pStaticSamplers = samplers;
    CONVERT_DISPATCH(ROOT_SIGNATURE_FLAGS, D3D12DDI, D3D12, &src->Flags,
                     &vdesc.Desc_1_1.Flags);
    hr = t12_serialize_and_create_root_signature(p, args->NodeMask, &vdesc, rs);

out:
    TR_LOG_HR(hr, "12.CreateRootSignature: params=%u samplers=%u flags=0x%x -> 0x%08lx",
           src->NumParameters, src->NumStaticSamplers, (unsigned)src->Flags,
           (unsigned long)hr);
    free(params);
    free(ranges);
    free(samplers);
    return hr;
}

VOID APIENTRY
t12_destroy_root_signature(D3D12DDI_HDEVICE device, D3D12DDI_HROOTSIGNATURE h)
{
    TRITON12_ROOTSIG *rs = (TRITON12_ROOTSIG *)h.pDrvPrivate;
    t12_settle(device);
    if (rs && rs->root_sig) {
        ID3D12RootSignature_Release(rs->root_sig);
        rs->root_sig = NULL;
    }
}

/* PSO / list-side accessors shared with triton_list12.c. */
ID3D12RootSignature *
triton12_root_sig(D3D12DDI_HROOTSIGNATURE h)
{
    TRITON12_ROOTSIG *rs = (TRITON12_ROOTSIG *)h.pDrvPrivate;
    return rs ? rs->root_sig : NULL;
}

ID3D12PipelineState *
triton12_pso(D3D12DDI_HPIPELINESTATE h)
{
    TRITON12_PSO *p = (TRITON12_PSO *)h.pDrvPrivate;
    return p ? p->pso : NULL;
}

/* ---------- PSO ---------- */


static void
t12_shader_bytecode(D3D12DDI_HSHADER h, D3D12_SHADER_BYTECODE *out)
{
    PTRITON12_SHADER s = (PTRITON12_SHADER)h.pDrvPrivate;
    out->pShaderBytecode = (s && s->container) ? s->container : NULL;
    out->BytecodeLength  = (s && s->container) ? s->size : 0;
}

/* Append one {type, payload} record to a pipeline-state stream, laid out
 * as CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT does: the record starts
 * pointer-aligned, the payload at its own alignment. */
static void
t12_stream_put(unsigned char *buf, SIZE_T *off,
               D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type,
               const void *payload, SIZE_T size, SIZE_T align)
{
    SIZE_T at = (*off + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
    memcpy(buf + at, &type, sizeof(type));
    at = (at + sizeof(type) + align - 1) & ~(align - 1);
    memcpy(buf + at, payload, size);
    *off = (at + size + sizeof(void *) - 1) & ~(sizeof(void *) - 1);
}

/* A graphics PSO the graphics-desc form cannot carry -- mesh/amplification
 * stages, or the depth-bounds enable that lives only in
 * D3D12_DEPTH_STENCIL_DESC1 -- goes to the host as a subobject stream
 * (CreatePipelineState) built from the same assembled desc.
 * With ms set the mesh stages replace the vertex stages. */
static HRESULT
t12_create_stream_pipeline_state(TRITON12_DEVICE_CORE *p,
                                 const D3D12_GRAPHICS_PIPELINE_STATE_DESC *gd,
                                 const D3D12_SHADER_BYTECODE *as,
                                 const D3D12_SHADER_BYTECODE *ms,
                                 BOOL depth_bounds, TRITON12_PSO *pso)
{
    unsigned char buf[2048];
    SIZE_T off = 0;
#define PUT(tag, ptr, T) \
    t12_stream_put(buf, &off, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##tag, \
                   (ptr), sizeof(T), __alignof(T))
#define PUT_SHADER(tag, bc) \
    do { if ((bc)->pShaderBytecode) PUT(tag, (bc), D3D12_SHADER_BYTECODE); } while (0)
    PUT(ROOT_SIGNATURE, &gd->pRootSignature, ID3D12RootSignature *);
    if (ms) {
        PUT_SHADER(AS, as);
        PUT_SHADER(MS, ms);
    } else {
        PUT_SHADER(VS, &gd->VS);
        PUT_SHADER(HS, &gd->HS);
        PUT_SHADER(DS, &gd->DS);
        PUT_SHADER(GS, &gd->GS);
        if (gd->StreamOutput.NumEntries)
            PUT(STREAM_OUTPUT, &gd->StreamOutput, D3D12_STREAM_OUTPUT_DESC);
        if (gd->InputLayout.NumElements)
            PUT(INPUT_LAYOUT, &gd->InputLayout, D3D12_INPUT_LAYOUT_DESC);
        PUT(IB_STRIP_CUT_VALUE, &gd->IBStripCutValue,
            D3D12_INDEX_BUFFER_STRIP_CUT_VALUE);
    }
    PUT_SHADER(PS, &gd->PS);
    PUT(BLEND, &gd->BlendState, D3D12_BLEND_DESC);
    PUT(SAMPLE_MASK, &gd->SampleMask, UINT);
    PUT(RASTERIZER, &gd->RasterizerState, D3D12_RASTERIZER_DESC);
    if (depth_bounds) {
        D3D12_DEPTH_STENCIL_DESC1 ds1;
        memset(&ds1, 0, sizeof(ds1));
        ds1.DepthEnable      = gd->DepthStencilState.DepthEnable;
        ds1.DepthWriteMask   = gd->DepthStencilState.DepthWriteMask;
        ds1.DepthFunc        = gd->DepthStencilState.DepthFunc;
        ds1.StencilEnable    = gd->DepthStencilState.StencilEnable;
        ds1.StencilReadMask  = gd->DepthStencilState.StencilReadMask;
        ds1.StencilWriteMask = gd->DepthStencilState.StencilWriteMask;
        ds1.FrontFace        = gd->DepthStencilState.FrontFace;
        ds1.BackFace         = gd->DepthStencilState.BackFace;
        ds1.DepthBoundsTestEnable = TRUE;
        PUT(DEPTH_STENCIL1, &ds1, D3D12_DEPTH_STENCIL_DESC1);
    } else {
        PUT(DEPTH_STENCIL, &gd->DepthStencilState, D3D12_DEPTH_STENCIL_DESC);
    }
    PUT(PRIMITIVE_TOPOLOGY, &gd->PrimitiveTopologyType, D3D12_PRIMITIVE_TOPOLOGY_TYPE);
    {
        struct D3D12_RT_FORMAT_ARRAY rts;
        memset(&rts, 0, sizeof(rts));
        rts.NumRenderTargets = gd->NumRenderTargets;
        for (UINT i = 0; i < 8; i++)
            rts.RTFormats[i] = gd->RTVFormats[i];
        t12_stream_put(buf, &off, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS,
                       &rts, sizeof(rts), __alignof(UINT));
    }
    PUT(DEPTH_STENCIL_FORMAT, &gd->DSVFormat, DXGI_FORMAT);
    PUT(SAMPLE_DESC, &gd->SampleDesc, DXGI_SAMPLE_DESC);
    PUT(NODE_MASK, &gd->NodeMask, UINT);
#undef PUT_SHADER
#undef PUT

    D3D12_PIPELINE_STATE_STREAM_DESC sd;
    sd.SizeInBytes = off;
    sd.pPipelineStateSubobjectStream = buf;
    HRESULT hr = ID3D12Device14_CreatePipelineState(
        p->device, &sd, &IID_ID3D12PipelineState, (void **)&pso->pso);
    TR_LOG_HR(hr, "12.CreatePipelineState(stream): mesh=%d bounds=%d rts=%u "
           "stream=%zu -> 0x%08lx", (int)(ms != NULL), (int)depth_bounds,
           gd->NumRenderTargets, (size_t)off, (unsigned long)hr);
    return hr;
}


/* args75: the _0075 arguments args begins, which name the mesh and
 * amplification stages. */
HRESULT
t12_create_pipeline_state_impl(D3D12DDI_HDEVICE device,
                               const D3D12DDIARG_CREATE_PIPELINE_STATE_0010 *args,
                               const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *args75,
                               D3D12DDI_HPIPELINESTATE pipeline_state,
                               D3D12DDI_HRTPIPELINESTATE rt_pipeline_state)
{
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    TRITON12_PSO *pso = (TRITON12_PSO *)pipeline_state.pDrvPrivate;
    (void)rt_pipeline_state;
    memset(pso, 0, sizeof(*pso));

    HRESULT hr;
    PTRITON12_SHADER cs = (PTRITON12_SHADER)args->hComputeShader.pDrvPrivate;
    if (cs && cs->container) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd;
        memset(&cd, 0, sizeof(cd));
        cd.pRootSignature = triton12_root_sig(args->hRootSignature);
        cd.CS.pShaderBytecode = cs->container;
        cd.CS.BytecodeLength  = cs->size;
        hr = ID3D12Device14_CreateComputePipelineState(
            p->device, &cd, &IID_ID3D12PipelineState, (void **)&pso->pso);
        TR_LOG_HR(hr, "12.CreatePipelineState(compute) -> 0x%08lx", (unsigned long)hr);
        return hr;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;
    memset(&gd, 0, sizeof(gd));
    gd.pRootSignature = triton12_root_sig(args->hRootSignature);
    t12_shader_bytecode(args->hVertexShader,   &gd.VS);
    t12_shader_bytecode(args->hPixelShader,    &gd.PS);
    t12_shader_bytecode(args->hDomainShader,   &gd.DS);
    t12_shader_bytecode(args->hHullShader,     &gd.HS);
    t12_shader_bytecode(args->hGeometryShader, &gd.GS);

    const TRITON12_BLEND *b = (const TRITON12_BLEND *)args->hBlendState.pDrvPrivate;
    if (b) {
        CONVERT_DISPATCH(BLEND_DESC, D3D12DDI, D3D12, &b->d, &gd.BlendState);
    } else {
        gd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    }
    gd.SampleMask = args->SampleMask;

    const TRITON12_RASTER *r = (const TRITON12_RASTER *)args->hRasterizerState.pDrvPrivate;
    if (r) {
        CONVERT_DISPATCH(RASTERIZER_DESC, D3D12DDI, D3D12, &r->d, &gd.RasterizerState);
    } else {
        gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gd.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        gd.RasterizerState.DepthClipEnable = TRUE;
    }

    const TRITON12_DS *ds = (const TRITON12_DS *)args->hDepthStencilState.pDrvPrivate;
    if (ds)
        CONVERT_DISPATCH(DEPTH_STENCIL_DESC, D3D12DDI, D3D12, &ds->d,
                         &gd.DepthStencilState);

    /* The input layout: the elements by the semantics of the registers the
     * vertex shader reads, of which the DDI names the registers alone. */
    D3D12_INPUT_ELEMENT_DESC elems[32];
    const TRITON12_ELAYOUT *el = args->hElementLayout.pDrvPrivate;
    const TRITON12_SHADER *vs = args->hVertexShader.pDrvPrivate;
    if (el && el->num_elements && vs && vs->container) {
        if (!vs->inputs)
            return E_INVALIDARG;
        UINT n = 0;
        for (UINT i = 0; i < el->num_elements; i++) {
            const D3D12DDIARG_INPUT_ELEMENT_DESC *se = &el->elements[i];
            UINT semantic_index = 0;
            const char *name = triton_dxil_input_semantic(vs->inputs, se->InputRegister, &semantic_index);
            if (!name)
                continue; /* register unused by this VS */
            elems[n].SemanticName = name;
            elems[n].SemanticIndex = semantic_index;
            elems[n].Format = se->Format;
            elems[n].InputSlot = se->InputSlot;
            elems[n].AlignedByteOffset = se->AlignedByteOffset;
            elems[n].InputSlotClass =
                (D3D12_INPUT_CLASSIFICATION)se->InputSlotClass;
            elems[n].InstanceDataStepRate = se->InstanceDataStepRate;
            n++;
        }
        gd.InputLayout.pInputElementDescs = elems;
        gd.InputLayout.NumElements = n;
    }
    gd.IBStripCutValue = (D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)args->IBStripCutValue;
    gd.PrimitiveTopologyType =
        (D3D12_PRIMITIVE_TOPOLOGY_TYPE)args->PrimitiveTopologyType;
    gd.NumRenderTargets = args->NumRenderTargets;
    for (int i = 0; i < 8; i++)
        gd.RTVFormats[i] = args->RTVFormats[i];
    gd.DSVFormat = args->DSVFormat;
    gd.SampleDesc = args->SampleDesc;
    gd.NodeMask = args->NodeMask;

    const BOOL depth_bounds = ds && ds->d.DepthBoundsTestEnable;
    gd.SampleMask = triton12_wa_pso_sample_mask(&p->wa, &gd);
    if (args75 && (args75->hMeshShader.pDrvPrivate ||
                   args75->hAmplificationShader.pDrvPrivate)) {
        D3D12_SHADER_BYTECODE as, ms;
        t12_shader_bytecode(args75->hAmplificationShader, &as);
        t12_shader_bytecode(args75->hMeshShader, &ms);
        hr = ms.pShaderBytecode
           ? t12_create_stream_pipeline_state(p, &gd, &as, &ms, depth_bounds, pso)
           : E_INVALIDARG;
        return hr;
    }

    /* Stream output, declared with the geometry shader and named from the
     * outputs of the last stage before the rasterizer: triton_shader12.c. */
    const TRITON12_SHADER *so_gs =
        (const TRITON12_SHADER *)args->hGeometryShader.pDrvPrivate;
    const TRITON12_SHADER *so_src = so_gs && so_gs->container ? so_gs
        : args->hDomainShader.pDrvPrivate
        ? (const TRITON12_SHADER *)args->hDomainShader.pDrvPrivate
        : (const TRITON12_SHADER *)args->hVertexShader.pDrvPrivate;
    void *so_free = NULL;
    TritonDxilInputSig *so_outputs = NULL;
    hr = triton12_pso_stream_output(&p->wa, so_gs, so_src, &gd.StreamOutput,
                                    &so_free, &so_outputs);
    if (FAILED(hr))
        return hr;

    if (depth_bounds) {
        hr = t12_create_stream_pipeline_state(p, &gd, NULL, NULL, TRUE, pso);
    } else {
        hr = ID3D12Device14_CreateGraphicsPipelineState(
            p->device, &gd, &IID_ID3D12PipelineState, (void **)&pso->pso);
        TR_LOG_HR(hr, "12.CreatePipelineState(graphics): rts=%u rtv0=%d dsv=%d "
               "samples=%u forced=%u -> 0x%08lx",
               args->NumRenderTargets, (int)gd.RTVFormats[0], (int)gd.DSVFormat,
               gd.SampleDesc.Count, gd.RasterizerState.ForcedSampleCount,
               (unsigned long)hr);
    }
    free(so_free);
    triton_dxil_free_input_sig(so_outputs);
    return hr;
}

VOID APIENTRY
t12_destroy_pipeline_state(D3D12DDI_HDEVICE device, D3D12DDI_HPIPELINESTATE h)
{
    TRITON12_PSO *pso = (TRITON12_PSO *)h.pDrvPrivate;
    t12_settle(device);
    if (pso && pso->pso) {
        ID3D12PipelineState_Release(pso->pso);
        pso->pso = NULL;
    }
}

/* Mesh stages are DXIL-only, which the host takes verbatim; no signature
 * rebuild is involved. */
VOID APIENTRY
t12_create_mesh_shader(D3D12DDI_HDEVICE device,
                       const D3D12DDIARG_CREATE_SHADER_0026 *args,
                       D3D12DDI_HSHADER shader)
{
    t12_create_shader_common(T12_SHADER_0010(args), shader, "ms");
}

VOID APIENTRY
t12_create_amplification_shader(D3D12DDI_HDEVICE device,
                                const D3D12DDIARG_CREATE_SHADER_0026 *args,
                                D3D12DDI_HSHADER shader)
{
    t12_create_shader_common(T12_SHADER_0010(args), shader, "as");
}


/* A geometry shader with stream output: the shader itself as any other
 * (none for a stream-output-only one), and the declaration kept for the
 * pipeline states built on it.  Every _0026 field the shader part reads
 * sits where the _0010 one does. */
void
t12_create_gs_with_so_common(D3D12DDI_HDEVICE device,
                             const D3D12DDIARG_CREATE_SHADER_0010 *shader,
                             const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *decl,
                             UINT num_entries, const UINT *strides, UINT num_strides,
                             UINT rasterized_stream, D3D12DDI_HSHADER shader_handle)
{
    t12_create_shader_common(shader, shader_handle, "gs+so");
    PTRITON12_SHADER s = (PTRITON12_SHADER)shader_handle.pDrvPrivate;
    if (!s)
        return;
    /* A shader without its declaration would draw without stream output:
     * the create fails instead (the DDI reports it through the device). */
    TRITON12_DEVICE_CORE *p = triton12_core(device);
    HRESULT hr = S_OK;
    if (num_entries > T12_SO_DECL_MAX || num_strides > D3D12_SO_BUFFER_SLOT_COUNT) {
        TR_LOG("12.CreateGeometryShaderWithStreamOutput: %u entries, %u strides",
               num_entries, num_strides);
        hr = E_INVALIDARG;
    } else if (num_entries) {
        s->so_decl = malloc(num_entries * sizeof(*decl));
        if (!s->so_decl)
            hr = E_OUTOFMEMORY;
    }
    if (FAILED(hr)) {
        p->um_callbacks->pfnSetErrorCb(p->rt_device, hr);
        return;
    }
    if (num_entries) {
        memcpy(s->so_decl, decl, num_entries * sizeof(*decl));
    }
    s->so_decl_count = num_entries;
    if (num_strides)
        memcpy(s->so_strides, strides, num_strides * sizeof(UINT));
    s->so_stride_count = num_strides;
    s->so_rasterized_stream = rasterized_stream;
    s->has_so = TRUE;
}


/* The runtime stores pipeline descriptions and bytecode. LibraryReference is
 * a cache hint. The host caches compiled shaders, so the driver's
 * contribution to the library can be empty. Accept an empty blob and
 * serialize zero bytes. Failing these calls causes device removal. */
SIZE_T APIENTRY
t12_calc_private_pipeline_library_size(D3D12DDI_HDEVICE device,
                                       const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *args)
{
    (void)device;
    (void)args;
    return sizeof(UINT64);
}

HRESULT APIENTRY
t12_create_pipeline_library(D3D12DDI_HDEVICE device,
                            const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *args,
                            D3D12DDI_HPIPELINELIBRARY library)
{
    (void)device;
    (void)args;
    (void)library;
    return S_OK;
}

VOID APIENTRY
t12_destroy_pipeline_library(D3D12DDI_HDEVICE device, D3D12DDI_HPIPELINELIBRARY library)
{
    (void)device;
    (void)library;
}

HRESULT APIENTRY
t12_add_pipeline_state_to_library(D3D12DDI_HDEVICE device, D3D12DDI_HPIPELINELIBRARY library,
                                  D3D12DDI_HPIPELINESTATE pipeline_state, UINT pipeline_index)
{
    (void)device;
    (void)library;
    (void)pipeline_state;
    (void)pipeline_index;
    return S_OK;
}

SIZE_T APIENTRY
t12_calc_serialized_library_size(D3D12DDI_HDEVICE device, D3D12DDI_HPIPELINELIBRARY library)
{
    (void)device;
    (void)library;
    return 0;
}

HRESULT APIENTRY
t12_serialize_library(D3D12DDI_HDEVICE device, D3D12DDI_HPIPELINELIBRARY library, VOID *blob)
{
    (void)device;
    (void)library;
    (void)blob;
    return S_OK;
}
