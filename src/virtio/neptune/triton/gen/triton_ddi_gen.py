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
import json
import os

# ---------------------------------------------------------------------------
# Handles: (DDI handle type, unwrapped type) -> (driver structure, expression).
# The expression sees the driver structure as `p`.  `nullable` handles may
# carry a NULL pDrvPrivate (the runtime unbinds with one).
# ---------------------------------------------------------------------------
UNWRAPS = [
    ("D3D10DDI_HDEVICE", "ID3D11DeviceContext4", "TRITON_DEVICE", "p->pCtx", False),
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
# Entry points.  Each: name (without the "triton" prefix), the names of its
# arguments, and the body as a list of steps.  The types of the arguments are
# those of the DDI table slot the entry point goes in (gen/ddi.json): the slot
# "pfn" + name of the newest table the driver fills, unless SLOTS says another.
# An entry whose argument count is not its slot's fails the generation.
#
#
#   ("unused", arg)
#   ("skip_if", condition, comment)         leave when the condition holds
#   ("convert_many", SUFFIX, in, out, count, max)
#   ("convert_opt", SUFFIX, in, out)        in may be NULL; out is a pointer or NULL
#   ("unwrap", HANDLE_TYPE, OUT_TYPE, in, out)
#   ("unwrap_many", HANDLE_TYPE, OUT_TYPE, in, out, count, max)   in may be NULL (unbinds)
#   ("copy_many_or_zero", TYPE, in, out, count, max)   in may be NULL
#   ("range", start, count, max)            slots [start, start + count) of max, start < max
#   ("invoke", OUT_TYPE, handle, method, [args])
#   ("return_invoke", OUT_TYPE, handle, method, [args])   the call's value is the entry point's
#   ("return", expression)                  the last step of an entry point with a value
#   ("convert", SUFFIX, in, out)            in is a structure passed by value
#   ("call", statement)                     a call into the hand-written driver
# ---------------------------------------------------------------------------
HDEV = "hDevice"
CTX = "ID3D11DeviceContext4"
VP_MAX = "D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE"
# D3D11_1_DDI_COPY_FLAGS has TILEABLE, which D3D11_COPY_FLAGS does not.
COPY_FLAGS = "CopyFlags & (D3D11_COPY_NO_OVERWRITE | D3D11_COPY_DISCARD)"

FUNCS = [
    ("SetViewports",
     [HDEV, "NumViewports", "ClearViewports",
      "pViewports"],
     [("unused", "ClearViewports"),
      ("convert_many", "VIEWPORT", "pViewports", "Viewports", "NumViewports", VP_MAX),
      ("invoke", CTX, "hDevice", "RSSetViewports", ["NumViewports", "Viewports"])]),

    ("SetScissorRects",
     [HDEV, "NumRects", "ClearRects",
      "pRects"],
     [("unused", "ClearRects"),
      ("convert_many", "RECT", "pRects", "Rects", "NumRects", VP_MAX),
      ("invoke", CTX, "hDevice", "RSSetScissorRects", ["NumRects", "Rects"])]),

    ("IaSetTopology",
     [HDEV, "Topology"],
     [("skip_if", "Topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_UNDEFINED",
       "The runtime may pass UNDEFINED during teardown; D3D11 rejects it."),
      ("invoke", CTX, "hDevice", "IASetPrimitiveTopology",
       ["(D3D11_PRIMITIVE_TOPOLOGY)Topology"])]),

    ("IaSetVertexBuffers",
     [HDEV, "StartSlot", "NumBuffers",
      "phBuffers",
      "pStrides", "pOffsets"],
     [("range", "StartSlot", "NumBuffers", "D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT"),
      ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "phBuffers", "Buffers",
       "NumBuffers", "D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT"),
      ("invoke", CTX, "hDevice", "IASetVertexBuffers",
       ["StartSlot", "NumBuffers", "Buffers", "pStrides", "pOffsets"])]),

    ("IaSetIndexBuffer",
     [HDEV, "hBuffer", "Format",
      "Offset"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBuffer", "Buffer"),
      ("invoke", CTX, "hDevice", "IASetIndexBuffer", ["Buffer", "Format", "Offset"])]),

    ("Draw",
     [HDEV, "VertexCount", "StartVertexLocation"],
     [("invoke", CTX, "hDevice", "Draw", ["VertexCount", "StartVertexLocation"])]),

    ("DrawIndexed",
     [HDEV, "IndexCount", "StartIndexLocation",
      "BaseVertexLocation"],
     [("invoke", CTX, "hDevice", "DrawIndexed",
       ["IndexCount", "StartIndexLocation", "BaseVertexLocation"])]),

    ("DrawInstanced",
     [HDEV, "VertexCountPerInstance", "InstanceCount",
      "StartVertexLocation", "StartInstanceLocation"],
     [("invoke", CTX, "hDevice", "DrawInstanced",
       ["VertexCountPerInstance", "InstanceCount", "StartVertexLocation",
        "StartInstanceLocation"])]),

    ("DrawIndexedInstanced",
     [HDEV, "IndexCountPerInstance", "InstanceCount",
      "StartIndexLocation", "BaseVertexLocation",
      "StartInstanceLocation"],
     [("invoke", CTX, "hDevice", "DrawIndexedInstanced",
       ["IndexCountPerInstance", "InstanceCount", "StartIndexLocation",
        "BaseVertexLocation", "StartInstanceLocation"])]),

    ("DrawAuto", [HDEV],
     [("invoke", CTX, "hDevice", "DrawAuto", [])]),

    ("DrawInstancedIndirect",
     [HDEV, "hBufferForArgs", "Offset"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBufferForArgs", "Buffer"),
      ("invoke", CTX, "hDevice", "DrawInstancedIndirect", ["Buffer", "Offset"])]),

    ("DrawIndexedInstancedIndirect",
     [HDEV, "hBufferForArgs", "Offset"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBufferForArgs", "Buffer"),
      ("invoke", CTX, "hDevice", "DrawIndexedInstancedIndirect", ["Buffer", "Offset"])]),

    ("Dispatch",
     [HDEV, "X", "Y", "Z"],
     [("invoke", CTX, "hDevice", "Dispatch", ["X", "Y", "Z"])]),

    ("DispatchIndirect",
     [HDEV, "hBufferForArgs", "Offset"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hBufferForArgs", "Buffer"),
      ("invoke", CTX, "hDevice", "DispatchIndirect", ["Buffer", "Offset"])]),

    ("SoSetTargets",
     [HDEV, "NumBuffers", "ClearTargets",
      "phBuffers", "pOffsets"],
     # ClearTargets says how many slots past NumBuffers the runtime wants
     # unbound; SOSetTargets unbinds every slot past its count anyway.
     [("unused", "ClearTargets"),
      ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "phBuffers", "Buffers",
       "NumBuffers", "D3D11_SO_BUFFER_SLOT_COUNT"),
      ("copy_many_or_zero", "UINT", "pOffsets", "Offsets", "NumBuffers",
       "D3D11_SO_BUFFER_SLOT_COUNT"),
      ("invoke", CTX, "hDevice", "SOSetTargets", ["NumBuffers", "Buffers", "Offsets"])]),

    ("ClearRenderTargetView",
     [HDEV, "hRenderTargetView", "ColorRGBA"],
     [("unwrap", "D3D10DDI_HRENDERTARGETVIEW", "ID3D11RenderTargetView",
       "hRenderTargetView", "View"),
      ("invoke", CTX, "hDevice", "ClearRenderTargetView", ["View", "ColorRGBA"])]),

    ("ClearDepthStencilView",
     [HDEV, "hDepthStencilView", "Flags",
      "Depth", "Stencil"],
     # The DDI's clear flags have the layout of D3D11_CLEAR_DEPTH/_STENCIL.
     [("unwrap", "D3D10DDI_HDEPTHSTENCILVIEW", "ID3D11DepthStencilView",
       "hDepthStencilView", "View"),
      ("invoke", CTX, "hDevice", "ClearDepthStencilView",
       ["View", "Flags", "Depth", "Stencil"])]),

    ("ClearUAVUint",
     [HDEV, "hUnorderedAccessView",
      "Values"],
     [("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "hUnorderedAccessView", "View"),
      ("invoke", CTX, "hDevice", "ClearUnorderedAccessViewUint", ["View", "Values"])]),

    ("ClearUAVFloat",
     [HDEV, "hUnorderedAccessView",
      "Values"],
     [("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "hUnorderedAccessView", "View"),
      ("invoke", CTX, "hDevice", "ClearUnorderedAccessViewFloat", ["View", "Values"])]),

    ("CopyStructureCount",
     [HDEV, "hDstBuffer", "DstAlignedByteOffset",
      "hSrcView"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "hDstBuffer", "Buffer"),
      ("unwrap", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "hSrcView", "View"),
      ("invoke", CTX, "hDevice", "CopyStructureCount",
       ["Buffer", "DstAlignedByteOffset", "View"])]),

    ("GenerateMips",
     [HDEV, "hShaderResourceView"],
     [("unwrap", "D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView",
       "hShaderResourceView", "View"),
      ("invoke", CTX, "hDevice", "GenerateMips", ["View"])]),

    ("CsSetUAVs",
     [HDEV, "StartSlot", "NumViews",
      "phViews",
      "pUAVInitialCounts"],
     [("range", "StartSlot", "NumViews", "D3D11_1_UAV_SLOT_COUNT"),
      ("unwrap_many", "D3D11DDI_HUNORDEREDACCESSVIEW", "ID3D11UnorderedAccessView",
       "phViews", "Views", "NumViews", "D3D11_1_UAV_SLOT_COUNT"),
      ("invoke", CTX, "hDevice", "CSSetUnorderedAccessViews",
       ["StartSlot", "NumViews", "Views", "pUAVInitialCounts"])]),

    ("ResourceUpdateSubresourceUP_11_1",
     [HDEV, "hDstResource", "DstSubresource",
      "pDstBox", "pSysMemUP",
      "RowPitch", "DepthPitch", "CopyFlags"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("convert_opt", "BOX", "pDstBox", "DstBox"),
      ("invoke", CTX, "hDevice", "UpdateSubresource1",
       ["Dst", "DstSubresource", "DstBox", "pSysMemUP", "RowPitch", "DepthPitch",
        COPY_FLAGS])]),

    ("ResourceCopy",
     [HDEV, "hDstResource", "hSrcResource"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("invoke", CTX, "hDevice", "CopyResource", ["Dst", "Src"])]),

    ("ResourceCopyRegion_11_1",
     [HDEV, "hDstResource", "DstSubresource",
      "DstX", "DstY", "DstZ",
      "hSrcResource", "SrcSubresource",
      "pSrcBox", "CopyFlags"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("convert_opt", "BOX", "pSrcBox", "SrcBox"),
      ("invoke", CTX, "hDevice", "CopySubresourceRegion1",
       ["Dst", "DstSubresource", "DstX", "DstY", "DstZ", "Src", "SrcSubresource",
        "SrcBox", COPY_FLAGS])]),

    ("ResourceResolveSubresource",
     [HDEV, "hDstResource", "DstSubresource",
      "hSrcResource", "SrcSubresource",
      "ResolveFormat"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hDstResource", "Dst"),
      ("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hSrcResource", "Src"),
      ("invoke", CTX, "hDevice", "ResolveSubresource",
       ["Dst", "DstSubresource", "Src", "SrcSubresource", "ResolveFormat"])]),

    ("QueryBegin",
     [HDEV, "hQuery"],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Asynchronous", "hQuery", "Query"),
      ("invoke", CTX, "hDevice", "Begin", ["Query"])]),

    ("QueryEnd",
     [HDEV, "hQuery"],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Asynchronous", "hQuery", "Query"),
      ("invoke", CTX, "hDevice", "End", ["Query"])]),

    ("SetPredication",
     [HDEV, "hQuery", "PredicateValue"],
     [("unwrap", "D3D10DDI_HQUERY", "ID3D11Predicate", "hQuery", "Predicate"),
      ("invoke", CTX, "hDevice", "SetPredication", ["Predicate", "PredicateValue"])]),

    ("SetResourceMinLOD",
     [HDEV, "hResource", "MinLOD"],
     [("unwrap", "D3D10DDI_HRESOURCE", "ID3D11Resource", "hResource", "Resource"),
      ("invoke", CTX, "hDevice", "SetResourceMinLOD", ["Resource", "MinLOD"])]),

    ("SetDepthStencilState",
     [HDEV, "hState", "StencilRef"],
     [("unwrap", "D3D10DDI_HDEPTHSTENCILSTATE", "ID3D11DepthStencilState", "hState", "State"),
      ("invoke", CTX, "hDevice", "OMSetDepthStencilState", ["State", "StencilRef"])]),

    # The other stages keep state for the input layout, stream output or TIR.
    ("HsSetShader",
     [HDEV, "hShader"],
     [("unwrap", "D3D10DDI_HSHADER", "ID3D11HullShader", "hShader", "Shader"),
      ("invoke", CTX, "hDevice", "HSSetShader", ["Shader", "NULL", "0"])]),

    ("CsSetShader",
     [HDEV, "hShader"],
     [("unwrap", "D3D10DDI_HSHADER", "ID3D11ComputeShader", "hShader", "Shader"),
      ("invoke", CTX, "hDevice", "CSSetShader", ["Shader", "NULL", "0"])]),
]

FUNCS += [
    ("ResourceIsStagingBusy", [HDEV, "hResource"],
     [("unused", "hDevice"), ("unused", "hResource"),
      # "Not busy" is always safe: the Map which follows still honours
      # DONOTWAIT and reports WASSTILLDRAWING from the host.  Nothing which
      # asks the host without side effects exists: a probing Map would
      # share the sync map region with the application's own mappings.
      ("return", "FALSE")]),

    ("RetrieveShaderComment", [HDEV, "hShader", "pBuffer", "pCharacterCount"],
     [("unused", "hDevice"), ("unused", "hShader"),
      # The driver has nothing to say about a shader: an empty string.
      ("call", "if (pCharacterCount && *pCharacterCount && pBuffer)\n        pBuffer[0] = L'\\0'"),
      ("call", "if (pCharacterCount)\n        *pCharacterCount = 1"),
      ("return", "S_OK")]),
]

# The same entry point for each shader stage.
STAGES = [("Vs", "VS"), ("Ps", "PS"), ("Gs", "GS"), ("Hs", "HS"), ("Ds", "DS"), ("Cs", "CS")]

CB_MAX = "D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT"

for ddi, api in STAGES:
    # The form since D3D11.1, which has a range of constants for each buffer.
    FUNCS.append((
        "Cs_" + api + "_Set11_1",
        [HDEV, "StartSlot", "NumBuffers",
         "phBuffers",
         "pFirstConstant", "pNumConstants"],
        [("range", "StartSlot", "NumBuffers", CB_MAX),
         ("unwrap_many", "D3D10DDI_HRESOURCE", "ID3D11Buffer", "phBuffers", "Buffers",
          "NumBuffers", CB_MAX),
         ("invoke", CTX, "hDevice", api + "SetConstantBuffers1",
          ["StartSlot", "NumBuffers", "Buffers", "pFirstConstant", "pNumConstants"])]))
    FUNCS.append((
        ddi + "SetShaderResources",
        [HDEV, "StartSlot", "NumViews",
         "phViews"],
        [("range", "StartSlot", "NumViews", "D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT"),
         ("unwrap_many", "D3D10DDI_HSHADERRESOURCEVIEW", "ID3D11ShaderResourceView",
          "phViews", "Views", "NumViews", "D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT"),
         ("invoke", CTX, "hDevice", api + "SetShaderResources",
          ["StartSlot", "NumViews", "Views"])]))
    FUNCS.append((
        ddi + "SetSamplers",
        [HDEV, "StartSlot", "NumSamplers",
         "phSamplers"],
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
    ("D3D12DDI_HCOMMANDLIST", "ID3D12GraphicsCommandList10", "TRITON12_LIST", "p->pList", False),
    ("D3D12DDI_HDEVICE", "ID3D12Device14", "TRITON12_DEVICE", "p->pDev", False),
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

HLIST = "hList"
LIST = "ID3D12GraphicsCommandList10"
# Where a recording thread changes, under NPT_DEBUG=d3d12_list_migration.
STAMP = ("call", "t12ListStampTid((PTRITON12_LIST)hList.pDrvPrivate)")

FUNCS12 = [
    ("OmSetBlendFactor", [HLIST, "BlendFactor"],
     [("invoke", LIST, "hList", "OMSetBlendFactor", ["BlendFactor"])]),

    ("OmSetStencilRef", [HLIST, "StencilRef"],
     [("invoke", LIST, "hList", "OMSetStencilRef", ["StencilRef"])]),

    ("SetPipelineState", [HLIST, "hPso"],
     [("unwrap", "D3D12DDI_HPIPELINESTATE", "ID3D12PipelineState", "hPso", "Pso"),
      # ClearState takes an optional pipeline state and has no DDI of its
      # own, so the runtime can hand on its NULL here.  The API's
      # SetPipelineState takes none, and a list may not draw or dispatch
      # before it is given one.
      ("skip_if", "!Pso", "ClearState without a pipeline state: nothing to set."),
      ("invoke", LIST, "hList", "SetPipelineState", ["Pso"])]),

    ("SetGraphicsRootSignature", [HLIST, "hRS"],
     [("skip_if", "!hRS.pDrvPrivate",
       "ClearState resets it with a NULL handle, which no back end takes."),
      ("unwrap", "D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", "hRS", "RootSig"),
      ("invoke", LIST, "hList", "SetGraphicsRootSignature", ["RootSig"])]),

    ("SetComputeRootSignature", [HLIST, "hRS"],
     [("skip_if", "!hRS.pDrvPrivate",
       "ClearState resets it with a NULL handle, which no back end takes."),
      ("unwrap", "D3D12DDI_HROOTSIGNATURE", "ID3D12RootSignature", "hRS", "RootSig"),
      ("invoke", LIST, "hList", "SetComputeRootSignature", ["RootSig"])]),

    ("IaSetTopology", [HLIST, "Topo"],
     [STAMP,
      ("invoke", LIST, "hList", "IASetPrimitiveTopology", ["(D3D12_PRIMITIVE_TOPOLOGY)Topo"])]),

    ("RsSetViewports", [HLIST, "Count", "pViewports"],
     [("skip_if", "!Count || !pViewports", "Nothing to set."),
      ("invoke", LIST, "hList", "RSSetViewports",
       ["Count", "(const D3D12_VIEWPORT *)pViewports"])]),

    ("RsSetScissorRects", [HLIST, "Count", "pRects"],
     [("skip_if", "!Count || !pRects", "Nothing to set."),
      ("invoke", LIST, "hList", "RSSetScissorRects", ["Count", "(const D3D12_RECT *)pRects"])]),

    ("ClearRenderTargetView",
     [HLIST, "View", "Color",
      "NumRects", "pRects"],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "View", "Cpu"),
      ("invoke", LIST, "hList", "ClearRenderTargetView",
       ["Cpu", "Color", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("ClearDepthStencilView",
     [HLIST, "View", "Flags", "Depth",
      "Stencil", "NumRects", "pRects"],
     [("convert", "CPU_DESCRIPTOR_HANDLE", "View", "Cpu"),
      ("invoke", LIST, "hList", "ClearDepthStencilView",
       ["Cpu", "(D3D12_CLEAR_FLAGS)Flags", "Depth", "Stencil", "NumRects",
        "(const D3D12_RECT *)pRects"])]),

    ("DrawInstanced",
     [HLIST, "VertexCountPerInstance", "InstanceCount",
      "StartVertexLocation", "StartInstanceLocation"],
     [("invoke", LIST, "hList", "DrawInstanced",
       ["VertexCountPerInstance", "InstanceCount", "StartVertexLocation",
        "StartInstanceLocation"])]),

    ("DrawIndexedInstanced",
     [HLIST, "IndexCount", "InstanceCount", "StartIndex",
      "BaseVertex", "StartInstance"],
     [STAMP,
      ("invoke", LIST, "hList", "DrawIndexedInstanced",
       ["IndexCount", "InstanceCount", "StartIndex", "BaseVertex", "StartInstance"])]),

    ("Dispatch", [HLIST, "X", "Y", "Z"],
     [STAMP,
      ("invoke", LIST, "hList", "Dispatch", ["X", "Y", "Z"])]),

    ("ResourceCopy", [HLIST, "hDst", "hSrc"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDst", "Dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hSrc", "Src"),
      ("invoke", LIST, "hList", "CopyResource", ["Dst", "Src"])]),

    ("ResourceResolveSubresource",
     [HLIST, "hDst", "DstSub", "hSrc",
      "SrcSub", "Format"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDst", "Dst"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hSrc", "Src"),
      ("invoke", LIST, "hList", "ResolveSubresource", ["Dst", "DstSub", "Src", "SrcSub", "Format"])]),

    # The views hold host GPU addresses in structures laid out as the API's.
    ("IASetIndexBuffer", [HLIST, "pDesc"],
     [("invoke", LIST, "hList", "IASetIndexBuffer", ["(const D3D12_INDEX_BUFFER_VIEW *)pDesc"])]),

    ("IASetVertexBuffers",
     [HLIST, "StartSlot", "NumViews",
      "pViews"],
     [("invoke", LIST, "hList", "IASetVertexBuffers",
       ["StartSlot", "NumViews", "(const D3D12_VERTEX_BUFFER_VIEW *)pViews"])]),

    ("SOSetTargets",
     [HLIST, "StartSlot", "NumViews",
      "pViews"],
     [("invoke", LIST, "hList", "SOSetTargets",
       ["StartSlot", "NumViews", "(const D3D12_STREAM_OUTPUT_BUFFER_VIEW *)pViews"])]),

    ("ClearUnorderedAccessViewUint",
     [HLIST, "GpuHandle",
      "CpuHandle", "hResource",
      "Values", "NumRects", "pRects"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hResource", "Resource"),
      ("convert", "GPU_DESCRIPTOR_HANDLE", "GpuHandle", "Gpu"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "CpuHandle", "Cpu"),
      ("invoke", LIST, "hList", "ClearUnorderedAccessViewUint",
       ["Gpu", "Cpu", "Resource", "Values", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("ClearUnorderedAccessViewFloat",
     [HLIST, "GpuHandle",
      "CpuHandle", "hResource",
      "Values", "NumRects", "pRects"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hResource", "Resource"),
      ("convert", "GPU_DESCRIPTOR_HANDLE", "GpuHandle", "Gpu"),
      ("convert", "CPU_DESCRIPTOR_HANDLE", "CpuHandle", "Cpu"),
      ("invoke", LIST, "hList", "ClearUnorderedAccessViewFloat",
       ["Gpu", "Cpu", "Resource", "Values", "NumRects", "(const D3D12_RECT *)pRects"])]),

    ("BeginQuery",
     [HLIST, "hHeap", "Type", "Index"],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "hHeap", "Heap"),
      ("invoke", LIST, "hList", "BeginQuery", ["Heap", "(D3D12_QUERY_TYPE)Type", "Index"])]),

    ("EndQuery",
     [HLIST, "hHeap", "Type", "Index"],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "hHeap", "Heap"),
      ("invoke", LIST, "hList", "EndQuery", ["Heap", "(D3D12_QUERY_TYPE)Type", "Index"])]),

    ("ResolveQueryData",
     [HLIST, "hHeap", "Type", "Start",
      "Count", "hDest", "Offset"],
     [("unwrap", "D3D12DDI_HQUERYHEAP", "ID3D12QueryHeap", "hHeap", "Heap"),
      ("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hDest", "Dest"),
      ("invoke", LIST, "hList", "ResolveQueryData",
       ["Heap", "(D3D12_QUERY_TYPE)Type", "Start", "Count", "Dest", "Offset"])]),

    # A NULL buffer turns predication off.
    ("SetPredication",
     [HLIST, "hBuffer", "Offset",
      "Op"],
     [("unwrap", "D3D12DDI_HRESOURCE", "ID3D12Resource", "hBuffer", "Buffer"),
      ("invoke", LIST, "hList", "SetPredication", ["Buffer", "Offset", "(D3D12_PREDICATION_OP)Op"])]),

    ("ExecuteBundle", [HLIST, "hBundle"],
     [("unwrap", "D3D12DDI_HCOMMANDLIST", LIST, "hBundle", "Bundle"),
      ("invoke", LIST, "hList", "ExecuteBundle", ["(ID3D12GraphicsCommandList *)Bundle"])]),
]

DEV12 = "ID3D12Device14"

FUNCS12 += [
    # Answered from the client's own table after the first one.
    ("GetDescriptorSizeInBytes", ["hDevice", "Type"],
     [("return_invoke", DEV12, "hDevice", "GetDescriptorHandleIncrementSize",
       ["(D3D12_DESCRIPTOR_HEAP_TYPE)Type"])]),
]

for kind in ("Compute", "Graphics"):
    FUNCS12.append((
        "Set" + kind + "RootDescriptorTable",
        [HLIST, "Index", "Base"],
        [("convert", "GPU_DESCRIPTOR_HANDLE", "Base", "Gpu"),
         ("invoke", LIST, "hList", "Set" + kind + "RootDescriptorTable", ["Index", "Gpu"])]))
    FUNCS12.append((
        "Set" + kind + "Root32BitConstant",
        [HLIST, "Index", "Data", "Offset"],
        [("invoke", LIST, "hList", "Set" + kind + "Root32BitConstant", ["Index", "Data", "Offset"])]))
    FUNCS12.append((
        "Set" + kind + "Root32BitConstants",
        [HLIST, "Index", "Num", "pData", "Offset"],
        [("invoke", LIST, "hList", "Set" + kind + "Root32BitConstants",
          ["Index", "Num", "pData", "Offset"])]))
    for view in ("ConstantBufferView", "ShaderResourceView", "UnorderedAccessView"):
        FUNCS12.append((
            "Set" + kind + "Root" + view,
            [HLIST, "Index", "Va"],
            [("invoke", LIST, "hList", "Set" + kind + "Root" + view, ["Index", "Va"])]))

# Per DDI: (output suffix, entry point prefix, header it needs, tables).
# ---------------------------------------------------------------------------
# The DDI table each family's entry points go in, and the entry points whose
# slot is not "pfn" + name: (table, slot), table None for the family's own.
# ---------------------------------------------------------------------------
TABLE = "D3DWDDM2_2DDI_DEVICEFUNCS"
TABLE12 = "D3D12DDI_COMMAND_LIST_FUNCS_3D_0074"

SLOTS = {
    "ClearUAVUint": (None, "pfnClearUnorderedAccessViewUint"),
    "ClearUAVFloat": (None, "pfnClearUnorderedAccessViewFloat"),
    "GenerateMips": (None, "pfnGenMips"),
    "CsSetUAVs": (None, "pfnCsSetUnorderedAccessViews"),
    "ResourceUpdateSubresourceUP_11_1": (None, "pfnResourceUpdateSubresourceUP"),
    "ResourceCopyRegion_11_1": (None, "pfnResourceCopyRegion"),
}
for ddi, api in STAGES:
    SLOTS["Cs_" + api + "_Set11_1"] = (None, "pfn" + ddi + "SetConstantBuffers")
# The D3D12 entry points which are not the command list's.
TABLE12_DEVICE = "D3D12DDI_DEVICE_FUNCS_CORE_0080"
SLOTS["GetDescriptorSizeInBytes"] = (TABLE12_DEVICE, "pfnGetDescriptorSizeInBytes")

FAMILIES = [
    ("", "triton", "triton.h", UNWRAPS, STRUCTS, FUNCS, TABLE),
    ("12", "t12", "triton12.h", UNWRAPS12, STRUCTS12, FUNCS12, TABLE12),
]


# ---------------------------------------------------------------------------
# Slots.  Every slot of every DDI table the driver fills is in exactly one
# place: an entry point generated here (FUNCS), one written by hand (found in
# the sources, where a fill puts it in its slot), one the driver answers with
# a stub (STUBBED, with the reason), or one the driver leaves NULL on
# purpose (LEFT_NULL), for a slot the runtime tests for NULL.  A slot which is
# in none, or in two, fails the generation; the report
# triton_ddi_coverage.txt lists them all.
#
# A stub has its slot's own prototype, so it returns the way its caller
# expects on every ABI (x86 __stdcall pops the argument bytes; a structure
# returned by value keeps its hidden pointer).  It logs its slot once and
# answers E_NOTIMPL for an HRESULT (a zeroed S_OK would claim outputs it
# never wrote), a zeroed value of any other type.
# ---------------------------------------------------------------------------
NO_TILED = "tiled resources are not offered (TiledResourcesTier 0)"
NO_DEFERRED = ("deferred contexts and command lists are not offered "
               "(D3D11DDICAPS_THREADING)")
NO_LIBRARY = "pipeline libraries are not implemented: the host keeps its own shader cache"
D3D12_NO_DXGI = "a D3D12 device presents through its command list table"

# The D3D10/11 device tables the driver fills (tritonSelectVersions offers
# 2.0 to 2.3; 2.3 has the 2.2 table).
TABLES11 = ["D3DWDDM2_0DDI_DEVICEFUNCS", "D3DWDDM2_1DDI_DEVICEFUNCS",
            "D3DWDDM2_2DDI_DEVICEFUNCS"]
STUBBED = {
    "pfnRelocateDeviceFuncs": "the driver keeps no pointer into the table",
    "pfnSetTextFilterSize": "the D3D10 text filter has no host equivalent",
    "pfnUpdateTileMappings": NO_TILED,
    "pfnCopyTileMappings": NO_TILED,
    "pfnCopyTiles": NO_TILED,
    "pfnUpdateTiles": NO_TILED,
    "pfnTiledResourceBarrier": NO_TILED,
    "pfnResizeTilePool": NO_TILED,
    # The driver reports no driver command lists (D3D11DDICAPS_THREADING),
    # so the runtime keeps deferred contexts to itself and has no reason to
    # call these.  If it ever does, a stub says which one it was.
    "pfnCommandListExecute": NO_DEFERRED,
    "pfnCheckDeferredContextHandleSizes": NO_DEFERRED,
    "pfnCalcDeferredContextHandleSize": NO_DEFERRED,
    "pfnCalcPrivateDeferredContextSize": NO_DEFERRED,
    "pfnCreateDeferredContext": NO_DEFERRED,
    "pfnAbandonCommandList": NO_DEFERRED,
    "pfnCalcPrivateCommandListSize": NO_DEFERRED,
    "pfnCreateCommandList": NO_DEFERRED,
    "pfnDestroyCommandList": NO_DEFERRED,
    "pfnRecycleCommandList": NO_DEFERRED,
    "pfnRecycleCreateCommandList": NO_DEFERRED,
    "pfnRecycleCreateDeferredContext": NO_DEFERRED,
    "pfnRecycleDestroyCommandList": NO_DEFERRED,
}
LEFT_NULL = {}

# The D3D12 tables, at the two interface versions the driver offers (0022 to
# a host without DXIL, the newest otherwise), and the DXGI table the D3D12
# runtime also asks for.
TABLES12 = ["D3D12DDI_DEVICE_FUNCS_CORE_0022", "D3D12DDI_DEVICE_FUNCS_CORE_0080",
            "D3D12DDI_COMMAND_LIST_FUNCS_3D_0022", "D3D12DDI_COMMAND_LIST_FUNCS_3D_0074",
            "D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001",
            "D3D12DDI_EXTENDED_FEATURES_FUNCS_0021"]
TABLE12_DXGI = "DXGI1_6_1_DDI_BASE_FUNCTIONS"
STUBBED12 = {
    "pfnRetrieveShaderComment": "shader comments are not kept",
    "pfnCalcPrivatePipelineLibrarySize": NO_LIBRARY,
    "pfnCreatePipelineLibrary": NO_LIBRARY,
    "pfnDestroyPipelineLibrary": NO_LIBRARY,
    "pfnAddPipelineStateToLibrary": NO_LIBRARY,
    "pfnCalcSerializedLibrarySize": NO_LIBRARY,
    "pfnSerializeLibrary": NO_LIBRARY,
    "pfnGetDebugAllocationInfo": "no debug allocation information",
    "pfnBlt": "the D3D12 runtime presents with pfnPresent",
}


# ---------------------------------------------------------------------------
# The entry points written by hand, by the slot each goes in.  HAND is the
# D3D10/11 device table; the D3D12 ones are the newest revision of each table
# and, for the 0022 revision a host without DXIL is offered, what differs
# from it (None: 0022 has no such slot).  The generated entry points of the
# D3D12 command list are in these too, under the names they are generated
# with.  Their prototypes are not written anywhere by hand: tritonDdiGen*.h
# declares each from the type of its slot, so one which does not match its
# slot does not compile.
# ---------------------------------------------------------------------------
HAND = {
    "pfnDefaultConstantBufferUpdateSubresourceUP": "tritonResourceUpdateSubresourceUP_11_1",
    "pfnPsSetShader": "tritonPsSetShader",
    "pfnVsSetShader": "tritonVsSetShader",
    "pfnDynamicIABufferMapNoOverwrite": "tritonResourceMap",
    "pfnDynamicIABufferUnmap": "tritonResourceUnmap",
    "pfnDynamicConstantBufferMapDiscard": "tritonResourceMap",
    "pfnDynamicIABufferMapDiscard": "tritonResourceMap",
    "pfnDynamicConstantBufferUnmap": "tritonResourceUnmap",
    "pfnIaSetInputLayout": "tritonIaSetInputLayout",
    "pfnDynamicResourceMapDiscard": "tritonResourceMap",
    "pfnDynamicResourceUnmap": "tritonResourceUnmap",
    "pfnGsSetShader": "tritonGsSetShader",
    "pfnStagingResourceMap": "tritonResourceMap",
    "pfnStagingResourceUnmap": "tritonResourceUnmap",
    "pfnSetRenderTargets": "tritonSetRenderTargets",
    "pfnShaderResourceViewReadAfterWriteHazard": "tritonShaderResourceViewReadAfterWriteHazard",
    "pfnResourceReadAfterWriteHazard": "tritonResourceReadAfterWriteHazard",
    "pfnSetBlendState": "tritonSetBlendState",
    "pfnSetRasterizerState": "tritonSetRasterizerState",
    "pfnQueryGetData": "tritonQueryGetData",
    "pfnFlush": "tritonFlush_WDDM2_0",
    "pfnResourceMap": "tritonResourceMap",
    "pfnResourceUnmap": "tritonResourceUnmap",
    "pfnCalcPrivateResourceSize": "tritonCalcPrivateResourceSize",
    "pfnCalcPrivateOpenedResourceSize": "tritonCalcPrivateOpenedResourceSize",
    "pfnCreateResource": "tritonCreateResource",
    "pfnOpenResource": "tritonOpenResource",
    "pfnDestroyResource": "tritonDestroyResource",
    "pfnCalcPrivateShaderResourceViewSize": "tritonCalcPrivateSRVSize_WDDM2_0",
    "pfnCreateShaderResourceView": "tritonCreateSRV_WDDM2_0",
    "pfnDestroyShaderResourceView": "tritonDestroySRV",
    "pfnCalcPrivateRenderTargetViewSize": "tritonCalcPrivateRenderTargetViewSize_WDDM2_0",
    "pfnCreateRenderTargetView": "tritonCreateRenderTargetView_WDDM2_0",
    "pfnDestroyRenderTargetView": "tritonDestroyRenderTargetView",
    "pfnCalcPrivateDepthStencilViewSize": "tritonCalcPrivateDSVSize",
    "pfnCreateDepthStencilView": "tritonCreateDSV",
    "pfnDestroyDepthStencilView": "tritonDestroyDSV",
    "pfnCalcPrivateElementLayoutSize": "tritonCalcPrivateElementLayoutSize",
    "pfnCreateElementLayout": "tritonCreateElementLayout",
    "pfnDestroyElementLayout": "tritonDestroyElementLayout",
    "pfnCalcPrivateBlendStateSize": "tritonCalcPrivateBlendStateSize",
    "pfnCreateBlendState": "tritonCreateBlendState",
    "pfnDestroyBlendState": "tritonDestroyBlendState",
    "pfnCalcPrivateDepthStencilStateSize": "tritonCalcPrivateDepthStencilStateSize",
    "pfnCreateDepthStencilState": "tritonCreateDepthStencilState",
    "pfnDestroyDepthStencilState": "tritonDestroyDepthStencilState",
    "pfnCalcPrivateRasterizerStateSize": "tritonCalcPrivateRasterizerStateSize_WDDM2_0",
    "pfnCreateRasterizerState": "tritonCreateRasterizerState_WDDM2_0",
    "pfnDestroyRasterizerState": "tritonDestroyRasterizerState",
    "pfnCalcPrivateShaderSize": "tritonCalcPrivateShaderSize",
    "pfnCreateVertexShader": "tritonCreateVertexShader",
    "pfnCreateGeometryShader": "tritonCreateGeometryShader",
    "pfnCreatePixelShader": "tritonCreatePixelShader",
    "pfnCalcPrivateGeometryShaderWithStreamOutput": "tritonCalcPrivateGSWithSOSize",
    "pfnCreateGeometryShaderWithStreamOutput": "tritonCreateGSWithSO_11",
    "pfnDestroyShader": "tritonDestroyShader",
    "pfnCalcPrivateSamplerSize": "tritonCalcPrivateSamplerSize",
    "pfnCreateSampler": "tritonCreateSampler",
    "pfnDestroySampler": "tritonDestroySampler",
    "pfnCalcPrivateQuerySize": "tritonCalcPrivateQuerySize_WDDM2_0",
    "pfnCreateQuery": "tritonCreateQuery_WDDM2_0",
    "pfnDestroyQuery": "tritonDestroyQuery",
    "pfnCheckFormatSupport": "tritonCheckFormatSupport",
    "pfnCheckMultisampleQualityLevels": "tritonCheckMultisampleQualityLevels_1_3",
    "pfnCheckCounterInfo": "tritonCheckCounterInfo",
    "pfnCheckCounter": "tritonCheckCounter",
    "pfnDestroyDevice": "tritonDestroyDevice",
    "pfnResourceConvert": "tritonResourceCopy",
    "pfnResourceConvertRegion": "tritonResourceCopyRegion_11_1",
    "pfnDsSetShader": "tritonDsSetShader",
    "pfnCreateHullShader": "tritonCreateHullShader",
    "pfnCreateDomainShader": "tritonCreateDomainShader",
    "pfnCalcPrivateTessellationShaderSize": "tritonCalcPrivateTessellationShaderSize",
    "pfnPsSetShaderWithIfaces": "tritonPsSetShaderWithIfaces",
    "pfnVsSetShaderWithIfaces": "tritonVsSetShaderWithIfaces",
    "pfnGsSetShaderWithIfaces": "tritonGsSetShaderWithIfaces",
    "pfnHsSetShaderWithIfaces": "tritonHsSetShaderWithIfaces",
    "pfnDsSetShaderWithIfaces": "tritonDsSetShaderWithIfaces",
    "pfnCsSetShaderWithIfaces": "tritonCsSetShaderWithIfaces",
    "pfnCreateComputeShader": "tritonCreateComputeShader",
    "pfnCalcPrivateUnorderedAccessViewSize": "tritonCalcPrivateUAVSize_WDDM2_0",
    "pfnCreateUnorderedAccessView": "tritonCreateUAV_WDDM2_0",
    "pfnDestroyUnorderedAccessView": "tritonDestroyUAV",
    "pfnDiscard": "tritonDiscard",
    "pfnAssignDebugBinary": "tritonAssignDebugBinary",
    "pfnDynamicConstantBufferMapNoOverwrite": "tritonResourceMap",
    "pfnCheckDirectFlipSupport": "tritonCheckDirectFlipSupport",
    "pfnClearView": "tritonClearView",
    "pfnGetMipPacking": "tritonGetMipPacking",
    "pfnSetMarker": "tritonSetMarker",
    "pfnSetMarkerMode": "tritonSetMarkerMode",
    "pfnSetHardwareProtection": "tritonSetHardwareProtection",
    "pfnGetResourceLayout": "tritonGetResourceLayout",
    "pfnSetHardwareProtectionState": "tritonSetHardwareProtectionState",
    "pfnAcquireResource": "tritonAcquireResource",
    "pfnReleaseResource": "tritonReleaseResource",
    "pfnCalcPrivateShaderCacheSessionSize": "tritonCalcPrivateShaderCacheSessionSize",
    "pfnCreateShaderCacheSession": "tritonCreateShaderCacheSession",
    "pfnDestroyShaderCacheSession": "tritonDestroyShaderCacheSession",
    "pfnSetShaderCacheSession": "tritonSetShaderCacheSession",
}

HAND12_DEVICE = {
    "pfnCheckFormatSupport": "triton12CheckFormatSupport",
    "pfnCheckMultisampleQualityLevels": "triton12CheckMultisampleQualityLevels",
    "pfnGetMipPacking": "triton12GetMipPacking",
    "pfnCalcPrivateElementLayoutSize": "t12CalcPrivateElementLayoutSize",
    "pfnCreateElementLayout": "t12CreateElementLayout",
    "pfnDestroyElementLayout": "t12DestroyElementLayout",
    "pfnCalcPrivateBlendStateSize": "t12CalcPrivateBlendStateSize",
    "pfnCreateBlendState": "t12CreateBlendState",
    "pfnDestroyBlendState": "t12DestroyBlendState",
    "pfnCalcPrivateDepthStencilStateSize": "t12CalcPrivateDepthStencilStateSize0025",
    "pfnCreateDepthStencilState": "t12CreateDepthStencilState0025",
    "pfnDestroyDepthStencilState": "t12DestroyDepthStencilState",
    "pfnCalcPrivateRasterizerStateSize": "t12CalcPrivateRasterizerStateSize",
    "pfnCreateRasterizerState": "t12CreateRasterizerState",
    "pfnDestroyRasterizerState": "t12DestroyRasterizerState",
    "pfnCalcPrivateShaderSize": "t12CalcPrivateShaderSize",
    "pfnCreateVertexShader": "t12CreateVertexShader",
    "pfnCreatePixelShader": "t12CreatePixelShader",
    "pfnCreateGeometryShader": "t12CreateGeometryShader",
    "pfnCreateComputeShader": "t12CreateComputeShader",
    "pfnCalcPrivateGeometryShaderWithStreamOutput": "t12CalcPrivateGsWithSoSize0026",
    "pfnCreateGeometryShaderWithStreamOutput": "t12CreateGsWithSo0026",
    "pfnCalcPrivateTessellationShaderSize": "t12CalcPrivateShaderSize",
    "pfnCreateHullShader": "t12CreateHullShader",
    "pfnCreateDomainShader": "t12CreateDomainShader",
    "pfnDestroyShader": "t12DestroyShader",
    "pfnCalcPrivateCommandQueueSize": "t12CalcPrivateCommandQueueSize0050",
    "pfnCreateCommandQueue": "t12CreateCommandQueue0050",
    "pfnDestroyCommandQueue": "t12DestroyCommandQueue",
    "pfnCalcPrivateCommandPoolSize": "t12CalcPrivateCommandPoolSize",
    "pfnCreateCommandPool": "t12CreateCommandPool",
    "pfnDestroyCommandPool": "t12DestroyCommandPool",
    "pfnResetCommandPool": "t12ResetCommandPool",
    "pfnCalcPrivatePipelineStateSize": "t12CalcPrivatePipelineStateSize0075",
    "pfnCreatePipelineState": "t12CreatePipelineState0075",
    "pfnDestroyPipelineState": "t12DestroyPipelineState",
    "pfnCalcPrivateCommandListSize": "t12CalcPrivateCommandListSize0040",
    "pfnCreateCommandList": "t12CreateCommandList0040",
    "pfnDestroyCommandList": "t12DestroyCommandList",
    "pfnCalcPrivateFenceSize": "t12CalcPrivateFenceSize",
    "pfnCreateFence": "t12CreateFence",
    "pfnDestroyFence": "t12DestroyFence",
    "pfnCalcPrivateDescriptorHeapSize": "t12CalcPrivateDescriptorHeapSize",
    "pfnCreateDescriptorHeap": "t12CreateDescriptorHeap",
    "pfnDestroyDescriptorHeap": "t12DestroyDescriptorHeap",
    "pfnGetDescriptorSizeInBytes": "t12GetDescriptorSizeInBytes",
    "pfnGetCPUDescriptorHandleForHeapStart": "t12GetCPUDescriptorHandleForHeapStart",
    "pfnGetGPUDescriptorHandleForHeapStart": "t12GetGPUDescriptorHandleForHeapStart",
    "pfnCreateShaderResourceView": "t12CreateShaderResourceView",
    "pfnCreateConstantBufferView": "t12CreateConstantBufferView",
    "pfnCreateSampler": "t12CreateSampler",
    "pfnCreateUnorderedAccessView": "t12CreateUnorderedAccessView",
    "pfnCreateRenderTargetView": "t12CreateRenderTargetView",
    "pfnCreateDepthStencilView": "t12CreateDepthStencilView",
    "pfnCalcPrivateRootSignatureSize": "t12CalcPrivateRootSignatureSize",
    "pfnCreateRootSignature": "t12CreateRootSignature",
    "pfnDestroyRootSignature": "t12DestroyRootSignature",
    "pfnMapHeap": "t12MapHeap",
    "pfnUnmapHeap": "t12UnmapHeap",
    "pfnCalcPrivateHeapAndResourceSizes": "t12CalcPrivateHeapAndResourceSizes0075",
    "pfnCreateHeapAndResource": "t12CreateHeapAndResource0075",
    "pfnDestroyHeapAndResource": "t12DestroyHeapAndResource",
    "pfnMakeResident": "t12MakeResident",
    "pfnEvict": "t12Evict",
    "pfnCalcPrivateOpenedHeapAndResourceSizes": "t12CalcPrivateOpenedHeapAndResourceSizes0043",
    "pfnOpenHeapAndResource": "t12OpenHeapAndResource0043",
    "pfnCopyDescriptors": "t12CopyDescriptors",
    "pfnCopyDescriptorsSimple": "t12CopyDescriptorsSimple",
    "pfnCalcPrivateQueryHeapSize": "t12CalcPrivateQueryHeapSize",
    "pfnCreateQueryHeap": "t12CreateQueryHeap",
    "pfnDestroyQueryHeap": "t12DestroyQueryHeap",
    "pfnCalcPrivateCommandSignatureSize": "t12CalcPrivateCommandSignatureSize",
    "pfnCreateCommandSignature": "t12CreateCommandSignature",
    "pfnDestroyCommandSignature": "t12DestroyCommandSignature",
    "pfnCheckResourceVirtualAddress": "t12CheckResourceVirtualAddress",
    "pfnCheckResourceAllocationInfo": "t12CheckResourceAllocationInfo0075",
    "pfnCheckSubresourceInfo": "t12CheckSubresourceInfo",
    "pfnCheckExistingResourceAllocationInfo": "t12CheckExistingResourceAllocationInfo",
    "pfnOfferResources": "t12OfferResources",
    "pfnReclaimResources": "t12ReclaimResources",
    "pfnGetImplicitPhysicalAdapterMask": "t12GetImplicitPhysicalAdapterMask",
    "pfnGetPresentPrivateDriverDataSize": "t12GetPresentPrivateDriverDataSize",
    "pfnQueryNodeMap": "triton12QueryNodeMap",
    "pfnCheckResourceAllocationHandle": "t12CheckResourceAllocationHandle",
    "pfnCalcPrivateCommandRecorderSize": "t12CalcPrivateCommandRecorderSize",
    "pfnCreateCommandRecorder": "t12CreateCommandRecorder",
    "pfnDestroyCommandRecorder": "t12DestroyCommandRecorder",
    "pfnCommandRecorderSetCommandPoolAsTarget": "t12CommandRecorderSetCommandPoolAsTarget",
    "pfnCalcPrivateSchedulingGroupSize": "t12CalcPrivateSchedulingGroupSize",
    "pfnCreateSchedulingGroup": "t12CreateSchedulingGroup",
    "pfnDestroySchedulingGroup": "t12DestroySchedulingGroup",
    "pfnEnumerateMetaCommands": "t12EnumerateMetaCommands",
    "pfnEnumerateMetaCommandParameters": "t12EnumerateMetaCommandParameters",
    "pfnCalcPrivateMetaCommandSize": "t12CalcPrivateMetaCommandSize",
    "pfnCreateMetaCommand": "t12CreateMetaCommand",
    "pfnDestroyMetaCommand": "t12DestroyMetaCommand",
    "pfnGetMetaCommandRequiredParameterInfo": "t12GetMetaCommandRequiredParameterInfo",
    "pfnCalcPrivateStateObjectSize": "t12CalcPrivateStateObjectSize",
    "pfnCreateStateObject": "t12CreateStateObject",
    "pfnDestroyStateObject": "t12DestroyStateObject",
    "pfnGetRaytracingAccelerationStructurePrebuildInfo": "t12GetRaytracingAccelerationStructurePrebuildInfo",
    "pfnCheckDriverMatchingIdentifier": "t12CheckDriverMatchingIdentifier",
    "pfnGetShaderIdentifier": "t12GetShaderIdentifier",
    "pfnGetShaderStackSize": "t12GetShaderStackSize",
    "pfnGetPipelineStackSize": "t12GetPipelineStackSize",
    "pfnSetPipelineStackSize": "t12SetPipelineStackSize",
    "pfnSetBackgroundProcessingMode": "t12SetBackgroundProcessingMode0063",
    "pfnCalcPrivateAddToStateObjectSize": "t12CalcPrivateAddToStateObjectSize",
    "pfnAddToStateObject": "t12AddToStateObject",
    "pfnCreateSamplerFeedbackUnorderedAccessView": "t12CreateSamplerFeedbackUnorderedAccessView",
    "pfnCreateAmplificationShader": "t12CreateAmplificationShader",
    "pfnCreateMeshShader": "t12CreateMeshShader",
    "pfnCalcPrivateMeshShaderSize": "t12CalcPrivateMeshShaderSize",
    "pfnImplicitShaderCacheControl": "t12ImplicitShaderCacheControl",
}

HAND12_DEVICE_0022 = {
    "pfnCalcPrivateDepthStencilStateSize": "t12CalcPrivateDepthStencilStateSize",
    "pfnCreateDepthStencilState": "t12CreateDepthStencilState",
    "pfnCalcPrivateGeometryShaderWithStreamOutput": "t12CalcPrivateGsWithSoSize",
    "pfnCreateGeometryShaderWithStreamOutput": "t12CreateGsWithSo",
    "pfnCalcPrivateCommandQueueSize": "t12CalcPrivateCommandQueueSize",
    "pfnCreateCommandQueue": "t12CreateCommandQueue",
    "pfnCalcPrivateCommandAllocatorSize": "t12CalcPrivateCommandAllocatorSize",
    "pfnCreateCommandAllocator": "t12CreateCommandAllocator",
    "pfnDestroyCommandAllocator": "t12DestroyCommandAllocator",
    "pfnResetCommandAllocator": "t12ResetCommandAllocator",
    "pfnCalcPrivatePipelineStateSize": "t12CalcPrivatePipelineStateSize",
    "pfnCreatePipelineState": "t12CreatePipelineState",
    "pfnCalcPrivateCommandListSize": "t12CalcPrivateCommandListSize",
    "pfnCreateCommandList": "t12CreateCommandList",
    "pfnCalcPrivateHeapAndResourceSizes": "t12CalcPrivateHeapAndResourceSizes",
    "pfnCreateHeapAndResource": "t12CreateHeapAndResource",
    "pfnCalcPrivateOpenedHeapAndResourceSizes": "t12CalcPrivateOpenedHeapAndResourceSizes",
    "pfnOpenHeapAndResource": "t12OpenHeapAndResource",
    "pfnCheckResourceAllocationInfo": "t12CheckResourceAllocationInfo",
}

HAND12_LIST = {
    "pfnCloseCommandList": "t12CloseCommandList",
    "pfnResetCommandList": "t12ResetCommandList0040",
    "pfnDrawInstanced": "t12DrawInstanced",
    "pfnDrawIndexedInstanced": "t12DrawIndexedInstanced",
    "pfnDispatch": "t12Dispatch",
    "pfnClearUnorderedAccessViewUint": "t12ClearUnorderedAccessViewUint",
    "pfnClearUnorderedAccessViewFloat": "t12ClearUnorderedAccessViewFloat",
    "pfnClearRenderTargetView": "t12ClearRenderTargetView",
    "pfnClearDepthStencilView": "t12ClearDepthStencilView",
    "pfnDiscardResource": "t12DiscardResource",
    "pfnCopyTextureRegion": "t12CopyTextureRegion",
    "pfnResourceCopy": "t12ResourceCopy",
    "pfnCopyTiles": "t12CopyTiles",
    "pfnCopyBufferRegion": "t12CopyBufferRegion",
    "pfnResourceResolveSubresource": "t12ResourceResolveSubresource",
    "pfnExecuteBundle": "t12ExecuteBundle",
    "pfnExecuteIndirect": "t12ExecuteIndirect",
    "pfnResourceBarrier": "t12ResourceBarrier",
    "pfnPresent": "t12Present0051",
    "pfnBeginQuery": "t12BeginQuery",
    "pfnEndQuery": "t12EndQuery",
    "pfnResolveQueryData": "t12ResolveQueryData",
    "pfnSetPredication": "t12SetPredication",
    "pfnIaSetTopology": "t12IaSetTopology",
    "pfnRsSetViewports": "t12RsSetViewports",
    "pfnRsSetScissorRects": "t12RsSetScissorRects",
    "pfnOmSetBlendFactor": "t12OmSetBlendFactor",
    "pfnOmSetStencilRef": "t12OmSetStencilRef",
    "pfnSetPipelineState": "t12SetPipelineState",
    "pfnSetDescriptorHeaps": "t12SetDescriptorHeaps",
    "pfnSetComputeRootSignature": "t12SetComputeRootSignature",
    "pfnSetGraphicsRootSignature": "t12SetGraphicsRootSignature",
    "pfnSetComputeRootDescriptorTable": "t12SetComputeRootDescriptorTable",
    "pfnSetGraphicsRootDescriptorTable": "t12SetGraphicsRootDescriptorTable",
    "pfnSetComputeRoot32BitConstant": "t12SetComputeRoot32BitConstant",
    "pfnSetGraphicsRoot32BitConstant": "t12SetGraphicsRoot32BitConstant",
    "pfnSetComputeRoot32BitConstants": "t12SetComputeRoot32BitConstants",
    "pfnSetGraphicsRoot32BitConstants": "t12SetGraphicsRoot32BitConstants",
    "pfnSetComputeRootConstantBufferView": "t12SetComputeRootConstantBufferView",
    "pfnSetGraphicsRootConstantBufferView": "t12SetGraphicsRootConstantBufferView",
    "pfnSetComputeRootShaderResourceView": "t12SetComputeRootShaderResourceView",
    "pfnSetGraphicsRootShaderResourceView": "t12SetGraphicsRootShaderResourceView",
    "pfnSetComputeRootUnorderedAccessView": "t12SetComputeRootUnorderedAccessView",
    "pfnSetGraphicsRootUnorderedAccessView": "t12SetGraphicsRootUnorderedAccessView",
    "pfnIASetIndexBuffer": "t12IASetIndexBuffer",
    "pfnIASetVertexBuffers": "t12IASetVertexBuffers",
    "pfnSOSetTargets": "t12SOSetTargets",
    "pfnOMSetRenderTargets": "t12OMSetRenderTargets",
    "pfnSetMarker": "t12SetMarker",
    "pfnClearRootArguments": "t12ClearRootArguments",
    "pfnAtomicCopyBufferRegion": "t12AtomicCopyBufferRegion",
    "pfnOMSetDepthBounds": "t12OMSetDepthBounds",
    "pfnSetSamplePositions": "t12SetSamplePositions",
    "pfnResourceResolveSubresourceRegion": "t12ResourceResolveSubresourceRegion",
    "pfnSetProtectedResourceSession": "t12SetProtectedResourceSession",
    "pfnWriteBufferImmediate": "t12WriteBufferImmediate",
    "pfnSetViewInstanceMask": "t12SetViewInstanceMask",
    "pfnInitializeMetaCommand": "t12InitializeMetaCommand",
    "pfnExecuteMetaCommand": "t12ExecuteMetaCommand",
    "pfnBuildRaytracingAccelerationStructure": "t12BuildRaytracingAccelerationStructure",
    "pfnEmitRaytracingAccelerationStructurePostbuildInfo": "t12EmitRaytracingAccelerationStructurePostbuildInfo",
    "pfnCopyRaytracingAccelerationStructure": "t12CopyRaytracingAccelerationStructure",
    "pfnSetPipelineState1": "t12SetPipelineState1",
    "pfnDispatchRays": "t12DispatchRays",
    "pfnRSSetShadingRate": "t12RSSetShadingRate",
    "pfnRSSetShadingRateImage": "t12RSSetShadingRateImage",
    "pfnDispatchMesh": "t12DispatchMesh",
}

HAND12_LIST_0022 = {
    "pfnResetCommandList": "t12ResetCommandList",
    "pfnPresent": "t12Present",
}

HAND12_QUEUE = {
    "pfnExecuteCommandLists": "t12ExecuteCommandLists",
    "pfnUpdateTileMappings": "t12UpdateTileMappings",
    "pfnCopyTileMappings": "t12CopyTileMappings",
    "pfnSignalFence": "t12SignalFence",
    "pfnWaitForFence": "t12WaitForFence",
}

HAND12_EXTENDED = {
    "pfnGetSupportedExtendedFeatures": "triton12GetSupportedExtendedFeatures",
    "pfnGetSupportedExtendedFeatureVersions": "triton12GetSupportedExtendedFeatureVersions",
    "pfnEnableExtendedFeature": "triton12EnableExtendedFeature",
    "pfnSetExtendedFeatureCallbacks": "triton12SetExtendedFeatureCallbacks",
}


def tables_of(ddi):
    """Per family: [(table, fill function, {slot: symbol})], oldest table
    first: an entry point's prototype is that of the first slot it is in."""
    def present(table, entries):
        slots = {s for s, _ in ddi["tables"][table]}
        for slot in entries:
            if slot not in slots:
                raise SystemExit("triton_ddi_gen: %s has no slot %s" % (table, slot))
        return dict(entries)

    def older(table, newest, changes):
        slots = {s for s, _ in ddi["tables"][table]}
        entries = {s: v for s, v in newest.items() if s in slots}
        entries.update(changes)
        return present(table, {s: v for s, v in entries.items() if v})

    gen11 = {}
    for name, _, _ in FUNCS:
        table, slot = SLOTS.get(name, (None, "pfn" + name))
        if table is None:
            gen11[slot] = "triton" + name
    d3d11 = []
    for table in TABLES11:
        slots = {s for s, _ in ddi["tables"][table]}
        entries = {s: v for s, v in list(HAND.items()) + list(gen11.items()) if s in slots}
        d3d11.append((table, "tritonFill" + table[3:].replace("DDI_DEVICEFUNCS", "") +
                      "DeviceFuncs", entries))
    d3d12 = [
        ("D3D12DDI_DEVICE_FUNCS_CORE_0022", "triton12FillDeviceFuncs0022",
         older("D3D12DDI_DEVICE_FUNCS_CORE_0022", HAND12_DEVICE, HAND12_DEVICE_0022)),
        ("D3D12DDI_DEVICE_FUNCS_CORE_0080", "triton12FillDeviceFuncs0080",
         present("D3D12DDI_DEVICE_FUNCS_CORE_0080", HAND12_DEVICE)),
        ("D3D12DDI_COMMAND_LIST_FUNCS_3D_0022", "triton12FillListFuncs0022",
         older("D3D12DDI_COMMAND_LIST_FUNCS_3D_0022", HAND12_LIST, HAND12_LIST_0022)),
        ("D3D12DDI_COMMAND_LIST_FUNCS_3D_0074", "triton12FillListFuncs0074",
         present("D3D12DDI_COMMAND_LIST_FUNCS_3D_0074", HAND12_LIST)),
        ("D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001", "triton12FillQueueFuncs",
         present("D3D12DDI_COMMAND_QUEUE_FUNCS_CORE_0001", HAND12_QUEUE)),
        ("D3D12DDI_EXTENDED_FEATURES_FUNCS_0021", "triton12FillExtendedFeaturesFuncs",
         present("D3D12DDI_EXTENDED_FEATURES_FUNCS_0021", HAND12_EXTENDED)),
        (TABLE12_DXGI, "triton12FillDxgiFuncs", {}),
    ]
    return d3d11, d3d12


def classify(ddi, tables, generated, stubbed, left_null, all_stubbed=()):
    """Per table: [(slot, class, detail)], class one of generated, hand,
    stub, null, untyped; detail the symbol or the reason."""
    out, errors = {}, []
    for table, _, entries in tables:
        rows = []
        for slot, pfn in ddi["tables"][table]:
            if pfn is None:
                rows.append((slot, "untyped", "the DDI gives the slot no type"))
                continue
            where = []
            if table in all_stubbed:
                where.append(("stub", all_stubbed[table]))
            if slot in entries:
                where.append(("generated" if entries[slot] in generated else "hand",
                              entries[slot]))
            if slot in stubbed and table not in all_stubbed:
                where.append(("stub", stubbed[slot]))
            if slot in left_null:
                where.append(("null", left_null[slot]))
            if len(where) != 1:
                errors.append("%s.%s: %s" % (table, slot,
                              "unclassified slot" if not where else
                              "in more than one place: " + ", ".join(k for k, _ in where)))
                continue
            rows.append((slot, where[0][0], where[0][1]))
        out[table] = rows
    slots = {s for t, _, _ in tables for s, _ in ddi["tables"][t]}
    for name, known in (("STUBBED", stubbed), ("LEFT_NULL", left_null)):
        for slot in known:
            if slot not in slots:
                errors.append("%s names %s, which no table has" % (name, slot))
    if errors:
        more = len(errors) - 12
        raise SystemExit("triton_ddi_gen: " + "\n  ".join(errors[:12]) +
                         ("\n  and %d more" % more if more > 0 else ""))
    return out


def begins(old, new):
    """Whether a structure with the fields `old` is the beginning of one with
    the fields `new`.  A union among them may have gained members, as long
    as every member of both is a pointer, which leaves its size alone."""
    if len(old) > len(new):
        return False
    for f, g in zip(old, new):
        if f == g:
            continue
        if f[0] != g[0] or f[2] != g[2] or not isinstance(f[1], dict) or \
                not isinstance(g[1], dict):
            return False
        if f[1]["kind"] != "union" or g[1]["kind"] != "union":
            return False
        mine, theirs = f[1]["fields"], g[1]["fields"]
        if theirs[:len(mine)] != mine:
            return False
        if not all(isinstance(m[1], str) and m[1].endswith("*") and m[2] is None
                   for m in theirs):
            return False
    return True


# The pairs (older, newer) of structures a cast in a fill has an entry
# point read one as the other, collected for gen_tables' layout asserts.
CAST_LAYOUTS = set()


def layout_asserts(ddi, pairs):
    """ddi.json says each older structure is how the newer one begins; assert
    it of the headers the driver is compiled with, field by field, so that a
    kit or a define which moves a field fails the build."""
    out = []
    for old, new in sorted(pairs):
        for f in ddi["structs"][old]:
            out.append("C_ASSERT(offsetof(%s, %s) == offsetof(%s, %s));"
                       % (new, f[0], old, f[0]))
            out.append("C_ASSERT(sizeof(((%s *)0)->%s) == sizeof(((%s *)0)->%s));"
                       % (new, f[0], old, f[0]))
    return out


def prefix_compatible(ddi, name, have, want):
    """Fail unless an entry point of type `have` may stand in a slot of type
    `want`: the same but for pointers to structures of which the one the
    entry point reads is the beginning of the one the slot hands it."""
    def fail(why):
        raise SystemExit("triton_ddi_gen: %s is in slots of different types: %s"
                         % (name, why))
    if have["ret"] != want["ret"] or len(have["params"]) != len(want["params"]):
        fail("the return type or the number of arguments differs")
    for mine, slot in zip(have["params"], want["params"]):
        if mine == slot:
            continue
        a, b = mine.replace("const ", "").strip(), slot.replace("const ", "").strip()
        if not (a.endswith("*") and b.endswith("*")):
            fail("%s against %s" % (mine, slot))
        old, new = ddi["structs"].get(a[:-1].strip()), ddi["structs"].get(b[:-1].strip())
        if old is None or new is None or not begins(old, new):
            fail("%s is not how %s begins" % (a, b))
        CAST_LAYOUTS.add((a[:-1].strip(), b[:-1].strip()))


def proto_of(pfn, name, static=False, names=False):
    args = ", ".join("%s%s%s" % (t, "" if t.endswith("*") else " ",
                                 "p%d" % i if names else "")
                     for i, t in enumerate(pfn["params"])).replace(" ,", ",").rstrip() or "void"
    return "%s%s APIENTRY\n%s(%s)" % ("static " if static else "", pfn["ret"], name, args)


def stub_body(ret, nparams, hit):
    unused = " ".join("(void)p%d;" % i for i in range(nparams))
    if ret.lower() == "void":
        tail = ""
    elif ret == "HRESULT":
        tail = " return E_NOTIMPL;"
    else:
        tail = " { %s r; memset(&r, 0, sizeof(r)); return r; }" % ret
    return "{ %s %s;%s }\n" % (unused, hit, tail)


def gen_tables(ddi, sfx, tables, classes, generated, stub_prefix, hit):
    """The stubs, the fills and the prototypes of the hand-written entry
    points of one family: (header text, source text)."""
    CAST_LAYOUTS.clear()
    types = {t: dict(ddi["tables"][t]) for t, _, _ in tables}
    protos, order = {}, []
    stubs, stub_text = {}, []
    fills = []
    for table, fill, entries in tables:
        sized = table == TABLE12_DXGI
        lines = []
        for slot, kind, detail in classes[table]:
            pfn = ddi["pfn"][types[table][slot]] if types[table][slot] else None
            if kind in ("hand", "generated"):
                value = detail
                if kind == "hand":
                    if detail not in protos:
                        order.append(detail)
                        protos[detail] = pfn
                    elif (protos[detail]["ret"], protos[detail]["params"]) != \
                            (pfn["ret"], pfn["params"]):
                        # An entry point written for an older revision of an
                        # argument structure, in a slot of a newer one: right
                        # only while the older structure is how the newer one
                        # begins, which is checked here, field by field.
                        prefix_compatible(ddi, detail, protos[detail], pfn)
                        value = "(%s)%s" % (types[table][slot], detail)
            elif kind == "stub":
                key = (slot, pfn["ret"], tuple(pfn["params"]))
                if key not in stubs:
                    n = sum(1 for k in stubs if k[0] == slot)
                    stubs[key] = "%s%s%s" % (stub_prefix, slot[3:], "_%d" % n if n else "")
                    stub_text.append("/* %s */" % detail)
                    stub_text.append(proto_of(pfn, stubs[key], static=True, names=True))
                    stub_text.append(stub_body(pfn["ret"], len(pfn["params"]),
                                               hit % (slot if sfx else slot[3:])))
                value = stubs[key]
            elif kind == "null":
                value = "NULL"
            else:
                continue
            if sized:
                lines.append("    if (offsetof(%s, %s) + sizeof(void *) <= size) t->%s = %s;"
                             % (table, slot, slot, value))
            else:
                lines.append("    t->%-45s = %s;" % (slot, value))
        fills.append((table, fill, sized, lines))

    g = guard("DDI_TABLES", sfx)
    head = ["#ifndef %s\n#define %s\n" % (g, g),
            "/* The entry points written by hand, each with the type of its slot. */"]
    for name in order:
        head.append(proto_of(protos[name], name) + ";")
    head.append("\n/* The fills: every slot of a table, by name. */")
    for table, fill, sized, _ in fills:
        head.append("void %s(%s *t%s);" % (fill, table, ", SIZE_T size" if sized else ""))
    head.append("\n#endif /* %s */\n" % g)

    body = ["/* ---------- stubs ---------- */\n"]
    if sfx:
        body.append("#define T12_STUB_HIT(slot) do { static LONG once_; \\\n"
                    "        if (!InterlockedExchange(&once_, 1)) \\\n"
                    "            TR_LOG(\"12.STUB[%s] hit\", slot); } while (0)\n")
    body += stub_text
    body.append("/* ---------- tables ---------- */\n")
    for table, fill, sized, lines in fills:
        body.append("void\n%s(%s *t%s)\n{" % (fill, table, ", SIZE_T size" if sized else ""))
        body.extend(lines)
        body.append("}\n")
    # What the fills take from ddi.json: the layouts their casts rely on, and
    # that each table has exactly the slots named.
    body.append("/* ---------- layouts the fills rely on ---------- */\n")
    body += layout_asserts(ddi, CAST_LAYOUTS)
    body += ["C_ASSERT(sizeof(%s) == %d * sizeof(void *));" % (t, len(ddi["tables"][t]))
             for t, _, _ in tables]
    body.append("")
    return "\n".join(head), "\n".join(body)


def gen_coverage(all_classes):
    out = ["The DDI table slots the driver fills, by where each one is implemented.",
           "Written by gen/triton_ddi_gen.py; see the Slots section there.", ""]
    for classes in all_classes:
        for table, rows in classes.items():
            count = {}
            for _, kind, _ in rows:
                count[kind] = count.get(kind, 0) + 1
            out.append("%s: %d slots: %s" % (table, len(rows), ", ".join(
                "%d %s" % (count[k], k) for k in ("generated", "hand", "stub", "null", "untyped")
                if k in count)))
            for kind in ("stub", "null", "untyped"):
                for slot, k, reason in rows:
                    if k == kind:
                        out.append("  %-7s %-44s %s" % (kind, slot, reason))
            out.append("")
    return "\n".join(out)


def typed(ddi, table, funcs):
    """The entry points with their arguments as (type, name), the types taken
    from the DDI description."""
    out = []
    for name, args, body in funcs:
        tbl, slot = SLOTS.get(name, (None, "pfn" + name))
        tbl = tbl or table
        slots = dict(ddi["tables"][tbl])
        if slot not in slots:
            raise SystemExit("%s: %s has no slot %s" % (name, tbl, slot))
        pfn = ddi["pfn"][slots[slot]]
        returns = any(step[0] in ("return", "return_invoke") for step in body)
        if (pfn["ret"].lower() != "void") != returns:
            raise SystemExit("%s: %s.%s returns %s, the entry %s"
                             % (name, tbl, slot, pfn["ret"],
                                "returns a value" if returns else "returns nothing"))
        if len(pfn["params"]) != len(args):
            raise SystemExit("%s: %s.%s takes %d arguments, the entry names %d"
                             % (name, tbl, slot, len(pfn["params"]), len(args)))
        out.append((name, list(zip(pfn["params"], args)), body, pfn["ret"]))
    return out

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


def decl_of(prefix, name, args, ret="void"):
    return "%s APIENTRY\n%s%s(%s)" % (
        ret, prefix, name,
        ", ".join("%s%s%s" % (t, "" if t.endswith("*") else " ", n) for t, n in args))


def gen_protos(sfx, prefix, funcs):
    # Included where the entry points are put into the DDI tables, so that a
    # signature which does not match the table's does not compile.
    g = guard("DDI_GEN", sfx)
    out = [HEADER, "#ifndef %s\n#define %s\n" % (g, g)]
    for name, args, _, ret in funcs:
        out.append(decl_of(prefix, name, args, ret) + ";\n")
    out.append("#endif /* %s */\n" % g)
    return "\n".join(out)


def gen_funcs(sfx, prefix, include, unwraps, structs, funcs):
    unwrap_handles = {(h, t) for h, t, _, _, _ in unwraps}
    out = [HEADER,
           '#include "%s"' % include,
           '#include "triton_log.h"',
           '#include "tritonDdiMacros.h"',
           '#include "tritonUnwrap%s.h"' % sfx,
           '#include "tritonConvert%s.h"' % sfx,
           '#include "tritonDdiGen%s.h"' % sfx,
           ""]
    for name, args, body, ret in funcs:
        out.append(decl_of(prefix, name, args, ret) + "\n{")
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
                out.append("    assert(%s <= %s);" % (count, mx))
                out.append("    %s %s[%s] = { 0 };" % (typ, outn, mx))
                out.append("    for (UINT i_ = 0; %s && i_ < %s; i_++)\n        %s[i_] = %s[i_];"
                           % (inn, count, outn, inn))
            elif kind == "range":
                # A range past the slots is dropped in a release build too:
                # nothing past max may reach the host.
                _, start, count, mx = step
                cond = "%s < %s && %s <= %s - %s" % (start, mx, count, mx, start)
                out.append("    assert(%s);\n    if (!(%s))\n        return;" % (cond, cond))
            elif kind == "convert":
                _, suffix, inn, outn = step
                inp, outp, _ = structs[suffix]
                out.append("    CONVERT(%s, %s, %s, &%s, %s);" % (suffix, inp, outp, inn, outn))
            elif kind == "call":
                out.append("    %s;" % step[1])
            elif kind == "invoke":
                _, typ, handle, method, margs = step
                out.append("    INVOKE(%s);" % ", ".join([typ, handle, method] + margs))
            elif kind == "return_invoke":
                _, typ, handle, method, margs = step
                out.append("    return INVOKE(%s);" % ", ".join([typ, handle, method] + margs))
            elif kind == "return":
                out.append("    return %s;" % step[1])
            else:
                raise ValueError(kind)
        out.append("}\n")
    return "\n".join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--outdir", required=True)
    ap.add_argument("--ddi", help="the DDI description (default: ddi.json beside this)")
    a = ap.parse_args()
    with open(a.ddi or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                    "ddi.json")) as f:
        ddi = json.load(f)
    tables11, tables12 = tables_of(ddi)
    generated11 = {"triton" + n for n, _, _ in FUNCS}
    generated12 = {"t12" + n for n, _, _ in FUNCS12}
    classes11 = classify(ddi, tables11, generated11, STUBBED, LEFT_NULL)
    classes12 = classify(ddi, tables12, generated12, STUBBED12, {},
                         all_stubbed={TABLE12_DXGI: D3D12_NO_DXGI})
    tables = {
        "": gen_tables(ddi, "", tables11, classes11, generated11, "tritonStub",
                       'TR_STUB("%s")'),
        "12": gen_tables(ddi, "12", tables12, classes12, generated12, "t12stub_",
                         'T12_STUB_HIT("%s")'),
    }
    with open(os.path.join(a.outdir, "triton_ddi_coverage.txt"), "w") as f:
        f.write(gen_coverage([classes11, classes12]))
    for sfx, prefix, include, unwraps, structs, funcs, table in FAMILIES:
        funcs = typed(ddi, table, funcs)
        head, body = tables[sfx]
        for fname, text in (("tritonUnwrap%s.h" % sfx, gen_unwrap(sfx, unwraps)),
                            ("tritonConvert%s.h" % sfx, gen_convert(sfx, structs)),
                            ("tritonDdiGen%s.h" % sfx, gen_protos(sfx, prefix, funcs) + head),
                            ("tritonDdiGen%s.c" % sfx,
                             gen_funcs(sfx, prefix, include, unwraps, structs, funcs) + body)):
            with open(os.path.join(a.outdir, fname), "w") as f:
                f.write(text)


if __name__ == "__main__":
    main()
