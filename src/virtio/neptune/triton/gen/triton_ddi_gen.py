#!/usr/bin/env python3
# Copyright 2026 Turing Software LLC
# SPDX-License-Identifier: MIT
"""Generates Triton's DDI translation: the entry points which only convert
their arguments and call the host API, the conversions of the structures they
take, and the unwrapping of the handles.

    triton_ddi_gen.py --outdir DIR

writes, for the D3D10/11 DDI, tritonUnwrap.h, tritonConvert.h, tritonDdiGen.h and
tritonDdiGen.c, and for the D3D12 DDI the same four with a "12" suffix.  The entry
points are written in the macros of tritonDdiMacros.h.  What cannot be described here
(creating and opening resources, shaders, queries, presentation, anything which keeps
state of its own) stays hand-written, and may still use the generated conversions.

The tables below are the whole input: handles, structures and entry points, once per
DDI (FAMILIES at the end).
"""

import argparse
import os

# ---------------------------------------------------------------------------
# Handles: (DDI handle type, unwrapped type) -> (driver structure, expression).
# The expression sees the driver structure as `p`.  `nullable` handles may
# carry a NULL pDrvPrivate (the runtime unbinds with one).
# ---------------------------------------------------------------------------
UNWRAPS = [
    ("D3D10DDI_HDEVICE", "ID3D11DeviceContext1", "TRITON_DEVICE", "p->pCtx1", False),
    ("D3D10DDI_HRESOURCE", "ID3D11Buffer", "TRITON_RESOURCE", "(ID3D11Buffer *)p->pResource", True),
    ("D3D10DDI_HRESOURCE", "ID3D11Resource", "TRITON_RESOURCE", "p->pResource", True),
    ("D3D10DDI_HRENDERTARGETVIEW", "ID3D11RenderTargetView", "TRITON_RTVIEW", "p->pRTV", True),
    ("D3D10DDI_HDEPTHSTENCILVIEW", "ID3D11DepthStencilView", "TRITON_DSVIEW", "p->pDSV", True),
    ("D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView", "TRITON_SRVIEW", "p->pSRV", True),
    ("D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView", "TRITON_UAVIEW", "p->pUAV", True),
    ("D3D10DDI_HSAMPLER", "ID3D11SamplerState", "TRITON_SAMPLER", "p->pState", True),
    ("D3D10DDI_HQUERY", "ID3D11Asynchronous", "TRITON_QUERY", "(ID3D11Asynchronous *)p->pQuery", True),
    ("D3D10DDI_HQUERY", "ID3D11Predicate", "TRITON_QUERY", "(ID3D11Predicate *)p->pQuery", True),
    ("D3D10DDI_HDEPTHSTENCILSTATE", "ID3D11DepthStencilState", "TRITON_DEPTHSTENCILSTATE",
     "p->pState", True),
    ("D3D10DDI_HSHADER", "ID3D11HullShader", "TRITON_SHADER", "p->u.pHS", True),
    ("D3D10DDI_HSHADER", "ID3D11ComputeShader", "TRITON_SHADER", "p->u.pCS", True),
]

# ---------------------------------------------------------------------------
# Structures which differ between the DDI and the API in name only.
# type suffix -> (DDI prefix, API prefix, fields)
# ---------------------------------------------------------------------------
STRUCTS = {
    "VIEWPORT": ("D3D10_DDI", "D3D11",
                 ["TopLeftX", "TopLeftY", "Width", "Height", "MinDepth", "MaxDepth"]),
    "RECT": ("D3D10_DDI", "D3D11", ["left", "top", "right", "bottom"]),
    "BOX": ("D3D10_DDI", "D3D11", ["left", "top", "front", "right", "bottom", "back"]),
}

# ---------------------------------------------------------------------------
# Entry points.  Each: name (without the "triton" prefix), arguments as
# (type, name), and the body as a list of steps:
#
#   ("unused", arg)
#   ("skip_if", condition, comment)         leave when the condition holds
#   ("convert_many", SUFFIX, in, out, count, max)
#   ("convert_opt", SUFFIX, in, out)        in may be NULL; out is a pointer or NULL
#   ("unwrap", HANDLE_TYPE, OUT_TYPE, in, out)
#   ("unwrap_many", HANDLE_TYPE, OUT_TYPE, in, out, count, max)   in may be NULL (unbinds)
#   ("copy_many_or_zero", TYPE, in, out, count, max)   in may be NULL
#   ("range", start, count, max)            slots [start, start + count) of max, start < max
#   ("require", name)                       leave when the unwrapped object is NULL
#   ("invoke", OUT_TYPE, handle, method, [args])
#   ("convert", SUFFIX, in, out)            in is a structure passed by value
#   ("call", statement)                     a call into the hand-written driver
# ---------------------------------------------------------------------------
HDEV = ("D3D10DDI_HDEVICE", "hDevice")
CTX = "ID3D11DeviceContext1"
VP_MAX = "D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE"
# D3D11_1_DDI_COPY_FLAGS has TILEABLE, which D3D11_COPY_FLAGS does not.
COPY_FLAGS = "CopyFlags & (D3D11_COPY_NO_OVERWRITE | D3D11_COPY_DISCARD)"

FUNCS = [
    ("SetViewports",
     [HDEV, ("UINT", "NumViewports"), ("UINT", "ClearViewports"),
      ("const D3D10_DDI_VIEWPORT *", "pViewports")],
     [("unused", "ClearViewports"),
      ("convert_many", "VIEWPORT", "pViewports", "Viewports", "NumViewports", VP_MAX),
      ("invoke", CTX, "hDevice", "RSSetViewports", ["NumViewports", "Viewports"])]),

    ("SetScissorRects",
     [HDEV, ("UINT", "NumRects"), ("UINT", "ClearRects"),
      ("const D3D10_DDI_RECT *", "pRects")],
     [("unused", "ClearRects"),
      ("convert_many", "RECT", "pRects", "Rects", "NumRects", VP_MAX),
      ("invoke", CTX, "hDevice", "RSSetScissorRects", ["NumRects", "Rects"])]),

    ("IaSetTopology",
     [HDEV, ("D3D10_DDI_PRIMITIVE_TOPOLOGY", "Topology")],
     [("skip_if", "Topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_UNDEFINED",
       "The runtime may pass UNDEFINED during teardown; D3D11 rejects it."),
      ("invoke", CTX, "hDevice", "IASetPrimitiveTopology",
       ["(D3D11_PRIMITIVE_TOPOLOGY)Topology"])]),

    ("IaSetVertexBuffers",
     [HDEV, ("UINT", "StartSlot"), ("UINT", "NumBuffers"),
      ("const D3D10DDI_HRESOURCE *", "phBuffers"),
      ("const UINT *", "pStrides"), ("const UINT *", "pOffsets")],
     [("range", "StartSlot", "NumBuffers", "D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT"),
      ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "phBuffers", "Buffers",
       "NumBuffers", "D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT"),
      ("invoke", CTX, "hDevice", "IASetVertexBuffers",
       ["StartSlot", "NumBuffers", "Buffers", "pStrides", "pOffsets"])]),

    ("IaSetIndexBuffer",
     [HDEV, ("D3D10DDI_HRESOURCE", "hBuffer"), ("DXGI_FORMAT", "Format"),
      ("UINT", "Offset")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBuffer", "Buffer"),
      ("invoke", CTX, "hDevice", "IASetIndexBuffer", ["Buffer", "Format", "Offset"])]),

    ("Draw",
     [HDEV, ("UINT", "VertexCount"), ("UINT", "StartVertexLocation")],
     [("invoke", CTX, "hDevice", "Draw", ["VertexCount", "StartVertexLocation"])]),

    ("DrawIndexed",
     [HDEV, ("UINT", "IndexCount"), ("UINT", "StartIndexLocation"),
      ("INT", "BaseVertexLocation")],
     [("invoke", CTX, "hDevice", "DrawIndexed",
       ["IndexCount", "StartIndexLocation", "BaseVertexLocation"])]),

    ("DrawInstanced",
     [HDEV, ("UINT", "VertexCountPerInstance"), ("UINT", "InstanceCount"),
      ("UINT", "StartVertexLocation"), ("UINT", "StartInstanceLocation")],
     [("invoke", CTX, "hDevice", "DrawInstanced",
       ["VertexCountPerInstance", "InstanceCount", "StartVertexLocation",
        "StartInstanceLocation"])]),

    ("DrawIndexedInstanced",
     [HDEV, ("UINT", "IndexCountPerInstance"), ("UINT", "InstanceCount"),
      ("UINT", "StartIndexLocation"), ("INT", "BaseVertexLocation"),
      ("UINT", "StartInstanceLocation")],
     [("invoke", CTX, "hDevice", "DrawIndexedInstanced",
       ["IndexCountPerInstance", "InstanceCount", "StartIndexLocation",
        "BaseVertexLocation", "StartInstanceLocation"])]),

    ("DrawAuto", [HDEV],
     [("invoke", CTX, "hDevice", "DrawAuto", [])]),

    ("DrawInstancedIndirect",
     [HDEV, ("D3D10DDI_HRESOURCE", "hBufferForArgs"), ("UINT", "Offset")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBufferForArgs", "Buffer"),
      ("require", "Buffer"),
      ("invoke", CTX, "hDevice", "DrawInstancedIndirect", ["Buffer", "Offset"])]),

    ("DrawIndexedInstancedIndirect",
     [HDEV, ("D3D10DDI_HRESOURCE", "hBufferForArgs"), ("UINT", "Offset")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBufferForArgs", "Buffer"),
      ("require", "Buffer"),
      ("invoke", CTX, "hDevice", "DrawIndexedInstancedIndirect", ["Buffer", "Offset"])]),

    ("Dispatch",
     [HDEV, ("UINT", "X"), ("UINT", "Y"), ("UINT", "Z")],
     [("invoke", CTX, "hDevice", "Dispatch", ["X", "Y", "Z"])]),

    ("DispatchIndirect",
     [HDEV, ("D3D10DDI_HRESOURCE", "hBufferForArgs"), ("UINT", "Offset")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBufferForArgs", "Buffer"),
      ("require", "Buffer"),
      ("invoke", CTX, "hDevice", "DispatchIndirect", ["Buffer", "Offset"])]),

    ("SoSetTargets",
     [HDEV, ("UINT", "NumBuffers"), ("UINT", "ClearTargets"),
      ("const D3D10DDI_HRESOURCE *", "phBuffers"), ("const UINT *", "pOffsets")],
     # ClearTargets says how many slots past NumBuffers the runtime wants
     # unbound; SOSetTargets unbinds every slot past its count anyway.
     [("unused", "ClearTargets"),
      ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "phBuffers", "Buffers",
       "NumBuffers", "D3D11_SO_BUFFER_SLOT_COUNT"),
      ("copy_many_or_zero", "UINT", "pOffsets", "Offsets", "NumBuffers",
       "D3D11_SO_BUFFER_SLOT_COUNT"),
      ("invoke", CTX, "hDevice", "SOSetTargets", ["NumBuffers", "Buffers", "Offsets"])]),

    ("ClearRenderTargetView",
     [HDEV, ("D3D10DDI_HRENDERTARGETVIEW", "hRenderTargetView"), ("FLOAT", "ColorRGBA[4]")],
     [("unwrap", "D3D10DDI_HRENDERTARGETVIEW", "ID3D11RenderTargetView",
       "hRenderTargetView", "View"),
      ("require", "View"),
      ("invoke", CTX, "hDevice", "ClearRenderTargetView", ["View", "ColorRGBA"])]),

    ("ClearDepthStencilView",
     [HDEV, ("D3D10DDI_HDEPTHSTENCILVIEW", "hDepthStencilView"), ("UINT", "Flags"),
      ("FLOAT", "Depth"), ("UINT8", "Stencil")],
     # The DDI's clear flags have the layout of D3D11_CLEAR_DEPTH/_STENCIL.
     [("unwrap", "D3D10DDI_HDEPTHSTENCILVIEW", "ID3D11DepthStencilView",
       "hDepthStencilView", "View"),
      ("require", "View"),
      ("invoke", CTX, "hDevice", "ClearDepthStencilView",
       ["View", "Flags", "Depth", "Stencil"])]),

    ("ClearUAVUint",
     [HDEV, ("D3D11DDI_HUNORDEREDACCESSVIEW", "hUnorderedAccessView"),
      ("const UINT", "Values[4]")],
     [("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "hUnorderedAccessView", "View"),
      ("require", "View"),
      ("invoke", CTX, "hDevice", "ClearUnorderedAccessViewUint", ["View", "Values"])]),

    ("ClearUAVFloat",
     [HDEV, ("D3D11DDI_HUNORDEREDACCESSVIEW", "hUnorderedAccessView"),
      ("const FLOAT", "Values[4]")],
     [("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "hUnorderedAccessView", "View"),
      ("require", "View"),
      ("invoke", CTX, "hDevice", "ClearUnorderedAccessViewFloat", ["View", "Values"])]),

    ("CopyStructureCount",
     [HDEV, ("D3D10DDI_HRESOURCE", "hDstBuffer"), ("UINT", "DstAlignedByteOffset"),
      ("D3D11DDI_HUNORDEREDACCESSVIEW", "hSrcView")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hDstBuffer", "Buffer"),
      ("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "hSrcView", "View"),
      ("require", "Buffer"),
      ("require", "View"),
      ("invoke", CTX, "hDevice", "CopyStructureCount",
       ["Buffer", "DstAlignedByteOffset", "View"])]),

    ("GenerateMips",
     [HDEV, ("D3D10DDI_HSHADERRESOURCEVIEW", "hShaderResourceView")],
     [("unwrap", "D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView",
       "hShaderResourceView", "View"),
      ("require", "View"),
      ("invoke", CTX, "hDevice", "GenerateMips", ["View"])]),

    ("CsSetUAVs",
     [HDEV, ("UINT", "StartSlot"), ("UINT", "NumViews"),
      ("const D3D11DDI_HUNORDEREDACCESSVIEW *", "phViews"),
      ("const UINT *", "pUAVInitialCounts")],
     [("range", "StartSlot", "NumViews", "D3D11_1_UAV_SLOT_COUNT"),
      ("unwrap_many", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "phViews", "Views", "NumViews", "D3D11_1_UAV_SLOT_COUNT"),
      ("invoke", CTX, "hDevice", "CSSetUnorderedAccessViews",
       ["StartSlot", "NumViews", "Views", "pUAVInitialCounts"])]),

    ("ResourceUpdateSubresourceUP",
     [HDEV, ("D3D10DDI_HRESOURCE", "hDstResource"), ("UINT", "DstSubresource"),
      ("const D3D10_DDI_BOX *", "pDstBox"), ("const VOID *", "pSysMemUP"),
      ("UINT", "RowPitch"), ("UINT", "DepthPitch")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("require", "Dst"),
      ("convert_opt", "BOX", "pDstBox", "DstBox"),
      ("invoke", CTX, "hDevice", "UpdateSubresource",
       ["Dst", "DstSubresource", "DstBox", "pSysMemUP", "RowPitch", "DepthPitch"])]),

    ("ResourceUpdateSubresourceUP_11_1",
     [HDEV, ("D3D10DDI_HRESOURCE", "hDstResource"), ("UINT", "DstSubresource"),
      ("const D3D10_DDI_BOX *", "pDstBox"), ("const VOID *", "pSysMemUP"),
      ("UINT", "RowPitch"), ("UINT", "DepthPitch"), ("UINT", "CopyFlags")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("require", "Dst"),
      ("convert_opt", "BOX", "pDstBox", "DstBox"),
      ("invoke", CTX, "hDevice", "UpdateSubresource1",
       ["Dst", "DstSubresource", "DstBox", "pSysMemUP", "RowPitch", "DepthPitch",
        COPY_FLAGS])]),

    ("ResourceCopy",
     [HDEV, ("D3D10DDI_HRESOURCE", "hDstResource"), ("D3D10DDI_HRESOURCE", "hSrcResource")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("require", "Dst"),
      ("require", "Src"),
      ("invoke", CTX, "hDevice", "CopyResource", ["Dst", "Src"])]),

    ("ResourceCopyRegion",
     [HDEV, ("D3D10DDI_HRESOURCE", "hDstResource"), ("UINT", "DstSubresource"),
      ("UINT", "DstX"), ("UINT", "DstY"), ("UINT", "DstZ"),
      ("D3D10DDI_HRESOURCE", "hSrcResource"), ("UINT", "SrcSubresource"),
      ("const D3D10_DDI_BOX *", "pSrcBox")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("require", "Dst"),
      ("require", "Src"),
      ("convert_opt", "BOX", "pSrcBox", "SrcBox"),
      ("invoke", CTX, "hDevice", "CopySubresourceRegion",
       ["Dst", "DstSubresource", "DstX", "DstY", "DstZ", "Src", "SrcSubresource",
        "SrcBox"])]),

    ("ResourceCopyRegion_11_1",
     [HDEV, ("D3D10DDI_HRESOURCE", "hDstResource"), ("UINT", "DstSubresource"),
      ("UINT", "DstX"), ("UINT", "DstY"), ("UINT", "DstZ"),
      ("D3D10DDI_HRESOURCE", "hSrcResource"), ("UINT", "SrcSubresource"),
      ("const D3D10_DDI_BOX *", "pSrcBox"), ("UINT", "CopyFlags")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("require", "Dst"),
      ("require", "Src"),
      ("convert_opt", "BOX", "pSrcBox", "SrcBox"),
      ("invoke", CTX, "hDevice", "CopySubresourceRegion1",
       ["Dst", "DstSubresource", "DstX", "DstY", "DstZ", "Src", "SrcSubresource",
        "SrcBox", COPY_FLAGS])]),

    ("ResourceResolveSubresource",
     [HDEV, ("D3D10DDI_HRESOURCE", "hDstResource"), ("UINT", "DstSubresource"),
      ("D3D10DDI_HRESOURCE", "hSrcResource"), ("UINT", "SrcSubresource"),
      ("DXGI_FORMAT", "ResolveFormat")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("require", "Dst"),
      ("require", "Src"),
      ("invoke", CTX, "hDevice", "ResolveSubresource",
       ["Dst", "DstSubresource", "Src", "SrcSubresource", "ResolveFormat"])]),

    ("QueryBegin",
     [HDEV, ("D3D10DDI_HQUERY", "hQuery")],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Asynchronous", "hQuery", "Query"),
      ("require", "Query"),
      ("invoke", CTX, "hDevice", "Begin", ["Query"])]),

    ("QueryEnd",
     [HDEV, ("D3D10DDI_HQUERY", "hQuery")],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Asynchronous", "hQuery", "Query"),
      ("require", "Query"),
      ("invoke", CTX, "hDevice", "End", ["Query"])]),

    ("SetPredication",
     [HDEV, ("D3D10DDI_HQUERY", "hQuery"), ("BOOL", "PredicateValue")],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Predicate", "hQuery", "Predicate"),
      ("invoke", CTX, "hDevice", "SetPredication", ["Predicate", "PredicateValue"])]),

    ("SetResourceMinLOD",
     [HDEV, ("D3D10DDI_HRESOURCE", "hResource"), ("FLOAT", "MinLOD")],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hResource", "Resource"),
      ("require", "Resource"),
      ("invoke", CTX, "hDevice", "SetResourceMinLOD", ["Resource", "MinLOD"])]),

    ("SetDepthStencilState",
     [HDEV, ("D3D10DDI_HDEPTHSTENCILSTATE", "hState"), ("UINT", "StencilRef")],
     [("unwrap", "D3D10DDI_HDEPTHSTENCILSTATE", "ID3D11DepthStencilState", "hState", "State"),
      ("invoke", CTX, "hDevice", "OMSetDepthStencilState", ["State", "StencilRef"])]),

    # The other stages keep state for the input layout, stream output or TIR.
    ("HsSetShader",
     [HDEV, ("D3D10DDI_HSHADER", "hShader")],
     [("unwrap", "D3D10DDI_HSHADER", "ID3D11HullShader", "hShader", "Shader"),
      ("invoke", CTX, "hDevice", "HSSetShader", ["Shader", "NULL", "0"])]),

    ("CsSetShader",
     [HDEV, ("D3D10DDI_HSHADER", "hShader")],
     [("unwrap", "D3D10DDI_HSHADER", "ID3D11ComputeShader", "hShader", "Shader"),
      ("invoke", CTX, "hDevice", "CSSetShader", ["Shader", "NULL", "0"])]),
]

# The same entry point for each shader stage.
STAGES = [("Vs", "VS"), ("Ps", "PS"), ("Gs", "GS"), ("Hs", "HS"), ("Ds", "DS"), ("Cs", "CS")]

CB_MAX = "D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT"

for ddi, api in STAGES:
    # The D3D10 form and the D3D11.1 form, which adds a range of constants
    # for each buffer.
    FUNCS.append((
        "Cs_" + api + "_Set10",
        [HDEV, ("UINT", "StartSlot"), ("UINT", "NumBuffers"),
         ("const D3D10DDI_HRESOURCE *", "phBuffers")],
        [("range", "StartSlot", "NumBuffers", CB_MAX),
         ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "phBuffers", "Buffers",
          "NumBuffers", CB_MAX),
         ("invoke", CTX, "hDevice", api + "SetConstantBuffers",
          ["StartSlot", "NumBuffers", "Buffers"])]))
    FUNCS.append((
        "Cs_" + api + "_Set11_1",
        [HDEV, ("UINT", "StartSlot"), ("UINT", "NumBuffers"),
         ("const D3D10DDI_HRESOURCE *", "phBuffers"),
         ("const UINT *", "pFirstConstant"), ("const UINT *", "pNumConstants")],
        [("range", "StartSlot", "NumBuffers", CB_MAX),
         ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "phBuffers", "Buffers",
          "NumBuffers", CB_MAX),
         ("invoke", CTX, "hDevice", api + "SetConstantBuffers1",
          ["StartSlot", "NumBuffers", "Buffers", "pFirstConstant", "pNumConstants"])]))
    FUNCS.append((
        ddi + "SetShaderResources",
        [HDEV, ("UINT", "StartSlot"), ("UINT", "NumViews"),
         ("const D3D10DDI_HSHADERRESOURCEVIEW *", "phViews")],
        [("range", "StartSlot", "NumViews", "D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT"),
         ("unwrap_many", "D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView",
          "phViews", "Views", "NumViews", "D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT"),
         ("invoke", CTX, "hDevice", api + "SetShaderResources",
          ["StartSlot", "NumViews", "Views"])]))
    FUNCS.append((
        ddi + "SetSamplers",
        [HDEV, ("UINT", "StartSlot"), ("UINT", "NumSamplers"),
         ("const D3D10DDI_HSAMPLER *", "phSamplers")],
        [("range", "StartSlot", "NumSamplers", "D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT"),
         ("unwrap_many", "D3D10DDI_HSAMPLER", "ID3D11SamplerState",
          "phSamplers", "Samplers", "NumSamplers", "D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT"),
         ("invoke", CTX, "hDevice", api + "SetSamplers",
          ["StartSlot", "NumSamplers", "Samplers"])]))

# ---------------------------------------------------------------------------
# D3D12: the command list.  The handle of a list is never NULL, and neither is
# its host list while the runtime records into it.
# ---------------------------------------------------------------------------
UNWRAPS12 = [
    ("D3D12DDI_HCOMMANDLIST", "ID3D12GraphicsCommandList", "TRITON12_LIST", "p->pList", False),
    ("D3D12DDI_HRESOURCE", "ID3D12Resource", "TRITON12_RESOURCE", "p->pResource", True),
    ("D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "TRITON12_QUERYHEAP", "p->pHeap", True),
    # Their driver structures are private to tritonPipeline12.c.
    ("D3D12DDI_HPIPELINESTATE", "ID3D12PipelineState", None, "triton12Pso(h)", True),
    ("D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", None, "triton12RootSig(h)", True),
]

# The descriptor handles hold a host address: copied as they are.
STRUCTS12 = {
    "CPU_DESCRIPTOR_HANDLE": ("D3D12DDI", "D3D12", ["ptr"]),
    "GPU_DESCRIPTOR_HANDLE": ("D3D12DDI", "D3D12", ["ptr"]),
}

HLIST = ("D3D12DDI_HCOMMANDLIST", "hList")
LIST = "ID3D12GraphicsCommandList"
# Where a recording thread changes, under NPT_DEBUG=d3d12_list_migration.
STAMP = ("call", "t12ListStampTid((PTRITON12_LIST)hList.pDrvPrivate)")

FUNCS12 = [
    ("OmSetBlendFactor", [HLIST, ("CONST FLOAT", "BlendFactor[4]")],
     [("invoke", LIST, "hList", "OMSetBlendFactor", ["BlendFactor"])]),

    ("OmSetStencilRef", [HLIST, ("UINT", "StencilRef")],
     [("invoke", LIST, "hList", "OMSetStencilRef", ["StencilRef"])]),

    ("SetPipelineState", [HLIST, ("D3D12DDI_HPIPELINESTATE", "hPso")],
     [("unwrap", "D3D12DDI_HPIPELINESTATE", "ID3D12PipelineState", "hPso", "Pso"),
      ("require", "Pso"),
      ("invoke", LIST, "hList", "SetPipelineState", ["Pso"])]),

    ("SetGraphicsRootSignature", [HLIST, ("D3D12DDI_HROOTSIGNATURE", "hRS")],
     [("unwrap", "D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", "hRS", "RootSig"),
      ("require", "RootSig"),
      ("invoke", LIST, "hList", "SetGraphicsRootSignature", ["RootSig"])]),

    ("SetComputeRootSignature", [HLIST, ("D3D12DDI_HROOTSIGNATURE", "hRS")],
     [("unwrap", "D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", "hRS", "RootSig"),
      ("require", "RootSig"),
      ("invoke", LIST, "hList", "SetComputeRootSignature", ["RootSig"])]),

    ("IaSetTopology", [HLIST, ("D3D12DDI_PRIMITIVE_TOPOLOGY", "Topo")],
     [STAMP,
      ("invoke", LIST, "hList", "IASetPrimitiveTopology", ["(D3D12_PRIMITIVE_TOPOLOGY)Topo"])]),

    ("RsSetViewports", [HLIST, ("UINT", "Count"), ("const D3D12DDI_VIEWPORT *", "pViewports")],
     [("skip_if", "!Count || !pViewports", "Nothing to set."),
      ("invoke", LIST, "hList", "RSSetViewports",
       ["Count", "(const D3D12_VIEWPORT *)pViewports"])]),

    ("RsSetScissorRects", [HLIST, ("UINT", "Count"), ("const D3D12DDI_RECT *", "pRects")],
     [("skip_if", "!Count || !pRects", "Nothing to set."),
      ("invoke", LIST, "hList", "RSSetScissorRects", ["Count", "(const D3D12_RECT *)pRects"])]),

    ("ClearRenderTargetView",
     [HLIST, ("D3D12DDI_CPU_DESCRIPTOR_HANDLE", "View"), ("const FLOAT", "Color[4]"),
      ("UINT", "NumRects"), ("const D3D12DDI_RECT *", "pRects")],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "View", "Cpu"),
      ("invoke", LIST, "hList", "ClearRenderTargetView",
       ["Cpu", "Color", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("ClearDepthStencilView",
     [HLIST, ("D3D12DDI_CPU_DESCRIPTOR_HANDLE", "View"), ("UINT", "Flags"), ("FLOAT", "Depth"),
      ("UINT8", "Stencil"), ("UINT", "NumRects"), ("const D3D12DDI_RECT *", "pRects")],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "View", "Cpu"),
      ("invoke", LIST, "hList", "ClearDepthStencilView",
       ["Cpu", "(D3D12_CLEAR_FLAGS)Flags", "Depth", "Stencil", "NumRects",
        "(const D3D12_RECT *)pRects"])]),

    ("DrawInstanced",
     [HLIST, ("UINT", "VertexCountPerInstance"), ("UINT", "InstanceCount"),
      ("UINT", "StartVertexLocation"), ("UINT", "StartInstanceLocation")],
     [("invoke", LIST, "hList", "DrawInstanced",
       ["VertexCountPerInstance", "InstanceCount", "StartVertexLocation",
        "StartInstanceLocation"])]),

    ("DrawIndexedInstanced",
     [HLIST, ("UINT", "IndexCount"), ("UINT", "InstanceCount"), ("UINT", "StartIndex"),
      ("INT", "BaseVertex"), ("UINT", "StartInstance")],
     [STAMP,
      ("invoke", LIST, "hList", "DrawIndexedInstanced",
       ["IndexCount", "InstanceCount", "StartIndex", "BaseVertex", "StartInstance"])]),

    ("Dispatch", [HLIST, ("UINT", "X"), ("UINT", "Y"), ("UINT", "Z")],
     [STAMP,
      ("invoke", LIST, "hList", "Dispatch", ["X", "Y", "Z"])]),

    ("ResourceCopy", [HLIST, ("D3D12DDI_HRESOURCE", "hDst"), ("D3D12DDI_HRESOURCE", "hSrc")],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDst", "Dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hSrc", "Src"),
      ("require", "Dst"),
      ("require", "Src"),
      ("invoke", LIST, "hList", "CopyResource", ["Dst", "Src"])]),

    ("ResourceResolveSubresource",
     [HLIST, ("D3D12DDI_HRESOURCE", "hDst"), ("UINT", "DstSub"), ("D3D12DDI_HRESOURCE", "hSrc"),
      ("UINT", "SrcSub"), ("DXGI_FORMAT", "Format")],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDst", "Dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hSrc", "Src"),
      ("require", "Dst"),
      ("require", "Src"),
      ("invoke", LIST, "hList", "ResolveSubresource", ["Dst", "DstSub", "Src", "SrcSub", "Format"])]),

    # The views hold host GPU addresses in structures laid out as the API's.
    ("IASetIndexBuffer", [HLIST, ("const D3D12DDI_INDEX_BUFFER_VIEW *", "pDesc")],
     [("invoke", LIST, "hList", "IASetIndexBuffer", ["(const D3D12_INDEX_BUFFER_VIEW *)pDesc"])]),

    ("IASetVertexBuffers",
     [HLIST, ("UINT", "StartSlot"), ("UINT", "NumViews"),
      ("const D3D12DDI_VERTEX_BUFFER_VIEW *", "pViews")],
     [("invoke", LIST, "hList", "IASetVertexBuffers",
       ["StartSlot", "NumViews", "(const D3D12_VERTEX_BUFFER_VIEW *)pViews"])]),

    ("SOSetTargets",
     [HLIST, ("UINT", "StartSlot"), ("UINT", "NumViews"),
      ("const D3D12DDI_STREAM_OUTPUT_BUFFER_VIEW *", "pViews")],
     [("invoke", LIST, "hList", "SOSetTargets",
       ["StartSlot", "NumViews", "(const D3D12_STREAM_OUTPUT_BUFFER_VIEW *)pViews"])]),

    ("ClearUnorderedAccessViewUint",
     [HLIST, ("D3D12DDI_GPU_DESCRIPTOR_HANDLE", "GpuHandle"),
      ("D3D12DDI_CPU_DESCRIPTOR_HANDLE", "CpuHandle"), ("D3D12DDI_HRESOURCE", "hResource"),
      ("const UINT", "Values[4]"), ("UINT", "NumRects"), ("const D3D12DDI_RECT *", "pRects")],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hResource", "Resource"),
      ("require", "Resource"),
      ("convert", "GPU_DESCRIPTOR_HANDLE", "GpuHandle", "Gpu"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "CpuHandle", "Cpu"),
      ("invoke", LIST, "hList", "ClearUnorderedAccessViewUint",
       ["Gpu", "Cpu", "Resource", "Values", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("ClearUnorderedAccessViewFloat",
     [HLIST, ("D3D12DDI_GPU_DESCRIPTOR_HANDLE", "GpuHandle"),
      ("D3D12DDI_CPU_DESCRIPTOR_HANDLE", "CpuHandle"), ("D3D12DDI_HRESOURCE", "hResource"),
      ("const FLOAT", "Values[4]"), ("UINT", "NumRects"), ("const D3D12DDI_RECT *", "pRects")],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hResource", "Resource"),
      ("require", "Resource"),
      ("convert", "GPU_DESCRIPTOR_HANDLE", "GpuHandle", "Gpu"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "CpuHandle", "Cpu"),
      ("invoke", LIST, "hList", "ClearUnorderedAccessViewFloat",
       ["Gpu", "Cpu", "Resource", "Values", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("BeginQuery",
     [HLIST, ("D3D12DDI_HQUERYHEAP", "hHeap"), ("D3D12DDI_QUERY_TYPE", "Type"), ("UINT", "Index")],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "hHeap", "Heap"),
      ("require", "Heap"),
      ("invoke", LIST, "hList", "BeginQuery", ["Heap", "(D3D12_QUERY_TYPE)Type", "Index"])]),

    ("EndQuery",
     [HLIST, ("D3D12DDI_HQUERYHEAP", "hHeap"), ("D3D12DDI_QUERY_TYPE", "Type"), ("UINT", "Index")],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "hHeap", "Heap"),
      ("require", "Heap"),
      ("invoke", LIST, "hList", "EndQuery", ["Heap", "(D3D12_QUERY_TYPE)Type", "Index"])]),

    ("ResolveQueryData",
     [HLIST, ("D3D12DDI_HQUERYHEAP", "hHeap"), ("D3D12DDI_QUERY_TYPE", "Type"), ("UINT", "Start"),
      ("UINT", "Count"), ("D3D12DDI_HRESOURCE", "hDest"), ("UINT64", "Offset")],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "hHeap", "Heap"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDest", "Dest"),
      ("require", "Heap"),
      ("require", "Dest"),
      ("invoke", LIST, "hList", "ResolveQueryData",
       ["Heap", "(D3D12_QUERY_TYPE)Type", "Start", "Count", "Dest", "Offset"])]),

    # A NULL buffer turns predication off.
    ("SetPredication",
     [HLIST, ("D3D12DDI_HRESOURCE", "hBuffer"), ("UINT64", "Offset"),
      ("D3D12DDI_PREDICATION_OP", "Op")],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hBuffer", "Buffer"),
      ("invoke", LIST, "hList", "SetPredication", ["Buffer", "Offset", "(D3D12_PREDICATION_OP)Op"])]),

    ("ExecuteBundle", [HLIST, ("D3D12DDI_HCOMMANDLIST", "hBundle")],
     [("unwrap", "D3D12DDI_HCOMMANDLIST", LIST, "hBundle", "Bundle"),
      ("invoke", LIST, "hList", "ExecuteBundle", ["Bundle"])]),
]

for kind in ("Compute", "Graphics"):
    FUNCS12.append((
        "Set" + kind + "RootDescriptorTable",
        [HLIST, ("UINT", "Index"), ("D3D12DDI_GPU_DESCRIPTOR_HANDLE", "Base")],
        [("convert", "GPU_DESCRIPTOR_HANDLE", "Base", "Gpu"),
         ("invoke", LIST, "hList", "Set" + kind + "RootDescriptorTable", ["Index", "Gpu"])]))
    FUNCS12.append((
        "Set" + kind + "Root32BitConstant",
        [HLIST, ("UINT", "Index"), ("UINT", "Data"), ("UINT", "Offset")],
        [("invoke", LIST, "hList", "Set" + kind + "Root32BitConstant", ["Index", "Data", "Offset"])]))
    FUNCS12.append((
        "Set" + kind + "Root32BitConstants",
        [HLIST, ("UINT", "Index"), ("UINT", "Num"), ("const void *", "pData"), ("UINT", "Offset")],
        [("invoke", LIST, "hList", "Set" + kind + "Root32BitConstants",
          ["Index", "Num", "pData", "Offset"])]))
    for view in ("ConstantBufferView", "ShaderResourceView", "UnorderedAccessView"):
        FUNCS12.append((
            "Set" + kind + "Root" + view,
            [HLIST, ("UINT", "Index"), ("D3D12DDI_GPU_VIRTUAL_ADDRESS", "Va")],
            [("invoke", LIST, "hList", "Set" + kind + "Root" + view, ["Index", "Va"])]))

# Per DDI: (output suffix, entry point prefix, header it needs, tables).
FAMILIES = [
    ("", "triton", "triton.h", UNWRAPS, STRUCTS, FUNCS),
    ("12", "t12", "triton12.h", UNWRAPS12, STRUCTS12, FUNCS12),
]

HEADER = """/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 *
 * Generated by gen/triton_ddi_gen.py.  Do not edit.
 */
"""


def guard(name, sfx):
    return "TRITON_%s%s_H" % (name, sfx)


def gen_unwrap(sfx, unwraps):
    g = guard("UNWRAP", sfx)
    out = [HEADER, "#ifndef %s\n#define %s\n" % (g, g)]
    for handle, typ, struct, expr, nullable in unwraps:
        out.append("static inline %s *\nunwrap_%s(%s h)\n{" % (typ, typ, handle))
        if struct is None:
            out.append("    return %s;" % expr)
        else:
            out.append("    %s *p = (%s *)h.pDrvPrivate;" % (struct, struct))
            if nullable:
                out.append("    return p ? %s : NULL;" % expr)
            else:
                out.append("    return %s;" % expr)
        out.append("}\n")
    out.append("#endif /* %s */\n" % g)
    return "\n".join(out)


def gen_convert(sfx, structs):
    g = guard("CONVERT", sfx)
    out = [HEADER, "#ifndef %s\n#define %s\n" % (g, g)]
    for suffix, (inp, outp, fields) in structs.items():
        out.append("static inline void\nconvert_%s(const %s_%s *in, %s_%s *out)\n{"
                   % (suffix, inp, suffix, outp, suffix))
        width = max(len(f) for f in fields)
        for f in fields:
            out.append("    out->%-*s = in->%s;" % (width, f, f))
        out.append("}\n")
    out.append("#endif /* %s */\n" % g)
    return "\n".join(out)


def decl_of(prefix, name, args):
    return "void APIENTRY\n%s%s(%s)" % (
        prefix, name, ", ".join("%s%s%s" % (t, "" if t.endswith("*") else " ", n) for t, n in args))


def gen_protos(sfx, prefix, funcs):
    # Included where the entry points are put into the DDI tables, so that a
    # signature which does not match the table's does not compile.
    g = guard("DDI_GEN", sfx)
    out = [HEADER, "#ifndef %s\n#define %s\n" % (g, g)]
    for name, args, _ in funcs:
        out.append(decl_of(prefix, name, args) + ";\n")
    out.append("#endif /* %s */\n" % g)
    return "\n".join(out)


def gen_funcs(sfx, prefix, include, unwraps, structs, funcs):
    unwrap_handles = {(h, t) for h, t, _, _, _ in unwraps}
    out = [HEADER,
           '#include "%s"' % include,
           '#include "tritonDdiMacros.h"',
           '#include "tritonUnwrap%s.h"' % sfx,
           '#include "tritonConvert%s.h"' % sfx,
           '#include "tritonDdiGen%s.h"' % sfx,
           ""]
    for name, args, body in funcs:
        out.append(decl_of(prefix, name, args) + "\n{")
        for step in body:
            kind = step[0]
            if kind == "unused":
                out.append("    (void)%s;" % step[1])
            elif kind == "skip_if":
                out.append("    /* %s */" % step[2])
                out.append("    if (%s)\n        return;" % step[1])
            elif kind == "convert_many":
                _, suffix, inn, outn, count, mx = step
                inp, outp, _ = structs[suffix]
                out.append("    CONVERT_MANY(%s, %s, %s, %s, %s, %s,\n                 %s);"
                           % (suffix, inp, outp, inn, outn, count, mx))
            elif kind == "convert_opt":
                _, suffix, inn, outn = step
                inp, outp, _ = structs[suffix]
                out.append("    %s_%s %s_ = { 0 };" % (outp, suffix, outn))
                out.append("    const %s_%s *%s = NULL;" % (outp, suffix, outn))
                out.append("    if (%s) {\n        CONVERT_DISPATCH(%s, %s, %s, %s, &%s_);\n        %s = &%s_;\n    }"
                           % (inn, suffix, inp, outp, inn, outn, outn, outn))
            elif kind == "unwrap":
                _, handle, typ, inn, outn = step
                assert (handle, typ) in unwrap_handles, (handle, typ)
                out.append("    %s *%s = UNWRAP(%s, %s);" % (typ, outn, typ, inn))
            elif kind == "unwrap_many":
                _, handle, typ, inn, outn, count, mx = step
                assert (handle, typ) in unwrap_handles, (handle, typ)
                out.append("    UNWRAP_MANY(%s, %s, %s, %s, %s,\n                %s);"
                           % (handle, typ, inn, outn, count, mx))
            elif kind == "copy_many_or_zero":
                _, typ, inn, outn, count, mx = step
                out.append("    TRITON_DDI_ASSERT(%s <= %s);" % (count, mx))
                out.append("    %s %s[%s] = { 0 };" % (typ, outn, mx))
                out.append("    for (UINT i_ = 0; %s && i_ < %s; i_++)\n        %s[i_] = %s[i_];"
                           % (inn, count, outn, inn))
            elif kind == "range":
                _, start, count, mx = step
                out.append("    TRITON_DDI_ASSERT(%s < %s &&\n                      %s <= %s - %s);"
                           % (start, mx, count, mx, start))
            elif kind == "convert":
                _, suffix, inn, outn = step
                inp, outp, _ = structs[suffix]
                out.append("    CONVERT(%s, %s, %s, &%s, %s);" % (suffix, inp, outp, inn, outn))
            elif kind == "call":
                out.append("    %s;" % step[1])
            elif kind == "require":
                out.append("    if (!%s)\n        return;" % step[1])
            elif kind == "invoke":
                _, typ, handle, method, margs = step
                out.append("    INVOKE(%s);" % ", ".join([typ, handle, method] + margs))
            else:
                raise ValueError(kind)
        out.append("}\n")
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--outdir", required=True)
    a = ap.parse_args()
    for sfx, prefix, include, unwraps, structs, funcs in FAMILIES:
        for fname, text in (("tritonUnwrap%s.h" % sfx, gen_unwrap(sfx, unwraps)),
                            ("tritonConvert%s.h" % sfx, gen_convert(sfx, structs)),
                            ("tritonDdiGen%s.h" % sfx, gen_protos(sfx, prefix, funcs)),
                            ("tritonDdiGen%s.c" % sfx,
                             gen_funcs(sfx, prefix, include, unwraps, structs, funcs))):
            with open(os.path.join(a.outdir, fname), "w") as f:
                f.write(text)


if __name__ == "__main__":
    main()
