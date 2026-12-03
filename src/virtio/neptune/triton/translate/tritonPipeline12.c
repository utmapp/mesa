/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * D3D12 DDI pipeline objects: shaders, fixed-function state objects,
 * root signatures, PSOs:
 *  - shader creates rebuild a full DXBC container from the DDI's driver
 *    bytecode + IO signatures via tritonBuildDxbc (the D3D11 synthetic-
 *    container machinery) and store it;
 *  - state creates store the DDI desc verbatim;
 *  - root-signature create converts the deserialized DDI 1.1 struct to
 *    the API 1.1 desc and serializes it with the implementation's own
 *    serializer (pfnSerializeVersionedRootSignature) before
 *    CreateRootSignature;
 *  - PSO create assembles the API graphics/compute desc from the stored
 *    pieces and forwards to the inner device.
 */

#include "tritonCore12.h"
#include "tritonWa12.h"
#include "tritonDdiMacros.h"
#include "tritonConvert12.h"
#include "triton_log.h"

#include "tritonDxbc.h"
#include "tritonDxil.h"

/* ---------- shaders ---------- */


VOID APIENTRY
t12CreatePixelShader(D3D12DDI_HDEVICE hDevice,
                     const D3D12DDIARG_CREATE_SHADER_0010 *pArgs,
                     D3D12DDI_HSHADER hShader)
{ t12CreateShaderCommon(&triton12Core(hDevice)->Wa, pArgs, hShader, "ps", 0); }

VOID APIENTRY
t12CreateGeometryShader(D3D12DDI_HDEVICE hDevice,
                        const D3D12DDIARG_CREATE_SHADER_0010 *pArgs,
                        D3D12DDI_HSHADER hShader)
{ t12CreateShaderCommon(&triton12Core(hDevice)->Wa, pArgs, hShader, "gs", 0); }

VOID APIENTRY
t12CreateComputeShader(D3D12DDI_HDEVICE hDevice,
                       const D3D12DDIARG_CREATE_SHADER_0010 *pArgs,
                       D3D12DDI_HSHADER hShader)
{ t12CreateShaderCommon(&triton12Core(hDevice)->Wa, pArgs, hShader, "cs", 0); }

VOID APIENTRY
t12CreateHullShader(D3D12DDI_HDEVICE hDevice,
                    const D3D12DDIARG_CREATE_SHADER_0010 *pArgs,
                    D3D12DDI_HSHADER hShader)
{ t12CreateShaderCommon(&triton12Core(hDevice)->Wa, pArgs, hShader, "hs", 1); }

VOID APIENTRY
t12CreateDomainShader(D3D12DDI_HDEVICE hDevice,
                      const D3D12DDIARG_CREATE_SHADER_0010 *pArgs,
                      D3D12DDI_HSHADER hShader)
{ t12CreateShaderCommon(&triton12Core(hDevice)->Wa, pArgs, hShader, "ds", 1); }


/* ---------- fixed-function state objects (desc stores) ---------- */


VOID APIENTRY
t12CreateElementLayout(D3D12DDI_HDEVICE hDevice,
                       const D3D12DDIARG_CREATEELEMENTLAYOUT_0010 *pArgs,
                       D3D12DDI_HELEMENTLAYOUT hLayout)
{
    TRITON12_ELAYOUT *e = (TRITON12_ELAYOUT *)hLayout.pDrvPrivate;
    (void)hDevice;
    if (!e)
        return;
    memset(e, 0, sizeof(*e));
    if (!pArgs || !pArgs->pVertexElements)
        return;
    e->NumElements = pArgs->NumElements > 32 ? 32 : pArgs->NumElements;
    memcpy(e->Elements, pArgs->pVertexElements,
           e->NumElements * sizeof(e->Elements[0]));
    if (pArgs->NumElements > 32)
        TR_LOG("12.CreateElementLayout: %u elements TRUNCATED to 32",
               pArgs->NumElements);
}

VOID APIENTRY
t12DestroyElementLayout(D3D12DDI_HDEVICE hDevice, D3D12DDI_HELEMENTLAYOUT h)
{ (void)hDevice; (void)h; }


VOID APIENTRY
t12CreateBlendState(D3D12DDI_HDEVICE hDevice,
                    const D3D12DDI_BLEND_DESC_0010 *pDesc,
                    D3D12DDI_HBLENDSTATE hState)
{
    TRITON12_BLEND *b = (TRITON12_BLEND *)hState.pDrvPrivate;
    (void)hDevice;
    if (b && pDesc)
        b->d = *pDesc;
}

VOID APIENTRY
t12DestroyBlendState(D3D12DDI_HDEVICE hDevice, D3D12DDI_HBLENDSTATE h)
{ (void)hDevice; (void)h; }


VOID APIENTRY
t12CreateDepthStencilState(D3D12DDI_HDEVICE hDevice,
                           const D3D12DDI_DEPTH_STENCIL_DESC_0010 *pDesc,
                           D3D12DDI_HDEPTHSTENCILSTATE hState)
{
    TRITON12_DS *s = (TRITON12_DS *)hState.pDrvPrivate;
    (void)hDevice;
    if (!s)
        return;
    memset(s, 0, sizeof(*s));
    if (pDesc)
        upconvert_DEPTH_STENCIL_DESC_0025(pDesc, &s->d);
}


VOID APIENTRY
t12CreateDepthStencilState0025(D3D12DDI_HDEVICE hDevice,
                               const D3D12DDI_DEPTH_STENCIL_DESC_0025 *pDesc,
                               D3D12DDI_HDEPTHSTENCILSTATE hState)
{
    TRITON12_DS *s = (TRITON12_DS *)hState.pDrvPrivate;
    (void)hDevice;
    if (s && pDesc)
        s->d = *pDesc;
}

VOID APIENTRY
t12DestroyDepthStencilState(D3D12DDI_HDEVICE hDevice, D3D12DDI_HDEPTHSTENCILSTATE h)
{ (void)hDevice; (void)h; }


VOID APIENTRY
t12CreateRasterizerState(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDI_RASTERIZER_DESC_0010 *pDesc,
                         D3D12DDI_HRASTERIZERSTATE hState)
{
    TRITON12_RASTER *r = (TRITON12_RASTER *)hState.pDrvPrivate;
    (void)hDevice;
    if (r && pDesc)
        r->d = *pDesc;
}

VOID APIENTRY
t12DestroyRasterizerState(D3D12DDI_HDEVICE hDevice, D3D12DDI_HRASTERIZERSTATE h)
{ (void)hDevice; (void)h; }

/* ---------- root signature ---------- */


/* Serialize vdesc with the serializer of the implementation under the
 * driver (pfnSerializeVersionedRootSignature) and create its root signature
 * from the blob, so the blob it is given is always one it wrote itself. */
static HRESULT
t12SerializeAndCreateRootSignature(TRITON12_DEVICE_CORE *p, UINT nodeMask,
                                   const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *vdesc,
                                   TRITON12_ROOTSIG *rs)
{
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = p->pfnSerializeVersionedRootSignature(vdesc, &blob, &err);
    if (FAILED(hr))
        TR_LOG("12.CreateRootSignature: version %d serialize failed 0x%08lx (%s)",
               (int)vdesc->Version, (unsigned long)hr,
               err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
    if (SUCCEEDED(hr) && blob)
        hr = ID3D12Device14_CreateRootSignature(
            p->pDev, nodeMask, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature,
            (void **)&rs->pRS);
    if (blob) ID3D10Blob_Release(blob);
    if (err)  ID3D10Blob_Release(err);
    return hr;
}

/* The DDI hands the deserialized root signature in its 1.1 form, whose
 * structs mirror the API *1 structs field for field (range and descriptor
 * flags included), so it goes to the host as 1.1. */
HRESULT APIENTRY
t12CreateRootSignature(D3D12DDI_HDEVICE hDevice,
                       const D3D12DDIARG_CREATE_ROOT_SIGNATURE_0013 *pArgs,
                       D3D12DDI_HROOTSIGNATURE hRootSignature)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_ROOTSIG *rs = (TRITON12_ROOTSIG *)hRootSignature.pDrvPrivate;
    if (!pArgs->pRootSignature_1_1)
        return E_INVALIDARG;
    memset(rs, 0, sizeof(*rs));

    const D3D12DDI_ROOT_SIGNATURE_0013 *src = pArgs->pRootSignature_1_1;
    D3D12_ROOT_PARAMETER1 *params = NULL;
    D3D12_DESCRIPTOR_RANGE1 *ranges = NULL;
    D3D12_STATIC_SAMPLER_DESC *samplers = NULL;
    HRESULT hr = E_OUTOFMEMORY;

    UINT totalRanges = 0;
    for (UINT i = 0; i < src->NumParameters; i++)
        if (src->pRootParameters[i].ParameterType ==
            D3D12DDI_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
            totalRanges += src->pRootParameters[i].DescriptorTable.NumDescriptorRanges;

    if (src->NumParameters &&
        !(params = (D3D12_ROOT_PARAMETER1 *)calloc(src->NumParameters,
                                                   sizeof(*params))))
        goto out;
    if (totalRanges &&
        !(ranges = (D3D12_DESCRIPTOR_RANGE1 *)calloc(totalRanges,
                                                     sizeof(*ranges))))
        goto out;
    if (src->NumStaticSamplers &&
        !(samplers = (D3D12_STATIC_SAMPLER_DESC *)calloc(src->NumStaticSamplers,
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
    hr = t12SerializeAndCreateRootSignature(p, pArgs->NodeMask, &vdesc, rs);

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
t12DestroyRootSignature(D3D12DDI_HDEVICE hDevice, D3D12DDI_HROOTSIGNATURE h)
{
    TRITON12_ROOTSIG *rs = (TRITON12_ROOTSIG *)h.pDrvPrivate;
    t12Settle(hDevice);
    if (rs && rs->pRS) {
        ID3D12RootSignature_Release(rs->pRS);
        rs->pRS = NULL;
    }
}

/* PSO / list-side accessors shared with tritonList12.c. */
ID3D12RootSignature *
triton12RootSig(D3D12DDI_HROOTSIGNATURE h)
{
    TRITON12_ROOTSIG *rs = (TRITON12_ROOTSIG *)h.pDrvPrivate;
    return rs ? rs->pRS : NULL;
}

ID3D12PipelineState *
triton12Pso(D3D12DDI_HPIPELINESTATE h)
{
    TRITON12_PSO *p = (TRITON12_PSO *)h.pDrvPrivate;
    return p ? p->pPSO : NULL;
}

/* ---------- PSO ---------- */


static void
t12ShaderBytecode(D3D12DDI_HSHADER h, D3D12_SHADER_BYTECODE *out)
{
    PTRITON12_SHADER s = (PTRITON12_SHADER)h.pDrvPrivate;
    out->pShaderBytecode = (s && s->pDxbc) ? s->pDxbc : NULL;
    out->BytecodeLength  = (s && s->pDxbc) ? s->cbDxbc : 0;
}

/* Append one {type, payload} record to a pipeline-state stream, laid out
 * as CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT does: the record starts
 * pointer-aligned, the payload at its own alignment. */
static void
t12StreamPut(unsigned char *buf, SIZE_T *off,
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
t12CreateStreamPipelineState(TRITON12_DEVICE_CORE *p,
                             const D3D12_GRAPHICS_PIPELINE_STATE_DESC *gd,
                             const D3D12_SHADER_BYTECODE *as,
                             const D3D12_SHADER_BYTECODE *ms,
                             BOOL depthBounds, TRITON12_PSO *pso)
{
    unsigned char buf[2048];
    SIZE_T off = 0;
#define PUT(tag, ptr, T) \
    t12StreamPut(buf, &off, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_##tag, \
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
    if (depthBounds) {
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
        t12StreamPut(buf, &off, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS,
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
        p->pDev, &sd, &IID_ID3D12PipelineState, (void **)&pso->pPSO);
    TR_LOG_HR(hr, "12.CreatePipelineState(stream): mesh=%d bounds=%d rts=%u "
           "stream=%zu -> 0x%08lx", (int)(ms != NULL), (int)depthBounds,
           gd->NumRenderTargets, (size_t)off, (unsigned long)hr);
    return hr;
}


/* pArgs75 names the mesh/amplification stages when the runtime asked
 * through the _0075 slot; NULL from the _0022 table. */
HRESULT
t12CreatePipelineStateImpl(D3D12DDI_HDEVICE hDevice,
                           const D3D12DDIARG_CREATE_PIPELINE_STATE_0010 *pArgs,
                           const D3D12DDIARG_CREATE_PIPELINE_STATE_0075 *pArgs75,
                           D3D12DDI_HPIPELINESTATE hPipelineState,
                           D3D12DDI_HRTPIPELINESTATE hRTPipelineState)
{
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    TRITON12_PSO *pso = (TRITON12_PSO *)hPipelineState.pDrvPrivate;
    (void)hRTPipelineState;
    memset(pso, 0, sizeof(*pso));

    HRESULT hr;
    PTRITON12_SHADER cs = (PTRITON12_SHADER)pArgs->hComputeShader.pDrvPrivate;
    if (cs && cs->pDxbc) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd;
        memset(&cd, 0, sizeof(cd));
        cd.pRootSignature = triton12RootSig(pArgs->hRootSignature);
        cd.CS.pShaderBytecode = cs->pDxbc;
        cd.CS.BytecodeLength  = cs->cbDxbc;
        hr = ID3D12Device14_CreateComputePipelineState(
            p->pDev, &cd, &IID_ID3D12PipelineState, (void **)&pso->pPSO);
        TR_LOG_HR(hr, "12.CreatePipelineState(compute) -> 0x%08lx", (unsigned long)hr);
        return hr;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;
    memset(&gd, 0, sizeof(gd));
    gd.pRootSignature = triton12RootSig(pArgs->hRootSignature);
    t12ShaderBytecode(pArgs->hVertexShader,   &gd.VS);
    t12ShaderBytecode(pArgs->hPixelShader,    &gd.PS);
    t12ShaderBytecode(pArgs->hDomainShader,   &gd.DS);
    t12ShaderBytecode(pArgs->hHullShader,     &gd.HS);
    t12ShaderBytecode(pArgs->hGeometryShader, &gd.GS);

    const TRITON12_BLEND *b = (const TRITON12_BLEND *)pArgs->hBlendState.pDrvPrivate;
    if (b) {
        CONVERT_DISPATCH(BLEND_DESC, D3D12DDI, D3D12, &b->d, &gd.BlendState);
    } else {
        gd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    }
    gd.SampleMask = pArgs->SampleMask;

    const TRITON12_RASTER *r = (const TRITON12_RASTER *)pArgs->hRasterizerState.pDrvPrivate;
    if (r) {
        CONVERT_DISPATCH(RASTERIZER_DESC, D3D12DDI, D3D12, &r->d, &gd.RasterizerState);
    } else {
        gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gd.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
        gd.RasterizerState.DepthClipEnable = TRUE;
    }

    const TRITON12_DS *ds = (const TRITON12_DS *)pArgs->hDepthStencilState.pDrvPrivate;
    if (ds)
        CONVERT_DISPATCH(DEPTH_STENCIL_DESC, D3D12DDI, D3D12, &ds->d,
                         &gd.DepthStencilState);

    /* Input layout: each element's InputRegister named from the stored VS
     * -- its synthesized ISGN for DXBC, its input-signature metadata for
     * DXIL. */
    D3D12_INPUT_ELEMENT_DESC elems[32];
    /* On the heap: too big for the stack of a pipeline-compile thread. */
    enum { VS_SIGS_MAX = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT * 2 };
    TritonDxbcSig *vsSigs = NULL;
    const TRITON12_ELAYOUT *el =
        (const TRITON12_ELAYOUT *)pArgs->hElementLayout.pDrvPrivate;
    PTRITON12_SHADER vsForIsgn =
        (PTRITON12_SHADER)pArgs->hVertexShader.pDrvPrivate;
    if (el && el->NumElements && vsForIsgn && vsForIsgn->pDxbc) {
        if (vsForIsgn->IsDxil && !vsForIsgn->pDxilInputs)
            return E_INVALIDARG;
        UINT cVsSigs = 0;
        if (!vsForIsgn->IsDxil) {
            vsSigs = (TritonDxbcSig *)HeapAlloc(GetProcessHeap(), 0,
                                                VS_SIGS_MAX * sizeof(*vsSigs));
            if (!vsSigs)
                return E_OUTOFMEMORY;
            cVsSigs = tritonDxbcParseSig(vsForIsgn->pDxbc, vsForIsgn->cbDxbc,
                                         TRUE, vsSigs, VS_SIGS_MAX);
        }
        UINT n = 0;
        for (UINT i = 0; i < el->NumElements && n < 32; i++) {
            const D3D12DDIARG_INPUT_ELEMENT_DESC *se = &el->Elements[i];
            UINT semIdx = 0;
            const char *name = NULL;
            if (vsForIsgn->IsDxil) {
                name = tritonDxilInputSemantic(vsForIsgn->pDxilInputs,
                                               se->InputRegister, &semIdx);
            } else {
                for (UINT k = 0; k < cVsSigs; k++) {
                    if (vsSigs[k].Register != se->InputRegister)
                        continue;
                    name = vsSigs[k].Name;
                    semIdx = vsSigs[k].SemanticIndex;
                    break;
                }
            }
            if (!name)
                continue; /* register unused by this VS */
            elems[n].SemanticName = name;
            elems[n].SemanticIndex = semIdx;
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
    gd.IBStripCutValue = (D3D12_INDEX_BUFFER_STRIP_CUT_VALUE)pArgs->IBStripCutValue;
    gd.PrimitiveTopologyType =
        (D3D12_PRIMITIVE_TOPOLOGY_TYPE)pArgs->PrimitiveTopologyType;
    gd.NumRenderTargets = pArgs->NumRenderTargets;
    for (int i = 0; i < 8; i++)
        gd.RTVFormats[i] = pArgs->RTVFormats[i];
    gd.DSVFormat = pArgs->DSVFormat;
    gd.SampleDesc = pArgs->SampleDesc;
    gd.NodeMask = pArgs->NodeMask;

    const BOOL depthBounds = ds && ds->d.DepthBoundsTestEnable;
    gd.SampleMask = triton12_wa_pso_sample_mask(&p->Wa, &gd);
    if (pArgs75 && (pArgs75->hMeshShader.pDrvPrivate ||
                    pArgs75->hAmplificationShader.pDrvPrivate)) {
        D3D12_SHADER_BYTECODE as, ms;
        t12ShaderBytecode(pArgs75->hAmplificationShader, &as);
        t12ShaderBytecode(pArgs75->hMeshShader, &ms);
        hr = ms.pShaderBytecode
           ? t12CreateStreamPipelineState(p, &gd, &as, &ms, depthBounds, pso)
           : E_INVALIDARG;
        if (vsSigs)
            HeapFree(GetProcessHeap(), 0, vsSigs);
        return hr;
    }

    /* Stream output, declared with the geometry shader and named from the
     * outputs of the last stage before the rasterizer, and the vertex
     * shader as the host needs it for this layout: tritonShader12.c. */
    const TRITON12_SHADER *soGs =
        (const TRITON12_SHADER *)pArgs->hGeometryShader.pDrvPrivate;
    const TRITON12_SHADER *soSrc = soGs && soGs->pDxbc ? soGs
        : pArgs->hDomainShader.pDrvPrivate
        ? (const TRITON12_SHADER *)pArgs->hDomainShader.pDrvPrivate
        : (const TRITON12_SHADER *)pArgs->hVertexShader.pDrvPrivate;
    void *pSoFree = NULL;
    hr = triton12_pso_stream_output(&p->Wa, soGs, soSrc, &gd.StreamOutput,
                                    &pSoFree);
    if (FAILED(hr)) {
        if (vsSigs) HeapFree(GetProcessHeap(), 0, vsSigs);
        return hr;
    }
    void *pReconVs = triton12_wa_pso_vertex_shader(&p->Wa, vsForIsgn, el, &gd.VS);

    if (depthBounds) {
        hr = t12CreateStreamPipelineState(p, &gd, NULL, NULL, TRUE, pso);
    } else {
        hr = ID3D12Device14_CreateGraphicsPipelineState(
            p->pDev, &gd, &IID_ID3D12PipelineState, (void **)&pso->pPSO);
        TR_LOG_HR(hr, "12.CreatePipelineState(graphics): rts=%u rtv0=%d dsv=%d "
               "samples=%u forced=%u -> 0x%08lx",
               pArgs->NumRenderTargets, (int)gd.RTVFormats[0], (int)gd.DSVFormat,
               gd.SampleDesc.Count, gd.RasterizerState.ForcedSampleCount,
               (unsigned long)hr);
    }
    if (pReconVs)
        HeapFree(GetProcessHeap(), 0, pReconVs);
    if (pSoFree)
        HeapFree(GetProcessHeap(), 0, pSoFree);
    if (vsSigs)
        HeapFree(GetProcessHeap(), 0, vsSigs);
    return hr;
}

HRESULT APIENTRY
t12CreatePipelineState(D3D12DDI_HDEVICE hDevice,
                       const D3D12DDIARG_CREATE_PIPELINE_STATE_0010 *pArgs,
                       D3D12DDI_HPIPELINESTATE hPipelineState,
                       D3D12DDI_HRTPIPELINESTATE hRTPipelineState)
{
    return t12CreatePipelineStateImpl(hDevice, pArgs, NULL, hPipelineState,
                                      hRTPipelineState);
}

VOID APIENTRY
t12DestroyPipelineState(D3D12DDI_HDEVICE hDevice, D3D12DDI_HPIPELINESTATE h)
{
    TRITON12_PSO *pso = (TRITON12_PSO *)h.pDrvPrivate;
    t12Settle(hDevice);
    if (pso && pso->pPSO) {
        ID3D12PipelineState_Release(pso->pPSO);
        pso->pPSO = NULL;
    }
}

/* _0026 keeps _0010's hRootSignature / pShaderCode / IOSignatures prefix
 * (the union gains a Mesh member), so the common store reads it as-is.
 * Mesh stages are DXIL-only, which the host takes verbatim; no
 * signature rebuild is involved. */
VOID APIENTRY
t12CreateMeshShader(D3D12DDI_HDEVICE hDevice,
                    const D3D12DDIARG_CREATE_SHADER_0026 *pArgs,
                    D3D12DDI_HSHADER hShader)
{
    t12CreateShaderCommon(&triton12Core(hDevice)->Wa,
                          (const D3D12DDIARG_CREATE_SHADER_0010 *)pArgs,
                          hShader, "ms", 0);
}

VOID APIENTRY
t12CreateAmplificationShader(D3D12DDI_HDEVICE hDevice,
                             const D3D12DDIARG_CREATE_SHADER_0026 *pArgs,
                             D3D12DDI_HSHADER hShader)
{
    t12CreateShaderCommon(&triton12Core(hDevice)->Wa,
                          (const D3D12DDIARG_CREATE_SHADER_0010 *)pArgs,
                          hShader, "as", 0);
}


/* A geometry shader with stream output: the shader itself as any other
 * (none for a stream-output-only one), and the declaration kept for the
 * pipeline states built on it.  Every _0026 field the shader part reads
 * sits where the _0010 one does. */
void
t12CreateGsWithSoCommon(D3D12DDI_HDEVICE hDevice,
                        const D3D12DDIARG_CREATE_SHADER_0010 *pShader,
                        const D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *pDecl,
                        UINT NumEntries, const UINT *pStrides, UINT NumStrides,
                        UINT RasterizedStream, D3D12DDI_HSHADER hShader)
{
    t12CreateShaderCommon(&triton12Core(hDevice)->Wa, pShader, hShader, "gs+so", 0);
    PTRITON12_SHADER s = (PTRITON12_SHADER)hShader.pDrvPrivate;
    if (!s)
        return;
    /* A shader without its declaration would draw without stream output:
     * the create fails instead (the DDI reports it through the device). */
    TRITON12_DEVICE_CORE *p = triton12Core(hDevice);
    HRESULT hr = S_OK;
    if (NumEntries > T12_SO_DECL_MAX || NumStrides > D3D12_SO_BUFFER_SLOT_COUNT) {
        TR_LOG("12.CreateGeometryShaderWithStreamOutput: %u entries, %u strides",
               NumEntries, NumStrides);
        hr = E_INVALIDARG;
    } else if (NumEntries) {
        s->pSoDecl = (D3D12DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY *)
            HeapAlloc(GetProcessHeap(), 0, NumEntries * sizeof(*pDecl));
        if (!s->pSoDecl)
            hr = E_OUTOFMEMORY;
    }
    if (FAILED(hr)) {
        p->pUMCallbacks->pfnSetErrorCb(p->hRTDevice, hr);
        return;
    }
    if (NumEntries) {
        memcpy(s->pSoDecl, pDecl, NumEntries * sizeof(*pDecl));
    }
    s->cSoDecl = NumEntries;
    if (NumStrides)
        memcpy(s->SoStrides, pStrides, NumStrides * sizeof(UINT));
    s->cSoStrides = NumStrides;
    s->SoRasterizedStream = RasterizedStream;
    s->HasSo = TRUE;
}


VOID APIENTRY
t12CreateGsWithSo(D3D12DDI_HDEVICE hDevice,
                  const D3D12DDIARG_CREATE_GEOMETRY_SHADER_WITH_STREAM_OUTPUT_0010 *pArgs,
                  D3D12DDI_HSHADER hShader)
{
    t12CreateGsWithSoCommon(hDevice, &pArgs->CreateShader, pArgs->pOutputStreamDecl,
                            pArgs->NumEntries, pArgs->BufferStridesInBytes,
                            pArgs->NumStrides, pArgs->RasterizedStream, hShader);
}



/* Pipeline libraries.  The runtime keeps a library's pipeline descriptions
 * and bytecode in its own blob and hands each shader create a
 * LibraryReference only as a hint; the driver part of a library is a cache
 * of compiled state.  Shaders compile on the host, which keeps its own
 * cache, so the driver's part is empty: a library is created whatever blob
 * it is given (an empty one is a valid start for every application),
 * keeps nothing, and serializes to nothing.  Failing these instead makes
 * the runtime remove the device. */
SIZE_T APIENTRY
t12CalcPrivatePipelineLibrarySize(D3D12DDI_HDEVICE hDevice,
                                  const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *pArgs)
{
    (void)hDevice;
    (void)pArgs;
    return sizeof(UINT64);
}

HRESULT APIENTRY
t12CreatePipelineLibrary(D3D12DDI_HDEVICE hDevice,
                         const D3D12DDIARG_CREATE_PIPELINE_LIBRARY_0010 *pArgs,
                         D3D12DDI_HPIPELINELIBRARY hLibrary)
{
    (void)hDevice;
    (void)pArgs;
    (void)hLibrary;
    return S_OK;
}

VOID APIENTRY
t12DestroyPipelineLibrary(D3D12DDI_HDEVICE hDevice, D3D12DDI_HPIPELINELIBRARY hLibrary)
{
    (void)hDevice;
    (void)hLibrary;
}

HRESULT APIENTRY
t12AddPipelineStateToLibrary(D3D12DDI_HDEVICE hDevice, D3D12DDI_HPIPELINELIBRARY hLibrary,
                             D3D12DDI_HPIPELINESTATE hPipelineState, UINT PipelineIndex)
{
    (void)hDevice;
    (void)hLibrary;
    (void)hPipelineState;
    (void)PipelineIndex;
    return S_OK;
}

SIZE_T APIENTRY
t12CalcSerializedLibrarySize(D3D12DDI_HDEVICE hDevice, D3D12DDI_HPIPELINELIBRARY hLibrary)
{
    (void)hDevice;
    (void)hLibrary;
    return 0;
}

HRESULT APIENTRY
t12SerializeLibrary(D3D12DDI_HDEVICE hDevice, D3D12DDI_HPIPELINELIBRARY hLibrary, VOID *pBlob)
{
    (void)hDevice;
    (void)hLibrary;
    (void)pBlob;
    return S_OK;
}
